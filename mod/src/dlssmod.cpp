// Borderlands 3 DLSS mod: replaces the game's TAA pass with NVIDIA DLSS (DLAA at native resolution,
// DLSS upscaling when the game's TAA upsamples: r.TemporalAA.Upsampling=1 + r.ScreenPercentage < 100).
//
// How it works:
//  - UE4 (D3D11) draws TAA as two full-screen pixel-shader draws into the same target, split by the
//    responsive-AA stencil: PS 9b05174aefe03f40 then PS de1182be21b3dfa9, DrawIndexed(3, 6, 0).
//      t0 depth (R32G8X24, reversed Z), t1 colour (R11G11B10, linear HDR), t2 velocity
//      (R16G16B16A16_UNORM, 0 = not written), t3 history; RT0 = TAA output (RGBA16F), cb1 = View UB.
//  - At the first TAA draw the mod runs, on its own device-context state:
//      prep.hlsl   depth -> R32F; full motion vectors (camera motion rebuilt from depth + View UB)
//      DLSS        colour + depth + MVs -> RGBA16F
//      finish.hlsl alpha = velocity mask (as the game's TAA writes it), copy into RT0
//    and skips both TAA draws. Anything unexpected: the game's TAA runs (Fallback).
//  - Camera jitter: View UB cb1[135].xy (TemporalAAJitter, clip units), read from the CPU side when
//    the game unmaps the (pooled, dynamic, 4096-byte) View buffer.
//  - d3d11 context hooks patch the static vtable template in d3d11.dll (see probe.cpp for why).
//  - NVIDIA Reflex (section "NVIDIA Reflex"): NvAPI_D3D_Sleep at the start of the game thread's frame
//    (found from the input / message calls), latency markers, Present hooked by an inline detour.
//
// Output folder BL3DLSS\ next to the DLL: BL3DLSS.log, diag_N_motion.bmp. command.txt is read and
// deleted (one command per line: on, off, toggle, reload, reset, diag, status).
// Loaded as xinput1_3.dll (Borderlands3.exe imports it; exports jump to the real system DLL).
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_4.h>
#include <stdio.h>
#include <share.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <string>
#include <vector>
#include <algorithm>

#include "nvsdk_ngx.h"
#include "nvsdk_ngx_helpers.h"

#include "prep_cs.h"   // g_prepCode   (fxc output of prep.hlsl)
#include "finish_cs.h" // g_finishCode (fxc output of finish.hlsl)
#include "overlay_vs.h" // g_overlayVs / g_overlayPs (fxc output of overlay.hlsl)
#include "overlay_ps.h"
#include "font.h"       // kFontAtlas (license notice in font.h)
#include "minhook/include/MinHook.h" // inline detours (Present, input functions) for Reflex

#define MOD_VERSION "0.4.0"

// ================================================================== proxy exports
extern "C" void* g_thunkTargets[48];
static const char* const kThunkNames[] = {
    // dinput8.dll (0..5), version.dll (6..22): not used by this mod, kept so thunks.asm stays shared
    "DirectInput8Create", "DllCanUnloadNow", "DllGetClassObject", "DllRegisterServer", "DllUnregisterServer",
    "GetdfDIJoystick", "GetFileVersionInfoA", "GetFileVersionInfoByHandle", "GetFileVersionInfoExA",
    "GetFileVersionInfoExW", "GetFileVersionInfoSizeA", "GetFileVersionInfoSizeExA", "GetFileVersionInfoSizeExW",
    "GetFileVersionInfoSizeW", "GetFileVersionInfoW", "VerFindFileA", "VerFindFileW", "VerInstallFileA",
    "VerInstallFileW", "VerLanguageNameA", "VerLanguageNameW", "VerQueryValueA", "VerQueryValueW",
    // xinput1_3.dll (23..33); 30..33 are the ordinal-only exports 100..103
    "XInputGetState", "XInputSetState", "XInputGetCapabilities", "XInputEnable", "XInputGetDSoundAudioDeviceGuids",
    "XInputGetBatteryInformation", "XInputGetKeystroke", nullptr, nullptr, nullptr, nullptr};

extern "C" INT_PTR WINAPI ThunkMissing() { return 0; }
extern "C" __declspec(noinline) const char* WINAPI BL3DLSS_Version() { return MOD_VERSION; }

static HMODULE g_self;
static HMODULE g_realDll;
static wchar_t g_dllDir[MAX_PATH]; // folder of this DLL, with trailing backslash
static wchar_t g_outDir[MAX_PATH]; // g_dllDir + BL3DLSS\ (trailing backslash)

static void InitThunks()
{
    for (auto& t : g_thunkTargets)
        t = (void*)ThunkMissing;
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(g_self, self, MAX_PATH);
    const wchar_t* base = wcsrchr(self, L'\\');
    base = base ? base + 1 : self;
    if (_wcsicmp(base, L"xinput1_3.dll") != 0)
        return; // loaded under another name (e.g. an ASI loader): no forwarding needed
    wchar_t p[MAX_PATH];
    UINT n = GetSystemDirectoryW(p, MAX_PATH);
    if (n == 0 || n > MAX_PATH - 20)
        return;
    lstrcatW(p, L"\\xinput1_3.dll");
    g_realDll = LoadLibraryW(p);
    if (!g_realDll)
        return;
    for (int i = 23; i <= 33; i++)
    {
        FARPROC f = GetProcAddress(g_realDll, kThunkNames[i] ? kThunkNames[i] : MAKEINTRESOURCEA(100 + (i - 30)));
        if (f)
            g_thunkTargets[i] = (void*)f;
    }
}

// ================================================================== logging / config
static CRITICAL_SECTION g_logCs;
static FILE* g_log;
static uint64_t g_qpcStart, g_qpcFreq;

static double NowSec()
{
    LARGE_INTEGER li;
    QueryPerformanceCounter(&li);
    return (double)(li.QuadPart - g_qpcStart) / (double)g_qpcFreq;
}

static void Log(const char* fmt, ...)
{
    if (!g_log)
        return;
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    EnterCriticalSection(&g_logCs);
    fprintf(g_log, "[%9.3f t%05lu] %s\n", NowSec(), GetCurrentThreadId(), buf);
    fflush(g_log);
    LeaveCriticalSection(&g_logCs);
}

struct Config
{
    int enabled = 1;            // DLSS on at start
    int toggleKey = 0x79;       // F10: DLSS <-> game TAA
    int preset = 11;            // DLSS render preset hint (11 = K, 0 = DLSS default)
    int createFlags = 0x4B;     // IsHDR | MVLowRes | DepthInverted | AutoExposure
    float mvScaleX = -0.5f;     // NDC velocity -> pixels: times render width
    float mvScaleY = 0.5f;      // times render height
    float jitterScaleX = 1.0f;  // TemporalAAJitter (clip units) -> pixels: times width/2
    float jitterScaleY = -1.0f; // times height/2
    float weaponDepth = 0.875f; // device depth at/above which the weapon's ClipToPrevClip is used
    float mvClamp = 4.0f;       // |velocity| limit in NDC units
    float sharpness = 0.0f;     // reserved (DLSS 3.x+ ignores sharpening)
    int ngxLogging = 0;         // 0 off, 1 on, 2 verbose (NGX also writes nvngx*.log files)
    int statsEverySec = 10;
    int menuKey = 0x24;       // Home: in-game menu (0 = off)
    int upscale = 1;          // 1: the game's TAA upsamples (r.TemporalAA.Upsampling) and DLSS does it
    float renderScale = 0.0f; // 0: the game's Resolution Scale; else the mod sets r.ScreenPercentage
    int keepOnScreen = 0;     // 1: closing the menu with Home leaves a compact status panel on screen
    int reflex = 0;           // NVIDIA Reflex Low Latency: 0 off (no NVAPI calls at all), 1 on, 2 on + boost
    int reflexMarkerOpt = 1;  // let the driver use the latency markers to optimize
    int reflexMarkers = 1;    // send latency markers (0: only SetSleepMode + Sleep, no latency report)
    int reflexBasic = 0;      // 1: basic Reflex: low latency mode + one Sleep per frame after Present (render
                              // thread). No latency markers, no input hooks, no game-thread sleep.
    int reflexMeasureOff = 0; // 1: with Reflex off, still send markers and read the latency report (no sleep)
    int gpuCrumbs = 1;        // GPU breadcrumbs: on a lost device, log how far the GPU got in the last frames
    int reflexSleep = 1;      // where Reflex sleeps: 1 auto, 2 after Present, 3 game thread, 0 driver only
};
static Config g_cfg;
static wchar_t g_iniPath[MAX_PATH];
// TAA pixel-shader hashes (FNV-1a 64 of the bytecode). Read once at startup.
static uint64_t g_taaHashes[8] = {0x9b05174aefe03f40ull, 0xde1182be21b3dfa9ull};
static int g_taaHashCount = 2;

static int IniInt(const wchar_t* key, int def)
{
    wchar_t b[64];
    GetPrivateProfileStringW(L"DLSS", key, L"", b, 64, g_iniPath);
    if (!b[0])
        return def;
    return (int)wcstol(b, nullptr, 0);
}

static float IniFloat(const wchar_t* key, float def)
{
    wchar_t b[64];
    GetPrivateProfileStringW(L"DLSS", key, L"", b, 64, g_iniPath);
    if (!b[0])
        return def;
    return (float)wcstod(b, nullptr);
}

static void LoadConfig(bool startup)
{
    Config c;
    c.enabled = IniInt(L"Enabled", c.enabled);
    c.toggleKey = IniInt(L"ToggleKey", c.toggleKey);
    c.preset = IniInt(L"Preset", c.preset);
    c.createFlags = IniInt(L"CreateFlags", c.createFlags);
    c.mvScaleX = IniFloat(L"MVScaleX", c.mvScaleX);
    c.mvScaleY = IniFloat(L"MVScaleY", c.mvScaleY);
    c.jitterScaleX = IniFloat(L"JitterScaleX", c.jitterScaleX);
    c.jitterScaleY = IniFloat(L"JitterScaleY", c.jitterScaleY);
    c.weaponDepth = IniFloat(L"WeaponDepth", c.weaponDepth);
    c.mvClamp = IniFloat(L"MVClamp", c.mvClamp);
    c.ngxLogging = IniInt(L"NGXLogging", c.ngxLogging);
    c.statsEverySec = IniInt(L"StatsEverySec", c.statsEverySec);
    c.menuKey = IniInt(L"MenuKey", c.menuKey);
    c.upscale = IniInt(L"Upscale", c.upscale);
    c.renderScale = IniFloat(L"RenderScale", c.renderScale);
    c.keepOnScreen = IniInt(L"KeepOnScreen", c.keepOnScreen);
    c.reflex = std::min(std::max(IniInt(L"Reflex", c.reflex), 0), 2);
    c.reflexMarkerOpt = IniInt(L"ReflexMarkerOptimize", c.reflexMarkerOpt);
    c.reflexMarkers = IniInt(L"ReflexMarkers", c.reflexMarkers);
    c.gpuCrumbs = IniInt(L"GpuBreadcrumbs", c.gpuCrumbs);
    c.reflexMeasureOff = IniInt(L"ReflexMeasureWhenOff", c.reflexMeasureOff);
    c.reflexBasic = IniInt(L"ReflexBasic", c.reflexBasic);
    c.reflexSleep = std::min(std::max(IniInt(L"ReflexSleep", c.reflexSleep), 0), 3);
    if (c.reflexBasic) // the full integration (markers, game-thread sleep) is used only with ReflexBasic=0
        c.reflexMarkers = 0, c.reflexSleep = 2, c.reflexMeasureOff = 0;
    if (c.renderScale != 0 && (c.renderScale < 0.3f || c.renderScale > 1.0f))
        c.renderScale = 0;
    wchar_t tw[512];
    GetPrivateProfileStringW(L"DLSS", L"TAAShaders", L"", tw, 512, g_iniPath);
    if (startup && tw[0])
    {
        g_taaHashCount = 0;
        for (wchar_t* q = tw; *q && g_taaHashCount < 8;)
        {
            wchar_t* end = nullptr;
            unsigned long long h = wcstoull(q, &end, 16);
            if (end == q)
            {
                q++;
                continue;
            }
            g_taaHashes[g_taaHashCount++] = (uint64_t)h;
            q = end;
        }
    }
    g_cfg = c;
}

// ================================================================== small helpers
template <class T> static inline void SafeRelease(T*& p)
{
    if (p)
    {
        p->Release();
        p = nullptr;
    }
}

static uint64_t Fnv(const void* p, size_t n)
{
    const uint8_t* b = (const uint8_t*)p;
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++)
        h = (h ^ b[i]) * 1099511628211ull;
    return h;
}

// Set while the mod itself calls d3d11 or NGX, so the hooks pass those calls straight through.
static thread_local int t_inMod;
struct InModScope
{
    InModScope() { t_inMod++; }
    ~InModScope() { t_inMod--; }
};

// ================================================================== vtable hooking (device)
struct VtRec
{
    void** vt;
    void* orig[160];
};
static VtRec g_vts[16];
static volatile LONG g_vtCount;
static SRWLOCK g_vtLock = SRWLOCK_INIT;

static VtRec* RecFor(void** vt)
{
    LONG n = g_vtCount;
    for (LONG i = 0; i < n; i++)
        if (g_vts[i].vt == vt)
            return &g_vts[i];
    return nullptr;
}

static inline void* Orig(void* obj, int slot)
{
    VtRec* r = RecFor(*(void***)obj);
    return r ? r->orig[slot] : nullptr;
}

static VtRec* RecCreate(void** vt) // caller holds g_vtLock exclusive
{
    VtRec* r = RecFor(vt);
    if (r)
        return r;
    if (g_vtCount >= (LONG)(sizeof(g_vts) / sizeof(g_vts[0])))
        return nullptr;
    r = &g_vts[g_vtCount];
    r->vt = vt;
    MemoryBarrier();
    g_vtCount = g_vtCount + 1;
    return r;
}

static bool PatchSlot(VtRec* r, int idx, void* hook)
{
    void** vt = r->vt;
    if (vt[idx] == hook)
        return true;
    if (r->orig[idx] && vt[idx] != r->orig[idx])
        return true; // another layer hooked in front of us since: leave it
    DWORD old;
    if (!VirtualProtect(&vt[idx], sizeof(void*), PAGE_READWRITE, &old) &&
        !VirtualProtect(&vt[idx], sizeof(void*), PAGE_EXECUTE_READWRITE, &old))
        return false;
    r->orig[idx] = vt[idx];
    MemoryBarrier();
    vt[idx] = hook;
    DWORD tmp;
    VirtualProtect(&vt[idx], sizeof(void*), old, &tmp);
    return true;
}

// ================================================================== TAA shader identification
// Known TAA shaders come from their hash (ini TAAShaders). Shaders that decode the velocity buffer
// the way the TAA does (constants 4.008016 and -2.003978) are candidates: TAA variants not seen yet
// (the upsampling one only exists with r.TemporalAA.Upsampling=1), but also motion blur. A candidate
// is replaced only when its bindings look like TAA and it upsamples (output larger than input),
// which motion blur never does (see RunTaa).
enum
{
    SK_Taa = 1,
    SK_Candidate = 2,
};
struct ShaderRec
{
    void* obj; // identity only
    uint64_t hash;
    int kind;
    bool cs;
    int described; // binding descriptions logged so far
    bool accepted; // a candidate that ran DLSS
};
static ShaderRec g_shaders[64];
static volatile LONG g_shaderCount;
static SRWLOCK g_shaderLock = SRWLOCK_INIT;

// Hash of every pixel/compute shader the game created (for the pass log). Open addressing, no removal.
static struct
{
    void* obj;
    uint64_t hash;
} g_allShaders[8192];

static size_t ShaderSlot(void* obj)
{
    return (size_t)(((uintptr_t)obj >> 4) * 0x9E3779B97F4A7C15ull >> 51); // 13 bits
}

static void NoteShaderHash(void* obj, uint64_t h)
{
    for (size_t i = ShaderSlot(obj), n = 0; n < 8192; i = (i + 1) & 8191, n++)
        if (!g_allShaders[i].obj || g_allShaders[i].obj == obj)
        {
            g_allShaders[i].hash = h;
            g_allShaders[i].obj = obj;
            return;
        }
}

static uint64_t ShaderHash(void* obj)
{
    if (!obj)
        return 0;
    for (size_t i = ShaderSlot(obj), n = 0; n < 8192 && g_allShaders[i].obj; i = (i + 1) & 8191, n++)
        if (g_allShaders[i].obj == obj)
            return g_allShaders[i].hash;
    return 0;
}

static bool ContainsU32(const void* code, size_t len, uint32_t v)
{
    const uint8_t* p = (const uint8_t*)code;
    for (size_t i = 0; i + 4 <= len; i++)
        if (memcmp(p + i, &v, 4) == 0)
            return true;
    return false;
}

static ShaderRec* FindShader(void* obj)
{
    if (!obj)
        return nullptr;
    LONG n = g_shaderCount;
    for (LONG i = 0; i < n; i++)
        if (g_shaders[i].obj == obj)
            return &g_shaders[i];
    return nullptr;
}

static void RegisterShader(const void* code, SIZE_T len, void* obj, bool cs)
{
    uint64_t h = Fnv(code, len);
    int kind = 0;
    for (int i = 0; i < g_taaHashCount; i++)
        if (g_taaHashes[i] == h)
            kind = SK_Taa;
    if (!kind && ContainsU32(code, len, 0x408041ABu) && ContainsU32(code, len, 0xC000412Bu))
        kind = SK_Candidate;
    AcquireSRWLockExclusive(&g_shaderLock);
    NoteShaderHash(obj, h);
    ShaderRec* old = FindShader(obj); // a released shader's address reused
    if (old)
        old->obj = nullptr;
    if (kind && g_shaderCount < 64)
    {
        g_shaders[g_shaderCount] = {obj, h, kind, cs, 0, false};
        MemoryBarrier();
        g_shaderCount = g_shaderCount + 1;
    }
    ReleaseSRWLockExclusive(&g_shaderLock);
    if (kind)
        Log("%s %s shader %016llx created: %p", kind == SK_Taa ? "TAA" : "TAA-like (candidate)", cs ? "compute" : "pixel",
            (unsigned long long)h, obj);
}

// ================================================================== View uniform buffer (jitter)
// UE4 fills a pooled dynamic 4096-byte constant buffer per view and frame (Map WRITE_DISCARD). On
// Unmap the mod reads the few constants it needs on the CPU: View size (cb[139]) as signature, and
// TemporalAAJitter (cb[135]). The TAA draw then looks its cb1 buffer up here. Render thread only.
static const uint32_t kViewUbSize = 4096;
struct OpenMap
{
    ID3D11Buffer* buf; // identity only, not referenced
    const uint8_t* p;
};
static OpenMap g_open[16];
static int g_openCount;
struct ViewRec
{
    ID3D11Buffer* buf; // identity only
    float jx, jy, pjx, pjy;
    uint32_t w, h;
    float rx, ry; // ViewRectMin (cb[138].xy)
    uint64_t serial;
};
static ViewRec g_views[64];
static uint64_t g_viewSerial;
static volatile LONG64 g_nViewUbs;

static void NoteViewUb(ID3D11Buffer* b, const uint8_t* p)
{
    float sz[4], jit[4];
    memcpy(sz, p + 139 * 16, 16);
    if (!(sz[0] >= 64.0f && sz[0] <= 16384.0f && sz[1] >= 64.0f && sz[1] <= 16384.0f))
        return;
    if (sz[0] != floorf(sz[0]) || sz[1] != floorf(sz[1]) || fabsf(sz[2] * sz[0] - 1.0f) > 1e-4f ||
        fabsf(sz[3] * sz[1] - 1.0f) > 1e-4f)
        return;
    memcpy(jit, p + 135 * 16, 16);
    if (!(fabsf(jit[0]) < 0.05f && fabsf(jit[1]) < 0.05f))
        return;
    ViewRec* slot = &g_views[0];
    for (auto& v : g_views)
    {
        if (v.buf == b)
        {
            slot = &v;
            break;
        }
        if (v.serial < slot->serial)
            slot = &v;
    }
    slot->buf = b;
    slot->jx = jit[0], slot->jy = jit[1], slot->pjx = jit[2], slot->pjy = jit[3];
    slot->w = (uint32_t)sz[0], slot->h = (uint32_t)sz[1];
    float rm[4];
    memcpy(rm, p + 138 * 16, 16);
    slot->rx = rm[0], slot->ry = rm[1];
    slot->serial = ++g_viewSerial;
    g_nViewUbs++;
}

static const ViewRec* FindView(ID3D11Buffer* b)
{
    for (auto& v : g_views)
        if (v.serial && v.buf == b)
            return &v;
    return nullptr;
}

// Slow path when the View UB was not seen through Map (e.g. written with UpdateSubresource): copy it
// to a staging buffer and read it back (a GPU sync every frame). Logged once.
static ID3D11Buffer* g_viewStage;
static volatile LONG64 g_nViewReadbacks;
static const ViewRec* ReadBackView(ID3D11DeviceContext* c, ID3D11Buffer* b)
{
    D3D11_BUFFER_DESC bd;
    b->GetDesc(&bd);
    if (bd.ByteWidth < kViewUbSize)
        return nullptr;
    if (!g_viewStage)
    {
        ID3D11Device* d = nullptr;
        c->GetDevice(&d);
        D3D11_BUFFER_DESC sd = {kViewUbSize, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
        d->CreateBuffer(&sd, nullptr, &g_viewStage);
        d->Release();
        if (!g_viewStage)
            return nullptr;
    }
    D3D11_BOX box = {0, 0, 0, kViewUbSize, 1, 1};
    c->CopySubresourceRegion(g_viewStage, 0, 0, 0, 0, b, 0, &box);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(c->Map(g_viewStage, 0, D3D11_MAP_READ, 0, &m)))
        return nullptr;
    NoteViewUb(b, (const uint8_t*)m.pData);
    c->Unmap(g_viewStage, 0);
    if (g_nViewReadbacks++ == 0)
        Log("View constants not seen on Map: reading cb1 back from the GPU (slow path)");
    return FindView(b);
}

// Resource and 2D description behind a view (any view type); null if not a 2D texture.
static ID3D11Resource* ViewResourceAny(ID3D11View* v, D3D11_TEXTURE2D_DESC* d)
{
    if (!v)
        return nullptr;
    ID3D11Resource* r = nullptr;
    v->GetResource(&r);
    ID3D11Texture2D* t = nullptr;
    if (r && SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t)))
    {
        t->GetDesc(d);
        t->Release();
        return r;
    }
    SafeRelease(r);
    return nullptr;
}

// ================================================================== D3D11 context hooks
enum
{
    C_PSSetShader = 9,
    C_DrawIndexed = 12,
    C_Draw = 13,
    C_DrawIndexedInstanced = 20,
    C_DrawInstanced = 21,
    C_OMSetRenderTargets = 33,
    C_OMSetRenderTargetsAndUAVs = 34,
    C_Map = 14,
    C_Unmap = 15,
    C_Dispatch = 41,
    C_CSSetShader = 69,
};
typedef void(STDMETHODCALLTYPE* PFN_PSSetShader)(ID3D11DeviceContext*, ID3D11PixelShader*, ID3D11ClassInstance* const*,
                                                 UINT);
typedef void(STDMETHODCALLTYPE* PFN_DrawIndexed)(ID3D11DeviceContext*, UINT, UINT, INT);
typedef void(STDMETHODCALLTYPE* PFN_Draw)(ID3D11DeviceContext*, UINT, UINT);
typedef void(STDMETHODCALLTYPE* PFN_DrawIndexedInstanced)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
typedef void(STDMETHODCALLTYPE* PFN_DrawInstanced)(ID3D11DeviceContext*, UINT, UINT, UINT, UINT);
typedef void(STDMETHODCALLTYPE* PFN_OMSetRenderTargets)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*,
                                                        ID3D11DepthStencilView*);
typedef void(STDMETHODCALLTYPE* PFN_OMSetRenderTargetsAndUAVs)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*,
                                                               ID3D11DepthStencilView*, UINT, UINT,
                                                               ID3D11UnorderedAccessView* const*, const UINT*);
typedef void(STDMETHODCALLTYPE* PFN_Dispatch)(ID3D11DeviceContext*, UINT, UINT, UINT);
typedef void(STDMETHODCALLTYPE* PFN_CSSetShader)(ID3D11DeviceContext*, ID3D11ComputeShader*, ID3D11ClassInstance* const*,
                                                 UINT);
typedef HRESULT(STDMETHODCALLTYPE* PFN_Map)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT,
                                            D3D11_MAPPED_SUBRESOURCE*);
typedef void(STDMETHODCALLTYPE* PFN_Unmap)(ID3D11DeviceContext*, ID3D11Resource*, UINT);

struct CtxTemplate
{
    void** table;
    void* orig[160];
    bool found;
};
static CtxTemplate g_tmplImm, g_tmplDef;
static inline void* OrigCtx(ID3D11DeviceContext* c, int slot)
{
    return (c->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE ? g_tmplImm : g_tmplDef).orig[slot];
}

static bool RunTaa(ID3D11DeviceContext* c, ShaderRec* s, bool cs);
static volatile bool g_rsPending; // Reflex: the render thread's next D3D call starts a new frame
static void ReflexRenderStart();
static volatile LONG g_enabled = 1;
static ShaderRec* g_curPs;       // immediate context: the game's current PS, if TAA or candidate
static ShaderRec* g_curCs;       // same for the compute shader
static uint64_t g_drawSerial;    // immediate-context draws by the game
static uint64_t g_dlssDrawSerial; // the draw where DLSS replaced TAA (the next TAA draw is skipped too)
static uint64_t g_taaGameSerial;  // the draw where the game's TAA ran (its second draw runs too, no retry)
static ID3D11Resource* g_dlssOut; // identity only: the target DLSS wrote at g_dlssDrawSerial
static volatile LONG64 g_nTaaFrames, g_nDlss, g_nFallback;

static void* g_curPsObj;         // the game's current PS / CS (any), for the pass log
static void* g_curCsObj;

static void STDMETHODCALLTYPE Hk_PSSetShader(ID3D11DeviceContext* c, ID3D11PixelShader* ps,
                                             ID3D11ClassInstance* const* ci, UINT n)
{
    if (!t_inMod && c->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
        g_curPs = FindShader(ps), g_curPsObj = ps;
    ((PFN_PSSetShader)OrigCtx(c, C_PSSetShader))(c, ps, ci, n);
}

static void STDMETHODCALLTYPE Hk_CSSetShader(ID3D11DeviceContext* c, ID3D11ComputeShader* cs,
                                             ID3D11ClassInstance* const* ci, UINT n)
{
    if (!t_inMod && c->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
        g_curCs = FindShader(cs), g_curCsObj = cs;
    ((PFN_CSSetShader)OrigCtx(c, C_CSSetShader))(c, cs, ci, n);
}

static bool SameRt0(ID3D11DeviceContext* c, ID3D11Resource* r)
{
    InModScope guard;
    ID3D11RenderTargetView* rtv = nullptr;
    c->OMGetRenderTargets(1, &rtv, nullptr);
    if (!rtv)
        return false;
    ID3D11Resource* res = nullptr;
    rtv->GetResource(&res);
    rtv->Release();
    if (res)
        res->Release();
    return res == r;
}

// A TAA pass is drawn as two consecutive draws (UE4's responsive-AA stencil split): the draw right
// after the one that ran DLSS (or the game's TAA) belongs to the same frame. Returns true to skip
// the game's draw.
static bool OnTaaDraw(ID3D11DeviceContext* c)
{
    ShaderRec* s = g_curPs;
    uint64_t serial = ++g_drawSerial;
    if (g_dlssDrawSerial && serial == g_dlssDrawSerial + 1)
    {
        g_dlssDrawSerial = 0;
        if (s->kind == SK_Taa || SameRt0(c, g_dlssOut))
            return true; // second draw of the frame: DLSS already wrote the target
    }
    g_dlssDrawSerial = 0;
    if (g_taaGameSerial && serial == g_taaGameSerial + 1)
    {
        g_taaGameSerial = 0; // second draw of a frame where the game's TAA runs: let it run
        return false;
    }
    g_taaGameSerial = 0;
    if (RunTaa(c, s, false))
    {
        g_dlssDrawSerial = serial;
        return true;
    }
    if (s->kind == SK_Taa || s->accepted)
        g_taaGameSerial = serial;
    return false;
}

// ---- back buffer tracking: the menu is drawn right after the first draw into the swap chain's back
// buffer each time the game binds it (no Present hook: swap-chain hooks are fragile with overlays).
static bool g_rtIsBackBuffer;      // RT0 currently bound by the game is a swap-chain buffer
static volatile bool g_bbNewSegment; // back buffer just bound: draw the overlay after the next draw
static struct
{
    void* rtv; // identity only
    bool bb;
} g_rtvCache[16];
static int g_rtvCacheNext;

static bool IsBackBufferRtv(ID3D11RenderTargetView* rtv)
{
    if (!rtv)
        return false;
    for (auto& e : g_rtvCache)
        if (e.rtv == rtv)
            return e.bb;
    bool bb = false;
    ID3D11Resource* r = nullptr;
    rtv->GetResource(&r);
    IDXGIResource* dr = nullptr;
    DXGI_USAGE u = 0;
    if (r && SUCCEEDED(r->QueryInterface(__uuidof(IDXGIResource), (void**)&dr)) && dr && SUCCEEDED(dr->GetUsage(&u)))
        bb = (u & DXGI_USAGE_BACK_BUFFER) != 0;
    SafeRelease(dr);
    SafeRelease(r);
    g_rtvCache[g_rtvCacheNext] = {rtv, bb};
    g_rtvCacheNext = (g_rtvCacheNext + 1) & 15;
    return bb;
}

static void NoteRenderTarget(ID3D11RenderTargetView* rt0)
{
    bool bb = IsBackBufferRtv(rt0);
    if (bb && !g_rtIsBackBuffer)
        g_bbNewSegment = true;
    g_rtIsBackBuffer = bb;
}

static void STDMETHODCALLTYPE Hk_OMSetRenderTargets(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtv,
                                                    ID3D11DepthStencilView* dsv)
{
    if (!t_inMod && c->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
        NoteRenderTarget(n && rtv ? rtv[0] : nullptr);
    ((PFN_OMSetRenderTargets)OrigCtx(c, C_OMSetRenderTargets))(c, n, rtv, dsv);
}

static void STDMETHODCALLTYPE Hk_OMSetRenderTargetsAndUAVs(ID3D11DeviceContext* c, UINT n,
                                                           ID3D11RenderTargetView* const* rtv, ID3D11DepthStencilView* dsv,
                                                           UINT us, UINT nu, ID3D11UnorderedAccessView* const* uav,
                                                           const UINT* cnt)
{
    if (!t_inMod && c->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE && n != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL)
        NoteRenderTarget(n && rtv ? rtv[0] : nullptr);
    ((PFN_OMSetRenderTargetsAndUAVs)OrigCtx(c, C_OMSetRenderTargetsAndUAVs))(c, n, rtv, dsv, us, nu, uav, cnt);
}

// ---- pass log ("passlog" command): every draw/dispatch from one TAA pass to the next, to find the
// game's post-processing chain and final passes.
static volatile LONG g_passLog; // 0 off, 1 armed (starts at the next TAA), 2 logging
static int g_passLogLines;

static void PassLog(ID3D11DeviceContext* c, const char* what, UINT a, UINT b)
{
    InModScope guard;
    char line[300];
    int n;
    bool cs = what[0] == 'D' && what[1] == 'i';
    if (cs)
    {
        ID3D11UnorderedAccessView* u = nullptr;
        c->CSGetUnorderedAccessViews(0, 1, &u);
        D3D11_TEXTURE2D_DESC d = {};
        ID3D11Resource* r = ViewResourceAny(u, &d);
        n = sprintf_s(line, "%s(%u,%u) cs %016llx u0 fmt%d %ux%u", what, a, b, (unsigned long long)ShaderHash(g_curCsObj),
                      r ? (int)d.Format : -1, d.Width, d.Height);
        SafeRelease(r), SafeRelease(u);
    }
    else
    {
        ID3D11RenderTargetView* rt = nullptr;
        c->OMGetRenderTargets(1, &rt, nullptr);
        D3D11_TEXTURE2D_DESC d = {};
        ID3D11Resource* r = ViewResourceAny(rt, &d);
        D3D11_VIEWPORT vp = {};
        UINT nvp = 1;
        c->RSGetViewports(&nvp, &vp);
        n = sprintf_s(line, "%s(%u,%u) ps %016llx rt0 fmt%d %ux%u%s vp %.0fx%.0f", what, a, b,
                      (unsigned long long)ShaderHash(g_curPsObj), r ? (int)d.Format : -1, d.Width, d.Height,
                      g_rtIsBackBuffer ? " BACKBUFFER" : "", vp.Width, vp.Height);
        SafeRelease(r), SafeRelease(rt);
    }
    ID3D11ShaderResourceView* t0 = nullptr;
    if (cs)
        c->CSGetShaderResources(0, 1, &t0);
    else
        c->PSGetShaderResources(0, 1, &t0);
    D3D11_TEXTURE2D_DESC d = {};
    if (ID3D11Resource* r = ViewResourceAny(t0, &d))
    {
        sprintf_s(line + n, sizeof(line) - n, " t0 fmt%d %ux%u", (int)d.Format, d.Width, d.Height);
        r->Release();
    }
    SafeRelease(t0);
    Log("pass %3d %s", g_passLogLines, line);
    if (++g_passLogLines >= 500)
    {
        g_passLog = 0;
        Log("pass log: stopped after 500 passes");
    }
}

static void DrawOverlay(ID3D11DeviceContext* c);

// Common work after the game's draw: the menu overlay.
static inline void AfterDraw(ID3D11DeviceContext* c)
{
    if (g_bbNewSegment && g_rtIsBackBuffer)
    {
        g_bbNewSegment = false;
        DrawOverlay(c);
    }
}

static void STDMETHODCALLTYPE Hk_DrawIndexed(ID3D11DeviceContext* c, UINT ic, UINT si, INT bv)
{
    bool game = !t_inMod && c->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE;
    if (game)
    {
        if (g_curPs ? OnTaaDraw(c) : (++g_drawSerial, false))
            return;
        if (g_passLog == 2)
            PassLog(c, "DrawIndexed", ic, si);
    }
    ((PFN_DrawIndexed)OrigCtx(c, C_DrawIndexed))(c, ic, si, bv);
    if (game)
        AfterDraw(c);
}

static void STDMETHODCALLTYPE Hk_Draw(ID3D11DeviceContext* c, UINT vc, UINT sv)
{
    bool game = !t_inMod && c->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE;
    if (game)
    {
        if (g_curPs ? OnTaaDraw(c) : (++g_drawSerial, false))
            return;
        if (g_passLog == 2)
            PassLog(c, "Draw", vc, sv);
    }
    ((PFN_Draw)OrigCtx(c, C_Draw))(c, vc, sv);
    if (game)
        AfterDraw(c);
}

static void STDMETHODCALLTYPE Hk_DrawIndexedInstanced(ID3D11DeviceContext* c, UINT ic, UINT inst, UINT si, INT bv, UINT sinst)
{
    bool game = !t_inMod && c->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE;
    if (game)
    {
        ++g_drawSerial;
        if (g_passLog == 2)
            PassLog(c, "DrawIndexedInstanced", ic, inst);
    }
    ((PFN_DrawIndexedInstanced)OrigCtx(c, C_DrawIndexedInstanced))(c, ic, inst, si, bv, sinst);
    if (game)
        AfterDraw(c);
}

static void STDMETHODCALLTYPE Hk_DrawInstanced(ID3D11DeviceContext* c, UINT vc, UINT inst, UINT sv, UINT sinst)
{
    bool game = !t_inMod && c->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE;
    if (game)
    {
        ++g_drawSerial;
        if (g_passLog == 2)
            PassLog(c, "DrawInstanced", vc, inst);
    }
    ((PFN_DrawInstanced)OrigCtx(c, C_DrawInstanced))(c, vc, inst, sv, sinst);
    if (game)
        AfterDraw(c);
}

static void STDMETHODCALLTYPE Hk_Dispatch(ID3D11DeviceContext* c, UINT x, UINT y, UINT z)
{
    if (g_rsPending && !t_inMod) // the mod's own calls (DLSS, menu) never start a frame
        ReflexRenderStart();
    bool game = !t_inMod && c->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE;
    if (game && g_curCs && RunTaa(c, g_curCs, true))
        return;
    if (game && g_passLog == 2)
        PassLog(c, "Dispatch", x, y);
    ((PFN_Dispatch)OrigCtx(c, C_Dispatch))(c, x, y, z);
}

static HRESULT STDMETHODCALLTYPE Hk_Map(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, D3D11_MAP type, UINT flags,
                                        D3D11_MAPPED_SUBRESOURCE* m)
{
    if (g_rsPending && !t_inMod) // the mod's own calls (DLSS, menu) never start a frame
        ReflexRenderStart();
    HRESULT hr = ((PFN_Map)OrigCtx(c, C_Map))(c, r, sub, type, flags, m);
    if (FAILED(hr) || !m || !m->pData || sub != 0 || t_inMod || type != D3D11_MAP_WRITE_DISCARD ||
        c->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
        return hr;
    D3D11_RESOURCE_DIMENSION dim;
    r->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_BUFFER)
        return hr;
    D3D11_BUFFER_DESC bd;
    ((ID3D11Buffer*)r)->GetDesc(&bd);
    if (bd.ByteWidth != kViewUbSize || !(bd.BindFlags & D3D11_BIND_CONSTANT_BUFFER) || g_openCount >= 16)
        return hr;
    g_open[g_openCount++] = {(ID3D11Buffer*)r, (const uint8_t*)m->pData};
    return hr;
}

static void STDMETHODCALLTYPE Hk_Unmap(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub)
{
    if (sub == 0 && g_openCount && c->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
        for (int i = 0; i < g_openCount; i++)
            if (g_open[i].buf == (ID3D11Buffer*)r)
            {
                NoteViewUb(g_open[i].buf, g_open[i].p); // still mapped: the game has written it
                g_open[i] = g_open[--g_openCount];
                break;
            }
    ((PFN_Unmap)OrigCtx(c, C_Unmap))(c, r, sub);
}

// D3D11 context vtables are per object and d3d11 swaps slots on Flush; the static template tables in
// d3d11.dll .rdata are what every context copies from, so those are patched (found by matching a
// fresh context's table).
static const struct
{
    int slot;
    void* hook;
} kCtxHooks[] = {
    {C_PSSetShader, (void*)Hk_PSSetShader},
    {C_DrawIndexed, (void*)Hk_DrawIndexed},
    {C_Draw, (void*)Hk_Draw},
    {C_DrawIndexedInstanced, (void*)Hk_DrawIndexedInstanced},
    {C_DrawInstanced, (void*)Hk_DrawInstanced},
    {C_OMSetRenderTargets, (void*)Hk_OMSetRenderTargets},
    {C_OMSetRenderTargetsAndUAVs, (void*)Hk_OMSetRenderTargetsAndUAVs},
    {C_Dispatch, (void*)Hk_Dispatch},
    {C_CSSetShader, (void*)Hk_CSSetShader},
    {C_Map, (void*)Hk_Map},
    {C_Unmap, (void*)Hk_Unmap},
};
static const int kTableSlots = 117; // ID3D11DeviceContext1 up to UpdateSubresource1

static bool FindTemplate(ID3D11DeviceContext* c, CtxTemplate& t, const char* what)
{
    void** live = *(void***)c;
    uint8_t* base = (uint8_t*)GetModuleHandleW(L"d3d11.dll");
    if (!base)
        return false;
    IMAGE_NT_HEADERS64* nt = (IMAGE_NT_HEADERS64*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    IMAGE_SECTION_HEADER* sh = IMAGE_FIRST_SECTION(nt);
    void** best = nullptr;
    int bestScore = 0;
    for (int s = 0; s < nt->FileHeader.NumberOfSections; s++)
    {
        if (sh[s].Characteristics & IMAGE_SCN_MEM_EXECUTE)
            continue;
        uint8_t* p = base + sh[s].VirtualAddress;
        uint8_t* e = p + sh[s].Misc.VirtualSize;
        for (void** q = (void**)p + C_DrawIndexed; (uint8_t*)(q - C_DrawIndexed + kTableSlots) <= e; q++)
        {
            if (*q != live[C_DrawIndexed])
                continue;
            void** tb = q - C_DrawIndexed;
            int score = 0;
            for (int i = 0; i < kTableSlots; i++)
                score += tb[i] == live[i];
            if (score > bestScore)
                bestScore = score, best = tb;
        }
    }
    if (!best || bestScore < 100)
    {
        Log("WARNING: %s context template not found (best match %d/%d)", what, bestScore, kTableSlots);
        return false;
    }
    t.table = best;
    t.found = true;
    Log("%s context template at d3d11+0x%llX (%d/%d slots match)", what,
        (unsigned long long)((uint8_t*)best - base), bestScore, kTableSlots);
    return true;
}

static void PatchTemplate(CtxTemplate& t, ID3D11DeviceContext* c, const char* what)
{
    if (!t.found)
        return;
    void** live = *(void***)c;
    int n = 0;
    for (auto& h : kCtxHooks)
    {
        void** slot = &t.table[h.slot];
        if (*slot == h.hook)
            continue;
        if (*slot != live[h.slot])
        {
            Log("%s template slot %d differs from the live table - not hooked", what, h.slot);
            continue;
        }
        t.orig[h.slot] = *slot;
        MemoryBarrier();
        DWORD old;
        if (VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old))
        {
            *slot = h.hook;
            VirtualProtect(slot, sizeof(void*), old, &old);
            n++;
        }
    }
    Log("%s context template: %d slots hooked", what, n);
}

static void* g_ctxSeen[16];
static int g_ctxSeenCount;

static void HookContext(ID3D11DeviceContext* ctx)
{
    if (!ctx)
        return;
    bool imm = ctx->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE;
    CtxTemplate& t = imm ? g_tmplImm : g_tmplDef;
    void** vt = *(void***)ctx;
    AcquireSRWLockExclusive(&g_vtLock);
    int n = 0;
    for (auto& h : kCtxHooks)
    {
        if (!t.orig[h.slot])
        {
            if (t.found)
                continue;
            t.orig[h.slot] = vt[h.slot]; // no template: hook the object table only (best effort)
        }
        if (vt[h.slot] == t.orig[h.slot])
        {
            DWORD old;
            if (VirtualProtect(&vt[h.slot], sizeof(void*), PAGE_READWRITE, &old))
            {
                vt[h.slot] = h.hook;
                VirtualProtect(&vt[h.slot], sizeof(void*), old, &old);
                n++;
            }
        }
    }
    bool fresh = true;
    for (int i = 0; i < g_ctxSeenCount; i++)
        fresh = fresh && g_ctxSeen[i] != ctx;
    if (fresh && g_ctxSeenCount < 16)
        g_ctxSeen[g_ctxSeenCount++] = ctx;
    ReleaseSRWLockExclusive(&g_vtLock);
    if (fresh)
        Log("Context %p %s hooked (%d live slots patched, template %s)", ctx, imm ? "immediate" : "deferred", n,
            t.found ? "yes" : "NO");
}

static void InstallContextTemplates(ID3D11Device* dev, ID3D11DeviceContext* imm)
{
    if (FindTemplate(imm, g_tmplImm, "Immediate"))
        PatchTemplate(g_tmplImm, imm, "Immediate");
    ID3D11DeviceContext* def = nullptr;
    if (SUCCEEDED(dev->CreateDeferredContext(0, &def)) && def)
    {
        if (FindTemplate(def, g_tmplDef, "Deferred"))
            PatchTemplate(g_tmplDef, def, "Deferred");
        def->Release();
    }
}

// ================================================================== D3D11 device hooks
enum
{
    D_CreatePixelShader = 15,
    D_CreateComputeShader = 18,
    D_GetImmediateContext = 40,
};
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateShader)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, void**);
typedef void(STDMETHODCALLTYPE* PFN_GetImmediateContext)(ID3D11Device*, ID3D11DeviceContext**);

static void EnsureDevice(ID3D11Device* dev);

static HRESULT STDMETHODCALLTYPE Hk_CreatePixelShader(ID3D11Device* d, const void* code, SIZE_T len,
                                                      ID3D11ClassLinkage* l, void** out)
{
    HRESULT hr = ((PFN_CreateShader)Orig(d, D_CreatePixelShader))(d, code, len, l, out);
    if (SUCCEEDED(hr) && out && *out && !t_inMod)
    {
        EnsureDevice(d);
        RegisterShader(code, len, *out, false);
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE Hk_CreateComputeShader(ID3D11Device* d, const void* code, SIZE_T len,
                                                        ID3D11ClassLinkage* l, void** out)
{
    HRESULT hr = ((PFN_CreateShader)Orig(d, D_CreateComputeShader))(d, code, len, l, out);
    if (SUCCEEDED(hr) && out && *out && !t_inMod)
    {
        EnsureDevice(d);
        RegisterShader(code, len, *out, true);
    }
    return hr;
}

static void STDMETHODCALLTYPE Hk_GetImmediateContext(ID3D11Device* d, ID3D11DeviceContext** out)
{
    ((PFN_GetImmediateContext)Orig(d, D_GetImmediateContext))(d, out);
    if (out && *out)
        HookContext(*out);
}

static void HookDeviceVtable(ID3D11Device* dev)
{
    AcquireSRWLockExclusive(&g_vtLock);
    VtRec* r = RecCreate(*(void***)dev);
    if (r)
    {
        PatchSlot(r, D_CreatePixelShader, (void*)Hk_CreatePixelShader);
        PatchSlot(r, D_CreateComputeShader, (void*)Hk_CreateComputeShader);
        PatchSlot(r, D_GetImmediateContext, (void*)Hk_GetImmediateContext);
    }
    ReleaseSRWLockExclusive(&g_vtLock);
}

static void* g_devicesSeen[8];
static volatile LONG g_devicesSeenCount;
static SRWLOCK g_devLock = SRWLOCK_INIT;

static void EnsureDevice(ID3D11Device* dev)
{
    if (!dev)
        return;
    LONG n = g_devicesSeenCount;
    for (LONG i = 0; i < n; i++)
        if (g_devicesSeen[i] == dev)
            return;
    AcquireSRWLockExclusive(&g_devLock);
    for (LONG i = 0; i < g_devicesSeenCount; i++)
        if (g_devicesSeen[i] == dev)
        {
            ReleaseSRWLockExclusive(&g_devLock);
            return;
        }
    if (g_devicesSeenCount < 8)
    {
        g_devicesSeen[g_devicesSeenCount] = dev;
        MemoryBarrier();
        g_devicesSeenCount = g_devicesSeenCount + 1;
    }
    ReleaseSRWLockExclusive(&g_devLock);
    Log("Game D3D11 device %p: feature level %X, creation flags %X", dev, dev->GetFeatureLevel(),
        dev->GetCreationFlags());
    HookDeviceVtable(dev);
    ID3D11DeviceContext* imm = nullptr;
    dev->GetImmediateContext(&imm);
    HookContext(imm);
    SafeRelease(imm);
}

// ================================================================== D3D11CreateDevice interception
// The new device and its immediate context are hooked before the game gets them back: through the
// d3d11.dll export table (later GetProcAddress calls) and every stored copy of the real function
// address in the game's image (its import table).
static PFN_D3D11_CREATE_DEVICE g_realCreateDevice;
static PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN g_realCreateDeviceSc;

static void OnDeviceCreated(const char* fn, HRESULT hr, ID3D11Device** dev, ID3D11DeviceContext** ctx, UINT flags)
{
    Log("%s(flags %X) -> %08lX device %p", fn, flags, hr, dev ? *dev : nullptr);
    if (FAILED(hr))
        return;
    if (dev && *dev)
    {
        IDXGIDevice* dx = nullptr;
        if (SUCCEEDED((*dev)->QueryInterface(__uuidof(IDXGIDevice), (void**)&dx)) && dx)
        {
            IDXGIAdapter* ad = nullptr;
            DXGI_ADAPTER_DESC d = {};
            if (SUCCEEDED(dx->GetAdapter(&ad)) && ad && SUCCEEDED(ad->GetDesc(&d)))
                Log("Adapter: %ls (vendor %04X, %llu MB VRAM)", d.Description, d.VendorId,
                    (unsigned long long)(d.DedicatedVideoMemory >> 20));
            SafeRelease(ad);
            dx->Release();
        }
        EnsureDevice(*dev);
    }
    if (ctx && *ctx)
        HookContext(*ctx);
}

static HRESULT WINAPI Hk_D3D11CreateDevice(IDXGIAdapter* a, D3D_DRIVER_TYPE t, HMODULE sw, UINT flags,
                                           const D3D_FEATURE_LEVEL* fl, UINT n, UINT sdk, ID3D11Device** dev,
                                           D3D_FEATURE_LEVEL* got, ID3D11DeviceContext** ctx)
{
    HRESULT hr = g_realCreateDevice(a, t, sw, flags, fl, n, sdk, dev, got, ctx);
    if (!t_inMod)
        OnDeviceCreated("D3D11CreateDevice", hr, dev, ctx, flags);
    return hr;
}

static HRESULT WINAPI Hk_D3D11CreateDeviceAndSwapChain(IDXGIAdapter* a, D3D_DRIVER_TYPE t, HMODULE sw, UINT flags,
                                                       const D3D_FEATURE_LEVEL* fl, UINT n, UINT sdk,
                                                       const DXGI_SWAP_CHAIN_DESC* sd, IDXGISwapChain** sc,
                                                       ID3D11Device** dev, D3D_FEATURE_LEVEL* got,
                                                       ID3D11DeviceContext** ctx)
{
    HRESULT hr = g_realCreateDeviceSc(a, t, sw, flags, fl, n, sdk, sd, sc, dev, got, ctx);
    if (!t_inMod)
        OnDeviceCreated("D3D11CreateDeviceAndSwapChain", hr, dev, ctx, flags);
    return hr;
}

// A jmp stub inside 2 GB above `base`, so its address fits a 32-bit export RVA.
static uint8_t* StubAbove(uint8_t* base, uint32_t imageSize, void* target)
{
    static uint8_t* page;
    static size_t used;
    if (!page)
    {
        for (uintptr_t a = ((uintptr_t)base + imageSize + 0xFFFF) & ~(uintptr_t)0xFFFF;
             a < (uintptr_t)base + 0x7FFF0000ull; a += 0x10000)
        {
            page = (uint8_t*)VirtualAlloc((void*)a, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
            if (page)
                break;
        }
        if (!page)
            return nullptr;
    }
    if (used + 16 > 0x1000)
        return nullptr;
    uint8_t* s = page + used;
    used += 16;
    s[0] = 0xFF;
    s[1] = 0x25;
    *(int32_t*)(s + 2) = 0;
    *(void**)(s + 6) = target;
    FlushInstructionCache(GetCurrentProcess(), s, 16);
    return s;
}

static bool PatchExport(HMODULE mod, const char* name, void* hook)
{
    uint8_t* base = (uint8_t*)mod;
    IMAGE_NT_HEADERS64* nt = (IMAGE_NT_HEADERS64*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    IMAGE_DATA_DIRECTORY dd = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!dd.VirtualAddress)
        return false;
    IMAGE_EXPORT_DIRECTORY* ed = (IMAGE_EXPORT_DIRECTORY*)(base + dd.VirtualAddress);
    uint32_t* names = (uint32_t*)(base + ed->AddressOfNames);
    uint16_t* ords = (uint16_t*)(base + ed->AddressOfNameOrdinals);
    uint32_t* funcs = (uint32_t*)(base + ed->AddressOfFunctions);
    for (DWORD i = 0; i < ed->NumberOfNames; i++)
    {
        if (strcmp((const char*)(base + names[i]), name) != 0)
            continue;
        uint8_t* stub = StubAbove(base, nt->OptionalHeader.SizeOfImage, hook);
        if (!stub)
            return false;
        uint32_t* slot = &funcs[ords[i]];
        DWORD old;
        if (!VirtualProtect(slot, 4, PAGE_READWRITE, &old))
            return false;
        *slot = (uint32_t)(stub - base);
        VirtualProtect(slot, 4, old, &old);
        return true;
    }
    return false;
}

// Replaces every stored copy of real[i] with hook[i] in the game's own image.
static int PatchGamePointers(void* const* real, void* const* hook, int count)
{
    uint8_t* base = (uint8_t*)GetModuleHandleW(nullptr);
    IMAGE_NT_HEADERS64* nt = (IMAGE_NT_HEADERS64*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    uint8_t* end = base + nt->OptionalHeader.SizeOfImage;
    int patched = 0;
    for (uint8_t* p = base; p < end;)
    {
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery(p, &mi, sizeof(mi)))
            break;
        uint8_t* rEnd = (uint8_t*)mi.BaseAddress + mi.RegionSize;
        if (rEnd > end)
            rEnd = end;
        DWORD pr = mi.Protect & 0xFF;
        bool readable = mi.State == MEM_COMMIT && !(mi.Protect & PAGE_GUARD) && pr != PAGE_NOACCESS && pr != PAGE_EXECUTE;
        if (readable)
        {
            for (void** q = (void**)mi.BaseAddress; (uint8_t*)(q + 1) <= rEnd; q++)
                for (int i = 0; i < count; i++)
                    if (*q == real[i])
                    {
                        DWORD old;
                        if (VirtualProtect(q, sizeof(void*), PAGE_READWRITE, &old))
                        {
                            *q = hook[i];
                            VirtualProtect(q, sizeof(void*), old, &old);
                            patched++;
                        }
                    }
        }
        p = rEnd;
    }
    return patched;
}

static void HookDeviceCreation(HMODULE d3d11)
{
    g_realCreateDevice = (PFN_D3D11_CREATE_DEVICE)GetProcAddress(d3d11, "D3D11CreateDevice");
    g_realCreateDeviceSc = (PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN)GetProcAddress(d3d11, "D3D11CreateDeviceAndSwapChain");
    if (!g_realCreateDevice || !g_realCreateDeviceSc)
        return;
    bool a = PatchExport(d3d11, "D3D11CreateDevice", (void*)Hk_D3D11CreateDevice);
    bool b = PatchExport(d3d11, "D3D11CreateDeviceAndSwapChain", (void*)Hk_D3D11CreateDeviceAndSwapChain);
    void* real[2] = {(void*)g_realCreateDevice, (void*)g_realCreateDeviceSc};
    void* hook[2] = {(void*)Hk_D3D11CreateDevice, (void*)Hk_D3D11CreateDeviceAndSwapChain};
    int n = PatchGamePointers(real, hook, 2);
    Log("Device creation hooks: export table %s/%s, %d stored game pointer(s) replaced", a ? "ok" : "FAILED",
        b ? "ok" : "FAILED", n);
}

// ================================================================== diagnostics
static volatile LONG g_wantDiag, g_wantReset, g_wantRecreate;
static LONG g_diagIndex;

// Copies subresource 0 of a 2D texture to a staging texture and maps it (render thread; a GPU sync).
static bool ReadTexture(ID3D11DeviceContext* c, ID3D11Resource* tex, std::vector<uint8_t>& out, uint32_t& w,
                        uint32_t& h, uint32_t& pitch, DXGI_FORMAT& fmt)
{
    D3D11_TEXTURE2D_DESC d;
    ((ID3D11Texture2D*)tex)->GetDesc(&d);
    ID3D11Device* dev = nullptr;
    c->GetDevice(&dev);
    D3D11_TEXTURE2D_DESC sd = d;
    sd.MipLevels = 1, sd.ArraySize = 1, sd.SampleDesc = {1, 0};
    sd.Usage = D3D11_USAGE_STAGING, sd.BindFlags = 0, sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ, sd.MiscFlags = 0;
    ID3D11Texture2D* st = nullptr;
    HRESULT hr = dev->CreateTexture2D(&sd, nullptr, &st);
    dev->Release();
    if (FAILED(hr))
        return false;
    c->CopySubresourceRegion(st, 0, 0, 0, 0, tex, 0, nullptr);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(c->Map(st, 0, D3D11_MAP_READ, 0, &m)))
    {
        st->Release();
        return false;
    }
    w = d.Width, h = d.Height, pitch = m.RowPitch, fmt = d.Format;
    out.assign((const uint8_t*)m.pData, (const uint8_t*)m.pData + (size_t)m.RowPitch * d.Height);
    c->Unmap(st, 0);
    st->Release();
    return true;
}

static float HalfToFloat(uint16_t h)
{
    uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023, u;
    if (e == 0)
        u = m ? 0 : s << 31; // denormals are noise here
    else if (e == 31)
        u = (s << 31) | 0x7F800000 | (m << 13);
    else
        u = (s << 31) | ((e + 112) << 23) | (m << 13);
    float f;
    memcpy(&f, &u, 4);
    return f;
}

static bool WriteBmp(const wchar_t* path, const std::vector<uint8_t>& bgr, uint32_t w, uint32_t h)
{
    FILE* f = nullptr;
    if (_wfopen_s(&f, path, L"wb") != 0 || !f)
        return false;
    uint32_t row = (w * 3 + 3) & ~3u, size = 54 + row * h;
    uint8_t hd[54] = {'B', 'M'};
    memcpy(hd + 2, &size, 4);
    uint32_t v = 54;
    memcpy(hd + 10, &v, 4);
    v = 40;
    memcpy(hd + 14, &v, 4);
    memcpy(hd + 18, &w, 4);
    int32_t nh = -(int32_t)h; // top-down
    memcpy(hd + 22, &nh, 4);
    hd[26] = 1, hd[28] = 24;
    fwrite(hd, 1, 54, f);
    std::vector<uint8_t> line(row, 0);
    for (uint32_t y = 0; y < h; y++)
    {
        memcpy(line.data(), &bgr[(size_t)y * w * 3], (size_t)w * 3);
        fwrite(line.data(), 1, row, f);
    }
    fclose(f);
    return true;
}

// Logs motion-vector statistics and saves a quarter-resolution motion image (hue = direction,
// brightness = log magnitude, black = no motion). Small on purpose: about 0.7 MB at 2560x1440.
static void DiagMotion(ID3D11DeviceContext* c, ID3D11Resource* mv, ID3D11Resource* vel, float jx, float jy)
{
    std::vector<uint8_t> m, v;
    uint32_t w, h, pitch, vw, vh, vpitch;
    DXGI_FORMAT f, vf;
    if (!ReadTexture(c, mv, m, w, h, pitch, f) || !ReadTexture(c, vel, v, vw, vh, vpitch, vf) || vw != w || vh != h)
    {
        Log("diag: readback failed");
        return;
    }
    double sum = 0, maxv = 0;
    uint64_t n = 0, written = 0, still = 0, big = 0;
    for (uint32_t y = 0; y < h; y += 2)
        for (uint32_t x = 0; x < w; x += 2)
        {
            const uint16_t* p = (const uint16_t*)(m.data() + (size_t)y * pitch + x * 4);
            float mx = HalfToFloat(p[0]), my = HalfToFloat(p[1]);
            double len = sqrt((double)mx * mx + (double)my * my);
            sum += len, maxv = std::max(maxv, len), n++;
            still += len < 0.01, big += len > 64;
            written += *(const uint16_t*)(v.data() + (size_t)y * vpitch + x * 8) != 0;
        }
    Log("diag: MV %ux%u px: mean %.3f max %.1f, still %.1f%%, >64px %.2f%%, from velocity buffer %.1f%% "
        "(rest camera), jitter %.4f %.4f px",
        w, h, sum / n, maxv, 100.0 * still / n, 100.0 * big / n, 100.0 * written / n, jx, jy);
    uint32_t ow = w / 4, oh = h / 4;
    std::vector<uint8_t> img((size_t)ow * oh * 3);
    for (uint32_t y = 0; y < oh; y++)
        for (uint32_t x = 0; x < ow; x++)
        {
            const uint16_t* p = (const uint16_t*)(m.data() + (size_t)(y * 4) * pitch + (x * 4) * 4);
            float mx = HalfToFloat(p[0]), my = HalfToFloat(p[1]);
            float len = sqrtf(mx * mx + my * my);
            float val = std::min(1.0f, log2f(1.0f + len) / 6.0f); // 63 px = full brightness
            float hue = (atan2f(my, mx) / 6.2831853f + 0.5f) * 6.0f;
            float rgb[3];
            for (int k = 0; k < 3; k++)
            {
                float t = fmodf(hue + (float)(k * 2), 6.0f);
                rgb[k] = std::max(0.0f, std::min(1.0f, fabsf(t - 3.0f) - 1.0f));
            }
            uint8_t* o = &img[((size_t)y * ow + x) * 3];
            o[0] = (uint8_t)(rgb[2] * val * 255), o[1] = (uint8_t)(rgb[1] * val * 255), o[2] = (uint8_t)(rgb[0] * val * 255);
        }
    wchar_t p[MAX_PATH];
    swprintf_s(p, L"%sdiag_%ld_motion.bmp", g_outDir, InterlockedIncrement(&g_diagIndex));
    if (WriteBmp(p, img, ow, oh))
        Log("diag: motion image %ls (%ux%u)", p, ow, oh);
}

// ================================================================== GPU breadcrumbs
// An event query after each stage of a frame (the game's work up to TAA, the mod's DLSS steps, the menu
// overlay, Present). The render thread polls them without flushing; when the device is lost (DXGI
// DEVICE_HUNG / REMOVED), CrumbDump logs which stages the GPU finished in the last 8 frames: the first
// stage not done is where the GPU stopped.
enum { kCrFrame, kCrPrep, kCrEval, kCrEvalDone, kCrFinish, kCrOverlay, kCrOverlayDone, kCrPresent, kCrCount };
static const char* const kCrNames[] = {"frame start", "DLSS prep", "DLSS evaluate", "DLSS evaluated", "DLSS finish+copy",
                                       "menu overlay", "menu overlay done", "Present"};
struct CrumbFrame
{
    uint64_t frame;
    ID3D11Query* q[kCrCount];
    bool issued[kCrCount], done[kCrCount];
    double t[kCrCount];
};
static CrumbFrame g_cr[8];
static uint64_t g_crFrame;
static ID3D11Device* g_crDev;          // AddRef'd, render thread sets it once
static ID3D11DeviceContext* g_crCtx;   // the game's immediate context (AddRef'd)
static bool g_crFailed;

static void Crumb(ID3D11DeviceContext* c, int stage)
{
    if (!g_cfg.gpuCrumbs || g_crFailed || !c || c->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
        return;
    InModScope guard;
    if (!g_crDev)
    {
        c->GetDevice(&g_crDev);
        D3D11_QUERY_DESC qd = {D3D11_QUERY_EVENT, 0};
        for (auto& f : g_cr)
            for (auto& q : f.q)
                if (FAILED(g_crDev->CreateQuery(&qd, &q)))
                    g_crFailed = true;
        if (g_crFailed)
            return Log("GPU breadcrumbs unavailable");
        g_crCtx = c, c->AddRef();
        Log("GPU breadcrumbs on");
    }
    if (stage == kCrFrame)
    {
        CrumbFrame& f = g_cr[++g_crFrame & 7];
        f.frame = g_crFrame;
        memset(f.issued, 0, sizeof(f.issued)), memset(f.done, 0, sizeof(f.done));
    }
    CrumbFrame& f = g_cr[g_crFrame & 7];
    c->End(f.q[stage]);
    f.issued[stage] = true, f.done[stage] = false, f.t[stage] = NowSec();
    if (stage != kCrPresent)
        return;
    for (auto& o : g_cr) // which stages has the GPU finished (no flush, no wait)
        for (int s = 0; s < kCrCount; s++)
        {
            BOOL b = FALSE;
            if (o.issued[s] && !o.done[s] && c->GetData(o.q[s], &b, sizeof(b), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK)
                o.done[s] = true;
        }
}
static void CrumbDump(const char* via, HRESULT hr);

// ================================================================== DLSS
static bool g_ngxReady, g_ngxFailed;
static NVSDK_NGX_Parameter* g_ngxCaps;
static NVSDK_NGX_Parameter* g_ngxParams;
static ID3DDeviceContextState* g_modState;
static ID3D11ComputeShader *g_csPrep, *g_csFinish;
static ID3D11Buffer *g_prepCB, *g_finishCB;
static int g_evalFailures;
static uint64_t g_frame;
static char g_lastFallback[128];
// The game's depth texture and the mod's R32_FLOAT_X8X24 view of it (held, compared by identity).
static ID3D11Resource* g_depthRes;
static ID3D11ShaderResourceView* g_depthSrv;

struct DlssView
{
    uint32_t w, h;   // render size (inputs)
    uint32_t ow, oh; // output size (== w, h for DLAA)
    DXGI_FORMAT finFmt; // format of the game's TAA output (the mod's final texture is copied into it)
    int flags, preset;
    NVSDK_NGX_Handle* handle;
    ID3D11Texture2D *depth, *mv, *out, *fin;
    ID3D11UnorderedAccessView *depthUav, *mvUav, *outUav, *finUav;
    ID3D11ShaderResourceView* outSrv;
    bool reset;
    uint64_t lastUse;
};
// One DLSS feature at a time: a second one (e.g. DLAA plus upscaling while switching) costs hundreds
// of MB, and on a 4 GB GPU that overcommit hung the GPU (DXGI_ERROR_DEVICE_HUNG) after fast F10 presses.
static DlssView g_dv[1];
// Set when DLSS is switched or the render resolution cvars are written: the game needs a few frames to
// rebuild its render targets, and DLSS waits (game TAA runs) instead of creating a feature for them.
static volatile double g_resChangedAt = -10.0;
// Staged settings (the switch failsafe, see StagedApply): what the menu shows and saves.
struct UiSettings
{
    int enabled, upscale, preset, reflex, reflexSleep;
    float scale;
};
static UiSettings g_ui;
static volatile bool g_uiInit;
static volatile double g_uiChangedAt, g_lastSwitchAt = -10.0, g_holdUntil;
static int g_holdStep; // 0 no hold, 1 Reflex held before a switch, 2 held after it
static bool SwitchPending();
static const double kResSettleSec = 0.5;

static void Fallback(const char* why)
{
    g_nFallback++;
    static int logged;
    if (strcmp(g_lastFallback, why) != 0 && logged < 60)
    {
        logged++;
        strncpy_s(g_lastFallback, why, _TRUNCATE);
        Log("Game TAA used: %s", why);
    }
}

static void NVSDK_CONV NgxLog(const char* msg, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature)
{
    size_t n = strlen(msg);
    while (n && (msg[n - 1] == '\n' || msg[n - 1] == '\r'))
        n--;
    Log("NGX: %.*s", (int)n, msg);
}

static bool InitNgx(ID3D11DeviceContext* c)
{
    if (g_ngxReady || g_ngxFailed)
        return g_ngxReady;
    g_ngxFailed = true; // until proven otherwise
    ID3D11Device* dev = nullptr;
    c->GetDevice(&dev);
    ID3D11Device1* dev1 = nullptr;
    dev->QueryInterface(__uuidof(ID3D11Device1), (void**)&dev1);
    dev->Release();
    if (!dev1)
    {
        Log("ERROR: ID3D11Device1 not available");
        return false;
    }
    D3D_FEATURE_LEVEL fl = dev1->GetFeatureLevel();
    HRESULT hr = dev1->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device1), nullptr,
                                                &g_modState);
    D3D11_BUFFER_DESC cbd = {256, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
    if (SUCCEEDED(hr))
        hr = dev1->CreateBuffer(&cbd, nullptr, &g_prepCB);
    if (SUCCEEDED(hr))
        hr = dev1->CreateBuffer(&cbd, nullptr, &g_finishCB);
    if (SUCCEEDED(hr))
        hr = dev1->CreateComputeShader(g_prepCode, sizeof(g_prepCode), nullptr, &g_csPrep);
    if (SUCCEEDED(hr))
        hr = dev1->CreateComputeShader(g_finishCode, sizeof(g_finishCode), nullptr, &g_csFinish);
    if (FAILED(hr))
    {
        Log("ERROR: mod state/shader creation failed %08lX", hr);
        dev1->Release();
        return false;
    }
    const wchar_t* paths[] = {g_dllDir};
    NVSDK_NGX_FeatureCommonInfo info = {};
    info.PathListInfo.Path = paths;
    info.PathListInfo.Length = 1;
    info.LoggingInfo.LoggingCallback = NgxLog;
    info.LoggingInfo.MinimumLoggingLevel = (NVSDK_NGX_Logging_Level)std::min(std::max(g_cfg.ngxLogging, 0), 2);
    NVSDK_NGX_Result r = NVSDK_NGX_D3D11_Init_with_ProjectID("5d7e2b9c-41a6-4f3e-8c2d-b13a9e6f0c47",
                                                             NVSDK_NGX_ENGINE_TYPE_CUSTOM, MOD_VERSION, g_outDir, dev1,
                                                             &info);
    dev1->Release();
    Log("NGX D3D11 init -> %08X", (unsigned)r);
    if (NVSDK_NGX_FAILED(r))
        return false;
    r = NVSDK_NGX_D3D11_GetCapabilityParameters(&g_ngxCaps);
    if (NVSDK_NGX_FAILED(r) || !g_ngxCaps)
    {
        Log("ERROR: NGX capability parameters failed %08X", (unsigned)r);
        return false;
    }
    int avail = 0, needDriver = 0;
    unsigned major = 0, minor = 0;
    g_ngxCaps->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &avail);
    g_ngxCaps->Get(NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &needDriver);
    g_ngxCaps->Get(NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMajor, &major);
    g_ngxCaps->Get(NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMinor, &minor);
    Log("DLSS available=%d needsDriver=%d (min %u.%u)", avail, needDriver, major, minor);
    if (!avail)
        return false;
    r = NVSDK_NGX_D3D11_AllocateParameters(&g_ngxParams);
    if (NVSDK_NGX_FAILED(r) || !g_ngxParams)
    {
        Log("ERROR: NGX parameter allocation failed %08X", (unsigned)r);
        return false;
    }
    g_ngxReady = true;
    g_ngxFailed = false;
    return true;
}

static void ReleaseView(DlssView& v)
{
    if (v.handle)
        NVSDK_NGX_D3D11_ReleaseFeature(v.handle);
    SafeRelease(v.depth), SafeRelease(v.mv), SafeRelease(v.out), SafeRelease(v.fin);
    SafeRelease(v.depthUav), SafeRelease(v.mvUav), SafeRelease(v.outUav), SafeRelease(v.finUav), SafeRelease(v.outSrv);
    v = DlssView{};
}

static DlssView* GetView(ID3D11DeviceContext* c, uint32_t w, uint32_t h, uint32_t ow, uint32_t oh, DXGI_FORMAT finFmt)
{
    int flags = g_cfg.createFlags, preset = g_cfg.preset;
    for (auto& v : g_dv)
        if (v.handle && v.w == w && v.h == h && v.ow == ow && v.oh == oh && v.finFmt == finFmt && v.flags == flags && v.preset == preset)
        {
            v.lastUse = g_frame;
            return &v;
        }
    DlssView* slot = &g_dv[0];
    for (auto& v : g_dv)
        if (!v.handle || v.lastUse < slot->lastUse)
            slot = &v;
    ReleaseView(*slot);
    ID3D11Device* dev = nullptr;
    c->GetDevice(&dev);
    auto tex = [&](uint32_t tw, uint32_t th, DXGI_FORMAT f, ID3D11Texture2D** out, ID3D11UnorderedAccessView** uav) {
        D3D11_TEXTURE2D_DESC d = {tw, th, 1, 1, f, {1, 0}, D3D11_USAGE_DEFAULT,
                                  D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0};
        return SUCCEEDED(dev->CreateTexture2D(&d, nullptr, out)) &&
               SUCCEEDED(dev->CreateUnorderedAccessView(*out, nullptr, uav));
    };
    bool ok = tex(w, h, DXGI_FORMAT_R32_FLOAT, &slot->depth, &slot->depthUav) &&
              tex(w, h, DXGI_FORMAT_R16G16_FLOAT, &slot->mv, &slot->mvUav) &&
              tex(ow, oh, DXGI_FORMAT_R16G16B16A16_FLOAT, &slot->out, &slot->outUav) &&
              tex(ow, oh, finFmt, &slot->fin, &slot->finUav) &&
              SUCCEEDED(dev->CreateShaderResourceView(slot->out, nullptr, &slot->outSrv));
    dev->Release();
    if (!ok)
    {
        Log("ERROR: DLSS working textures (%ux%u -> %ux%u) could not be created", w, h, ow, oh);
        ReleaseView(*slot);
        return nullptr;
    }
    NVSDK_NGX_Parameter* p = g_ngxParams;
    if (preset > 0)
    {
        p->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, (unsigned)preset);
        p->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, (unsigned)preset);
        p->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, (unsigned)preset);
        p->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance, (unsigned)preset);
        p->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, (unsigned)preset);
    }
    float ratio = (float)w / (float)ow;
    NVSDK_NGX_PerfQuality_Value q = ratio >= 0.99f   ? NVSDK_NGX_PerfQuality_Value_DLAA
                                    : ratio >= 0.65f ? NVSDK_NGX_PerfQuality_Value_MaxQuality
                                    : ratio >= 0.56f ? NVSDK_NGX_PerfQuality_Value_Balanced
                                    : ratio >= 0.45f ? NVSDK_NGX_PerfQuality_Value_MaxPerf
                                                     : NVSDK_NGX_PerfQuality_Value_UltraPerformance;
    static const char* kQ[] = {"Performance", "Balanced", "Quality", "UltraPerformance", "UltraQuality", "DLAA"};
    NVSDK_NGX_DLSS_Create_Params cp = {};
    cp.Feature.InWidth = w;
    cp.Feature.InHeight = h;
    cp.Feature.InTargetWidth = ow;
    cp.Feature.InTargetHeight = oh;
    cp.Feature.InPerfQualityValue = q;
    cp.InFeatureCreateFlags = flags;
    NVSDK_NGX_Result r = NGX_D3D11_CREATE_DLSS_EXT(c, &slot->handle, p, &cp);
    Log("DLSS feature %ux%u -> %ux%u (%s, preset %d, flags %X) -> %08X", w, h, ow, oh,
        (unsigned)q < 6 ? kQ[q] : "?", preset, flags, (unsigned)r);
    if (NVSDK_NGX_FAILED(r) || !slot->handle)
    {
        slot->handle = nullptr;
        ReleaseView(*slot);
        return nullptr;
    }
    slot->w = w, slot->h = h, slot->ow = ow, slot->oh = oh, slot->finFmt = finFmt, slot->flags = flags, slot->preset = preset;
    slot->reset = true, slot->lastUse = g_frame;
    return slot;
}

static ID3D11Resource* ViewResource(ID3D11View* v, D3D11_TEXTURE2D_DESC* d)
{
    if (!v)
        return nullptr;
    ID3D11Resource* r = nullptr;
    v->GetResource(&r);
    ID3D11Texture2D* t = nullptr;
    if (r && SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t)))
    {
        t->GetDesc(d);
        t->Release();
        return r;
    }
    SafeRelease(r);
    return nullptr;
}

static void SetCB(ID3D11DeviceContext* c, ID3D11Buffer* b, const float* k)
{
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(c->Map(b, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
    {
        memcpy(m.pData, k, 32);
        c->Unmap(b, 0);
    }
}

static const char* FmtName(DXGI_FORMAT f)
{
    switch (f)
    {
    case DXGI_FORMAT_R32G8X24_TYPELESS: return "R32G8X24";
    case DXGI_FORMAT_R11G11B10_FLOAT: return "R11G11B10F";
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return "RGBA16F";
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return "RGBA16_TYPELESS";
    case DXGI_FORMAT_R16G16B16A16_UNORM: return "RGBA16_UNORM";
    case DXGI_FORMAT_R16G16_UNORM: return "RG16_UNORM";
    case DXGI_FORMAT_R8G8B8A8_UNORM: return "RGBA8";
    case DXGI_FORMAT_R24G8_TYPELESS: return "R24G8";
    default: return nullptr;
    }
}

static bool IsColorFmt(DXGI_FORMAT f)
{
    return f == DXGI_FORMAT_R11G11B10_FLOAT || f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R16G16B16A16_TYPELESS;
}

// Inputs and outputs of one TAA draw/dispatch, found by format and size rather than slot, so TAA
// variants (pixel or compute, upsampling or not) with other layouts work too.
struct TaaIo
{
    ID3D11ShaderResourceView* srv[8];
    ID3D11Resource* res[8];
    D3D11_TEXTURE2D_DESC desc[8];
    ID3D11Resource* out[2]; // RT0/RT1 or UAV0/UAV1
    D3D11_TEXTURE2D_DESC outDesc[2];
    ID3D11Buffer* cb[4];
    UINT cbFirst[4], cbNum[4];
    D3D11_VIEWPORT vp;
    int depth = -1, color = -1, vel = -1;
    void Release()
    {
        for (int i = 0; i < 8; i++)
            SafeRelease(srv[i]), SafeRelease(res[i]);
        for (auto& o : out)
            SafeRelease(o);
        for (auto& b : cb)
            SafeRelease(b);
    }
};

static ID3D11Resource* Tex2D(ID3D11View* v, D3D11_TEXTURE2D_DESC* d)
{
    return ViewResource(v, d);
}

static void Describe(ShaderRec* s, TaaIo& io, const ViewRec* vr, const char* verdict)
{
    char b[1200];
    int n = _snprintf_s(b, _TRUNCATE, "%s %016llx (%s): ", s->cs ? "CS" : "PS", (unsigned long long)s->hash, verdict);
    for (int i = 0; i < 8 && n > 0 && n < 1000; i++)
        if (io.res[i])
        {
            const char* f = FmtName(io.desc[i].Format);
            char fb[16];
            if (!f)
                sprintf_s(fb, "fmt%d", (int)io.desc[i].Format), f = fb;
            n += _snprintf_s(b + n, sizeof(b) - n, _TRUNCATE, "t%d %s %ux%u; ", i, f, io.desc[i].Width, io.desc[i].Height);
        }
    for (int i = 0; i < 2 && n > 0 && n < 1100; i++)
        if (io.out[i])
        {
            const char* f = FmtName(io.outDesc[i].Format);
            char fb[16];
            if (!f)
                sprintf_s(fb, "fmt%d", (int)io.outDesc[i].Format), f = fb;
            n += _snprintf_s(b + n, sizeof(b) - n, _TRUNCATE, "%s%d %s %ux%u; ", s->cs ? "u" : "rt", i, f,
                             io.outDesc[i].Width, io.outDesc[i].Height);
        }
    if (n > 0 && n < 1150)
        _snprintf_s(b + n, sizeof(b) - n, _TRUNCATE, "vp %.0fx%.0f, view %ux%u @%.0f,%.0f", io.vp.Width, io.vp.Height,
                    vr ? vr->w : 0, vr ? vr->h : 0, vr ? vr->rx : 0.f, vr ? vr->ry : 0.f);
    Log("%s", b);
}

static DXGI_FORMAT TypedFmt(DXGI_FORMAT f)
{
    return f == DXGI_FORMAT_R16G16B16A16_TYPELESS ? DXGI_FORMAT_R16G16B16A16_FLOAT : f;
}

// Runs DLSS in place of a TAA draw or dispatch. Returns false to let the game's pass run.
static uint32_t g_inW, g_inH, g_outW, g_outH; // last DLSS frame: render and output size
static IDXGIAdapter3* g_adapter3;               // the game's GPU, for the VRAM line in the status log

static void NoteAdapter(ID3D11DeviceContext* c)
{
    if (g_adapter3)
        return;
    ID3D11Device* d = nullptr;
    c->GetDevice(&d);
    IDXGIDevice* dx = nullptr;
    IDXGIAdapter* a = nullptr;
    if (SUCCEEDED(d->QueryInterface(__uuidof(IDXGIDevice), (void**)&dx)) && SUCCEEDED(dx->GetAdapter(&a)))
        a->QueryInterface(__uuidof(IDXGIAdapter3), (void**)&g_adapter3);
    SafeRelease(a), SafeRelease(dx), SafeRelease(d);
}

static bool RunTaa(ID3D11DeviceContext* c, ShaderRec* s, bool cs)
{
    bool known = s->kind == SK_Taa;
    if (known || s->accepted)
    {
        if (g_passLog == 2 && g_passLogLines > 0)
        {
            g_passLog = 0;
            Log("pass log: next TAA reached, %d passes", g_passLogLines);
        }
        else if (g_passLog == 1)
        {
            g_passLog = 2, g_passLogLines = 0;
            Log("pass log: start at TAA %016llx", (unsigned long long)s->hash);
        }
    }
    if (!g_enabled)
    {
        if (known)
            g_nTaaFrames++;
        return false;
    }
    InModScope guard;
    ID3D11DeviceContext1* c1 = nullptr;
    if (FAILED(c->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&c1)) || !c1)
        return false;
    TaaIo io = {};
    if (cs)
    {
        c->CSGetShaderResources(0, 8, io.srv);
        c1->CSGetConstantBuffers1(0, 4, io.cb, io.cbFirst, io.cbNum);
        ID3D11UnorderedAccessView* u[2] = {};
        c->CSGetUnorderedAccessViews(0, 2, u);
        for (int i = 0; i < 2; i++)
            io.out[i] = Tex2D(u[i], &io.outDesc[i]), SafeRelease(u[i]);
    }
    else
    {
        c->PSGetShaderResources(0, 8, io.srv);
        c1->PSGetConstantBuffers1(0, 4, io.cb, io.cbFirst, io.cbNum);
        ID3D11RenderTargetView* r[2] = {};
        c->OMGetRenderTargets(2, r, nullptr);
        for (int i = 0; i < 2; i++)
            io.out[i] = Tex2D(r[i], &io.outDesc[i]), SafeRelease(r[i]);
        UINT nvp = 1;
        c->RSGetViewports(&nvp, &io.vp);
    }
    for (int i = 0; i < 8; i++)
        io.res[i] = Tex2D(io.srv[i], &io.desc[i]);

    // View constants (render size, jitter): the View UB is cb1 in UE4's shaders; any slot accepted.
    const ViewRec* vr = nullptr;
    int cbView = -1;
    for (int i = 0; i < 4 && !vr; i++)
        if (io.cb[i] && (vr = FindView(io.cb[i])) != nullptr)
            cbView = i;
    if (!vr && known && io.cb[1])
        if ((vr = ReadBackView(c, io.cb[1])) != nullptr)
            cbView = 1;

    const char* why = nullptr;
    uint32_t w = vr ? vr->w : 0, h = vr ? vr->h : 0, ow = 0, oh = 0;
    if (!vr)
        why = "View constants (jitter) not found";
    else if (vr->rx != 0 || vr->ry != 0)
        why = "view rectangle does not start at 0,0 (split screen?)";
    // Classify the inputs.
    for (int i = 0; i < 8 && !why; i++)
    {
        const D3D11_TEXTURE2D_DESC& d = io.desc[i];
        if (!io.res[i] || d.Width < w || d.Height < h || d.SampleDesc.Count != 1)
            continue;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd;
        io.srv[i]->GetDesc(&sd);
        if (io.depth < 0 && d.Format == DXGI_FORMAT_R32G8X24_TYPELESS)
            io.depth = i;
        else if (io.vel < 0 && sd.Format == DXGI_FORMAT_R16G16B16A16_UNORM)
            io.vel = i;
        else if (io.color < 0 && IsColorFmt(sd.Format) && io.res[i] != io.out[0])
            io.color = i; // the lowest such slot: scene colour comes before history in UE4's TAA
    }
    // The output: RT0 / UAV0, size from the viewport (pixel) or the texture (compute).
    if (!why)
    {
        const D3D11_TEXTURE2D_DESC& d = io.outDesc[0];
        ow = cs ? d.Width : (uint32_t)io.vp.Width;
        oh = cs ? d.Height : (uint32_t)io.vp.Height;
        if (io.depth < 0 || io.vel < 0 || io.color < 0 || !io.out[0])
            why = "TAA inputs/outputs not bound as expected";
        else if (!IsColorFmt(d.Format) || d.MipLevels != 1 || d.ArraySize != 1 || d.SampleDesc.Count != 1 ||
                 (!cs && (io.vp.TopLeftX != 0 || io.vp.TopLeftY != 0)))
            why = "unexpected TAA output format";
        else if (ow < w || oh < h || d.Width < ow || d.Height < oh)
            why = "TAA output smaller than its input";
        else if (io.out[1] && !(io.outDesc[1].Format == d.Format && io.outDesc[1].Width >= ow && io.outDesc[1].Height >= oh))
            why = "second TAA output not understood";
        // A candidate counts as TAA only when it upsamples (motion blur and others never do).
        else if (!known && !s->accepted && ow <= w && oh <= h)
            why = "not TAA";
    }
    if (s->described < (known ? 1 : 2))
    {
        s->described++;
        Describe(s, io, vr, why ? why : "TAA");
    }
    if (!known && !s->accepted)
    {
        if (why)
        {
            io.Release();
            c1->Release();
            return false; // not TAA: silent
        }
        s->accepted = true;
        Log("TAA variant %016llx (%s) accepted: %ux%u -> %ux%u", (unsigned long long)s->hash, cs ? "compute" : "pixel", w,
            h, ow, oh);
    }
    g_frame++;
    g_nTaaFrames++;
    NoteAdapter(c);
    if (InterlockedExchange(&g_wantRecreate, 0))
        for (auto& v : g_dv)
            ReleaseView(v);
    if (!why && NowSec() - g_resChangedAt < kResSettleSec)
        why = "waiting for the game to finish a resolution change";
    if (!why && !InitNgx(c))
        why = "NGX/DLSS not available (see log)";
    ID3DDeviceContextState* gameState = nullptr;
    DlssView* v = nullptr;
    bool ok = false;
    float jxPx = 0, jyPx = 0;
    ID3D11Resource* rDepth = io.depth >= 0 ? io.res[io.depth] : nullptr;
    ID3D11Resource* rColor = io.color >= 0 ? io.res[io.color] : nullptr;
    ID3D11Resource* rVel = io.vel >= 0 ? io.res[io.vel] : nullptr;
    if (!why)
    {
        c1->SwapDeviceContextState(g_modState, &gameState);
        v = GetView(c, w, h, ow, oh, TypedFmt(io.outDesc[0].Format));
        if (!v)
            why = "DLSS feature creation failed";
    }
    if (!why && rDepth != g_depthRes)
    {
        SafeRelease(g_depthSrv);
        SafeRelease(g_depthRes);
        ID3D11Device* dev = nullptr;
        c->GetDevice(&dev);
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        if (SUCCEEDED(dev->CreateShaderResourceView(rDepth, &sd, &g_depthSrv)))
            g_depthRes = rDepth, g_depthRes->AddRef();
        dev->Release();
        if (!g_depthSrv)
            why = "depth view creation failed";
    }
    if (!why)
    {
        // 1) depth + full motion vectors (render size)
        float pk[8] = {(float)w, (float)h, 1.0f / w, 1.0f / h, g_cfg.mvScaleX * w, g_cfg.mvScaleY * h,
                       g_cfg.weaponDepth, g_cfg.mvClamp};
        SetCB(c, g_prepCB, pk);
        ID3D11Buffer* cbs[2] = {g_prepCB, io.cb[cbView]};
        UINT firsts[2] = {0, io.cbFirst[cbView]}, nums[2] = {16, io.cbNum[cbView] ? io.cbNum[cbView] : 256};
        c1->CSSetConstantBuffers1(0, 2, cbs, firsts, nums);
        ID3D11ShaderResourceView* in[2] = {g_depthSrv, io.srv[io.vel]};
        ID3D11UnorderedAccessView* uo[2] = {v->depthUav, v->mvUav};
        Crumb(c, kCrPrep);
        c->CSSetShader(g_csPrep, nullptr, 0);
        c->CSSetShaderResources(0, 2, in);
        c->CSSetUnorderedAccessViews(0, 2, uo, nullptr);
        c->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
        ID3D11ShaderResourceView* ns[2] = {};
        ID3D11UnorderedAccessView* nu[2] = {};
        c->CSSetShaderResources(0, 2, ns);
        c->CSSetUnorderedAccessViews(0, 2, nu, nullptr);

        // 2) DLSS (render size -> output size)
        if (InterlockedExchange(&g_wantReset, 0))
            v->reset = true;
        jxPx = g_cfg.jitterScaleX * vr->jx * (float)w * 0.5f;
        jyPx = g_cfg.jitterScaleY * vr->jy * (float)h * 0.5f;
        NVSDK_NGX_D3D11_DLSS_Eval_Params ep = {};
        ep.Feature.pInColor = rColor;
        ep.Feature.pInOutput = v->out;
        ep.pInDepth = v->depth;
        ep.pInMotionVectors = v->mv;
        ep.InJitterOffsetX = jxPx;
        ep.InJitterOffsetY = jyPx;
        ep.InRenderSubrectDimensions = {w, h};
        ep.InReset = v->reset ? 1 : 0;
        ep.InMVScaleX = 1.0f; // MVs are already in render pixels
        ep.InMVScaleY = 1.0f;
        Crumb(c, kCrEval);
        NVSDK_NGX_Result r = NGX_D3D11_EVALUATE_DLSS_EXT(c, v->handle, g_ngxParams, &ep);
        Crumb(c, kCrEvalDone);
        if (NVSDK_NGX_SUCCEED(r))
        {
            // 3) alpha mask like the game's TAA, then into the game's TAA output(s)
            float fk[8] = {(float)ow, (float)oh, (float)w / ow, (float)h / oh, 0, 0, 0, 0};
            SetCB(c, g_finishCB, fk);
            c->CSSetConstantBuffers(0, 1, &g_finishCB);
            ID3D11ShaderResourceView* fin[2] = {v->outSrv, io.srv[io.vel]};
            c->CSSetShader(g_csFinish, nullptr, 0);
            c->CSSetShaderResources(0, 2, fin);
            c->CSSetUnorderedAccessViews(0, 1, &v->finUav, nullptr);
            c->Dispatch((ow + 7) / 8, (oh + 7) / 8, 1);
            c->CSSetShaderResources(0, 2, ns);
            c->CSSetUnorderedAccessViews(0, 1, nu, nullptr);
            c->CSSetShader(nullptr, nullptr, 0);
            D3D11_BOX box = {0, 0, 0, ow, oh, 1};
            for (auto* o : io.out)
                if (o)
                    c->CopySubresourceRegion(o, 0, 0, 0, 0, v->fin, 0, &box);
            Crumb(c, kCrFinish);
            v->reset = false;
            g_evalFailures = 0;
            ok = true;
            g_nDlss++;
            g_lastFallback[0] = 0;
            g_dlssOut = io.out[0];
            g_inW = w, g_inH = h, g_outW = ow, g_outH = oh;
            static uint32_t lastW, lastOw;
            if (lastW != w || lastOw != ow)
                lastW = w, lastOw = ow,
                Log("DLSS frame %ux%u -> %ux%u (%s), jitter %.3f, %.3f px", w, h, ow, oh, ow > w ? "upscaling" : "DLAA",
                    jxPx, jyPx);
        }
        else
        {
            Log("DLSS evaluate failed %08X", (unsigned)r);
            if (++g_evalFailures >= 3)
            {
                Log("DLSS turned off after repeated failures");
                InterlockedExchange(&g_enabled, 0);
            }
            why = "DLSS evaluate failed";
        }
        ID3D11Buffer* nb[2] = {};
        c->CSSetConstantBuffers(0, 2, nb);
        c->CSSetShader(nullptr, nullptr, 0);
    }
    if (gameState)
    {
        c->ClearState(); // drop the mod state's references to game resources
        c1->SwapDeviceContextState(gameState, nullptr);
        gameState->Release();
    }
    if (ok && g_wantDiag > 0)
    {
        InterlockedDecrement(&g_wantDiag);
        DiagMotion(c, v->mv, rVel, jxPx, jyPx);
    }
    io.Release();
    c1->Release();
    if (!ok)
        Fallback(why);
    return ok;
}

// ================================================================== NVIDIA Reflex
// From the dlss-creator skill template (NFS Heat mod), engine-independent. In UE4 the game thread pumps
// window messages (PeekMessageW) and polls XInput once per frame; the render thread submits and presents.
static volatile float g_ftAvg, g_ftMax; // frame time (ms) over the last 0.5 s, for the menu
static volatile float g_latNow;         // Reflex input -> GPU done (ms), for the menu (0 = none)
static volatile LONG64 g_presents;      // Present calls seen by the Reflex hook

// One frame interval (s), from Present.
static void NoteFrameTime(double dt)
{
    static double sum, worst, start;
    static int n;
    if (dt <= 0 || dt > 0.25)
        return;
    sum += dt, n++, worst = std::max(worst, dt);
    double t = NowSec();
    if (t - start < 0.5)
        return;
    g_ftAvg = (float)(sum / n * 1000), g_ftMax = (float)(worst * 1000);
    sum = worst = 0, n = 0, start = t;
}

// Native-style Reflex: what a game with built-in Reflex does, done from outside.
//  - NvAPI_D3D_SetSleepMode turns low latency mode (and boost) on for the game's device.
//  - NvAPI_D3D_Sleep runs once per frame at the start of the game's simulation frame, before input is
//    read. The mod hooks the functions the game calls to read input or pump window messages
//    (PeekMessage, raw input, XInput, DirectInput), measures which of them starts each frame on the
//    game thread (one burst of calls per presented frame, on a thread that is not the render thread)
//    and marks the simulation start there. Reflex then sleeps either there (as a game with built-in
//    Reflex does) or right after Present on the render thread: with ReflexSleep=1 the mod measures
//    both in play (driver latency report, input to GPU done) and keeps the lower one. Until a frame
//    start qualifies it sleeps after Present.
//  - Latency markers: SIMULATION_START and INPUT_SAMPLE at that point; SIMULATION_END when the game
//    thread starts its next frame (it has handed the last one to the render thread) or when the render
//    thread starts on it, whichever is first; RENDERSUBMIT_START at the render thread's first D3D call
//    of the frame; RENDERSUBMIT_END and
//    PRESENT_START/END around Present. Present is hooked by an inline detour of dxgi.dll's code (not
//    the swap-chain vtable, which the Steam overlay also patches: two vtable hooks call each other).
// NVAPI is loaded at run time from the driver's nvapi64.dll; struct layouts and interface IDs are those
// of NVIDIA's public NVAPI SDK (nvapi.h / nvapi_interface.h).
namespace nv
{
struct SleepModeParams // NV_SET_SLEEP_MODE_PARAMS_V1
{
    uint32_t version;
    uint8_t lowLatencyMode, lowLatencyBoost;
    uint32_t minimumIntervalUs;
    uint8_t useMarkersToOptimize, useMinQueueTime;
    uint8_t rsvd[30];
};
struct SleepStatusParams // NV_GET_SLEEP_STATUS_PARAMS_V1
{
    uint32_t version;
    uint8_t lowLatencyMode, fsVrr, cplVsyncOn;
    uint32_t sleepIntervalUs;
    uint8_t useGameSleep, fullscreenIFlip, fgMultiplier, dfgControl;
    uint32_t dfgFrameTimeTargetUs;
    uint8_t rsvd[114];
};
enum { SIMULATION_START, SIMULATION_END, RENDERSUBMIT_START, RENDERSUBMIT_END, PRESENT_START, PRESENT_END,
       INPUT_SAMPLE };
struct MarkerParams // NV_LATENCY_MARKER_PARAMS_V1
{
    uint32_t version;
    uint64_t frameID;
    int markerType;
    uint64_t rsvd0;
    uint8_t rsvd[56];
};
struct LatencyResult // NV_LATENCY_RESULT_PARAMS_V1
{
    uint32_t version;
    struct FrameReport
    {
        uint64_t frameID, inputSampleTime, simStartTime, simEndTime, renderSubmitStartTime, renderSubmitEndTime,
            presentStartTime, presentEndTime, driverStartTime, driverEndTime, osRenderQueueStartTime,
            osRenderQueueEndTime, gpuRenderStartTime, gpuRenderEndTime;
        uint32_t gpuActiveRenderTimeUs, gpuFrameTimeUs;
        uint64_t cameraConstructedTime;
        uint32_t crossAdapterCopyTimeUs, aiFrameTimeUs;
        uint8_t rsvd[104];
    } frameReport[64];
    uint8_t rsvd[32];
};
template <class T> static uint32_t Ver(uint32_t v) { return (uint32_t)sizeof(T) | (v << 16); } // MAKE_NVAPI_VERSION
typedef void*(__cdecl* PFN_QueryInterface)(uint32_t id);
typedef int(__cdecl* PFN_Initialize)();
typedef int(__cdecl* PFN_SetSleepMode)(IUnknown*, SleepModeParams*);
typedef int(__cdecl* PFN_GetSleepStatus)(IUnknown*, SleepStatusParams*);
typedef int(__cdecl* PFN_Sleep)(IUnknown*);
typedef int(__cdecl* PFN_SetLatencyMarker)(IUnknown*, MarkerParams*);
typedef int(__cdecl* PFN_GetLatency)(IUnknown*, LatencyResult*);
static PFN_SetSleepMode SetSleepMode;
static PFN_GetSleepStatus GetSleepStatus;
static PFN_Sleep Sleep;
static PFN_SetLatencyMarker SetLatencyMarker;
static PFN_GetLatency GetLatency;
} // namespace nv

static INIT_ONCE g_nvapiOnce = INIT_ONCE_STATIC_INIT;
static bool g_nvapiOk;
static ID3D11Device* volatile g_reflexDev; // the game's device (AddRef'd), set once from the render thread
static int g_reflexApplied = -1;           // mode last applied (-1 = none yet)
static volatile LONG g_reflexActive;       // driver reports low latency mode on

static BOOL CALLBACK InitNvapiOnce(PINIT_ONCE, PVOID, PVOID*)
{
    HMODULE m = LoadLibraryW(L"nvapi64.dll");
    auto qi = m ? (nv::PFN_QueryInterface)GetProcAddress(m, "nvapi_QueryInterface") : nullptr;
    auto init = qi ? (nv::PFN_Initialize)qi(0x0150e828) : nullptr;
    int st = init ? init() : -1;
    if (st == 0)
    {
        nv::SetSleepMode = (nv::PFN_SetSleepMode)qi(0xac1ca9e0);
        nv::GetSleepStatus = (nv::PFN_GetSleepStatus)qi(0xaef96ca1);
        nv::Sleep = (nv::PFN_Sleep)qi(0x852cd1d2);
        nv::SetLatencyMarker = (nv::PFN_SetLatencyMarker)qi(0xd9984c05);
        nv::GetLatency = (nv::PFN_GetLatency)qi(0x1a587f9c);
    }
    g_nvapiOk = nv::SetSleepMode && nv::GetSleepStatus && nv::Sleep && nv::SetLatencyMarker && nv::GetLatency;
    Log("Reflex: NVAPI %s (nvapi64.dll %s, init %d)", g_nvapiOk ? "ready" : "not available", m ? "found" : "missing", st);
    return TRUE;
}

static bool InitNvapi()
{
    InitOnceExecuteOnce(&g_nvapiOnce, InitNvapiOnce, nullptr, nullptr);
    return g_nvapiOk;
}

// The device Reflex talks to: the one whose immediate context runs the game's frame.
static void ReflexSetDevice(ID3D11Device* d)
{
    if (g_reflexDev || !d || !InitNvapi())
        return;
    d->AddRef();
    if (InterlockedCompareExchangePointer((void* volatile*)&g_reflexDev, d, nullptr) != nullptr)
        d->Release();
    else
        Log("Reflex: game device %p", d);
}

// Reflex code runs (markers, latency report) when Reflex is on, or off with ReflexMeasureWhenOff=1 (then
// without low latency mode and without sleeping: the baseline for an off / on comparison).
static volatile bool g_reflexHold; // set by StagedApply around a render-target switch: Reflex fully off
static bool ReflexActive() { return !g_reflexHold && (g_cfg.reflex != 0 || g_cfg.reflexMeasureOff != 0); }

// Marker guard: per marker type, frame ids only go up. A repeated or older id is dropped and counted;
// the watchdog in ReflexPoll falls back to basic Reflex when that happens often. Borderlands 3 hung the
// GPU after the render thread sent RENDERSUBMIT_END / PRESENT_* for the same old id every frame.
static uint64_t g_mkLast[7];
static volatile LONG g_mkBad;
static volatile bool g_wantBasic;   // watchdog -> render thread: switch to basic Reflex
static const char* g_wantBasicWhy;
static volatile double g_reflexOnAt; // when low latency mode was last switched on

static void Marker(int type, uint64_t frame)
{
    if (!g_cfg.reflexMarkers || g_reflexHold || g_cfg.reflexBasic)
        return;
    if (type >= 0 && type < 7)
    {
        if (frame <= g_mkLast[type])
        {
            InterlockedIncrement(&g_mkBad);
            return;
        }
        g_mkLast[type] = frame;
    }
    nv::MarkerParams p = {};
    p.version = nv::Ver<nv::MarkerParams>(1);
    p.frameID = frame;
    p.markerType = type;
    nv::SetLatencyMarker(g_reflexDev, &p);
}

static bool ReflexStatus(nv::SleepStatusParams& s) // render thread only
{
    memset(&s, 0, sizeof(s));
    s.version = nv::Ver<nv::SleepStatusParams>(1);
    return g_reflexDev && g_nvapiOk && nv::GetSleepStatus(g_reflexDev, &s) == 0;
}

// NVAPI calls on the game's device come only from the render thread (SetSleepMode, GetSleepStatus and
// GetLatency, right after Present) and the game thread (Sleep and markers, as built-in Reflex does).
// Other threads (status log, menu, sleep-site tuning) read the copies made here.
static SRWLOCK g_nvSnapLock = SRWLOCK_INIT;
static nv::LatencyResult g_lrPoll, g_lrSnap;
static nv::SleepStatusParams g_ssSnap;
static bool g_ssSnapOk, g_lrSnapOk;

static void ReflexPoll() // render thread, after Present
{
    static double last;
    double t = NowSec();
    if (t - last < 0.5)
        return;
    last = t;
    nv::SleepStatusParams s;
    bool sok = ReflexStatus(s);
    memset(&g_lrPoll, 0, sizeof(g_lrPoll));
    g_lrPoll.version = nv::Ver<nv::LatencyResult>(1);
    bool lok = g_cfg.reflexMarkers && nv::GetLatency(g_reflexDev, &g_lrPoll) == 0;
    AcquireSRWLockExclusive(&g_nvSnapLock);
    g_ssSnap = s, g_ssSnapOk = sok;
    if (lok)
        memcpy(&g_lrSnap, &g_lrPoll, sizeof(g_lrSnap));
    g_lrSnapOk = lok;
    ReleaseSRWLockExclusive(&g_nvSnapLock);
    // Watchdog (full integration only): the driver's report must fill with complete frames and the
    // marker guard must stay quiet; otherwise basic Reflex for the rest of the session.
    static int empty;
    LONG bad = InterlockedExchange(&g_mkBad, 0);
    if (g_cfg.reflexBasic || !g_cfg.reflex || g_reflexHold || t - g_reflexOnAt < 10.0)
        empty = 0;
    else if (lok)
    {
        int full = 0;
        for (auto& f : g_lrPoll.frameReport)
            full += f.simStartTime && f.renderSubmitStartTime && f.presentEndTime && f.gpuRenderEndTime;
        empty = full ? 0 : empty + 1;
        if (empty >= 6)
            g_wantBasicWhy = "no complete frame in the driver's report for 3 s", g_wantBasic = true;
        else if (bad >= 10)
            g_wantBasicWhy = "frame ids repeated or out of order", g_wantBasic = true;
    }
    if (sok)
        InterlockedExchange(&g_reflexActive, s.lowLatencyMode); // the driver takes a moment to report it
}

static bool ReflexStatusSnap(nv::SleepStatusParams& s) // any thread
{
    AcquireSRWLockShared(&g_nvSnapLock);
    s = g_ssSnap;
    bool ok = g_ssSnapOk;
    ReleaseSRWLockShared(&g_nvSnapLock);
    return ok;
}

// Render thread, once per frame (cheap when nothing changed).
static void ApplyReflex()
{
    int want = g_reflexHold ? 0 : g_cfg.reflex;
    want |= (g_cfg.reflexMarkerOpt && g_cfg.reflexMarkers) << 4; // re-apply when either changes
    if (want == g_reflexApplied || !g_reflexDev)
        return;
    if ((want & 15) && !(g_reflexApplied & 15))
        g_reflexOnAt = NowSec();
    g_reflexApplied = want;
    want &= 15;
    nv::SleepModeParams p = {};
    p.version = nv::Ver<nv::SleepModeParams>(1);
    p.lowLatencyMode = want >= 1;
    p.lowLatencyBoost = want == 2;
    p.useMarkersToOptimize = g_cfg.reflexMarkerOpt != 0 && g_cfg.reflexMarkers != 0;
    int st = nv::SetSleepMode(g_reflexDev, &p);

    nv::SleepStatusParams s;
    bool got = ReflexStatus(s);
    InterlockedExchange(&g_reflexActive, got && s.lowLatencyMode);
    Log("Reflex: %s requested (markers %s, sleep site %d) -> SetSleepMode %d; driver low latency %s%s",
        want == 2 ? "on + boost" : want ? "on" : "off", g_cfg.reflexMarkers ? "on" : "off", g_cfg.reflexSleep, st, !got ? "unknown" : s.lowLatencyMode ? "on" : "off", got && s.cplVsyncOn ? " (control panel forces VSync on)" : "");
}

// ---- frame ids and sleep sites
// One id per simulation frame, handed out where the frame starts. The render thread adopts the newest
// ended one when it starts submitting (or the running one, if the game thread has not started the next
// frame yet); a render frame that finds no new simulation frame gets no markers.
static volatile LONG64 g_simId;    // newest simulation frame started
static volatile LONG64 g_simEnded; // newest simulation frame with SIMULATION_END sent
static uint64_t g_renderId;        // render thread: frame being submitted
static bool g_renderValid;         // render thread: markers are being sent for g_renderId
static volatile DWORD g_ctxTid;    // thread that drives the immediate context
static volatile DWORD g_presentTid;
static double g_lastPresentAt;
static volatile double g_presentDt = 1.0 / 60; // smoothed present interval
static volatile double g_burstGap = 0.004;      // a call after this much quiet starts a new burst

enum { kSrcPeekW, kSrcPeekA, kSrcRawData, kSrcRawBuffer, kSrcXInput, kSrcDiState, kSrcDiData, kSrcCount };
static const char* const kSrcNames[] = {"PeekMessageW", "PeekMessageA", "GetRawInputData", "GetRawInputBuffer",
                                        "XInputGetState", "DirectInput GetDeviceState",
                                        "DirectInput GetDeviceData"};
struct SrcStat
{
    volatile DWORD tid;
    double last;
    volatile LONG64 calls, bursts;
    LONG64 seenBursts; // evaluator snapshot
    int goodWindows;   // consecutive windows with one burst per present
};
static const int kSrcThreads = 16;
static SrcStat g_src[kSrcCount][kSrcThreads];
static volatile LONG g_simSrc = -1, g_simSlot = -1; // chosen frame start (-1 = none: the render thread's)
static volatile LONG g_sleepGame; // 1: Reflex sleeps at the game thread's frame start, 0: after Present

static double g_sleepMs; // time spent in NvAPI_D3D_Sleep since the last status (one thread at a time)
static int g_sleepN;
static void SimEnd(uint64_t id) // SIMULATION_END once per frame, from whichever thread gets there first
{
    for (LONG64 cur = g_simEnded; (uint64_t)cur < id; cur = g_simEnded)
        if (InterlockedCompareExchange64(&g_simEnded, (LONG64)id, cur) == cur)
        {
            Marker(nv::SIMULATION_END, id);
            return;
        }
}

static volatile double g_lastSleepAt, g_lastSleepMs, g_maxSleepMs; // for the lost-device report
static void ReflexSleep()
{
    if (!g_cfg.reflex || g_reflexHold)
        return; // measuring only, or held off around a switch
    double t0 = NowSec();
    nv::Sleep(g_reflexDev);
    double ms = (NowSec() - t0) * 1000;
    g_sleepMs += ms, g_sleepN++;
    g_lastSleepAt = t0, g_lastSleepMs = ms, g_maxSleepMs = std::max((double)g_maxSleepMs, ms);
}

// A simulation frame starts: on the game thread once it is known (where the game reads input), else on
// the render thread after Present. `sleep`: Reflex sleeps here first.
static void SimFrameStart(bool gameThread, bool sleep)
{
    if (gameThread && g_simId)
        SimEnd((uint64_t)g_simId); // the previous frame went to the render thread
    if (sleep)
        ReflexSleep();
    uint64_t id = (uint64_t)InterlockedIncrement64(&g_simId);
    Marker(nv::SIMULATION_START, id);
    Marker(nv::INPUT_SAMPLE, id);
}

// Called first thing in every hooked input / message function.
static void FrameSource(int src)
{
    if (!g_reflexDev || t_inMod || !ReflexActive() || g_cfg.reflexBasic)
        return;
    DWORD tid = GetCurrentThreadId();
    SrcStat* row = g_src[src];
    int k = 0;
    for (; k < kSrcThreads; k++)
        if (row[k].tid == tid || (!row[k].tid && InterlockedCompareExchange(&row[k].tid, tid, 0) == 0))
            break;
    if (k == kSrcThreads)
        return;
    SrcStat& s = row[k];
    double t = NowSec();
    bool burst = t - s.last > g_burstGap;
    s.last = t;
    s.calls++;
    if (!burst)
        return;
    s.bursts++;
    if (g_simSrc == src && g_simSlot == k)
    {
        SimFrameStart(true, g_sleepGame != 0);
        s.last = NowSec(); // the sleep itself is not quiet time of the game
    }
}

// Driver latency report: average input (simulation start) -> GPU done over the newest 64 frames
// (only frames from minId on).
static nv::LatencyResult g_lr; // boot thread only: copy of the render thread's newest report
static int LatencyReport(double* sim, double* render, double* gpu, double* total, uint64_t minId = 0)
{
    memset(&g_lr, 0, sizeof(g_lr));
    g_lr.version = nv::Ver<nv::LatencyResult>(1);
    double s = 0, r = 0, g = 0, a = 0;
    int n = 0;
    AcquireSRWLockShared(&g_nvSnapLock);
    bool ok = g_lrSnapOk;
    if (ok)
        memcpy(&g_lr, &g_lrSnap, sizeof(g_lr));
    ReleaseSRWLockShared(&g_nvSnapLock);
    if (ok)
        for (auto& f : g_lr.frameReport)
            if (f.frameID >= minId && f.simStartTime && f.gpuRenderEndTime > f.simStartTime &&
                f.presentEndTime >= f.simStartTime)
            {
                s += (double)(f.simEndTime - f.simStartTime), r += (double)(f.presentStartTime - f.renderSubmitStartTime);
                a += (double)(f.gpuRenderEndTime - f.simStartTime), g += f.gpuActiveRenderTimeUs, n++;
            }
    double k = n ? 1.0 / n / 1000 : 0; // us -> ms
    if (sim)
        *sim = s * k, *render = r * k, *gpu = g * k;
    *total = a * k;
    return n;
}

// Where Reflex sleeps. ReflexSleep=1 (auto) compares both sites in play: 4 rounds of 4 s alternating
// game thread / after Present (2 s to settle, 2 s measured), then keeps the one with lower latency
// unless it costs frame rate. Runs again when the frame start changes, or on command "reflextune".
static int g_tuneStep = -1;
static bool g_tuned, g_tunedGame;
static double g_tuneLat[2], g_tuneFps[2];
static uint64_t g_tuneFrom; // first frame id of the window being measured
static int g_tuneN[2];

static void SetSleepSite()
{
    int m = g_cfg.reflexSleep;
    bool game = g_simSrc >= 0 && (m == 3 || (m == 1 && (g_tuneStep >= 0 ? (g_tuneStep / 2) % 2 == 0 : g_tunedGame)));
    InterlockedExchange(&g_sleepGame, game);
}

static void ReflexTuneTick(bool valid, double fps) // every 2 s
{
    if (g_cfg.reflexSleep != 1 || g_simSrc < 0 || !g_cfg.reflex || g_reflexHold)
        g_tuneStep = -1;
    else if (!valid)
    {
        if (g_tuneStep > 0)
            g_tuneStep = 0, memset(g_tuneN, 0, sizeof(g_tuneN)), memset(g_tuneLat, 0, sizeof(g_tuneLat)),
            memset(g_tuneFps, 0, sizeof(g_tuneFps)); // loading or paused: start over
    }
    else if (g_tuneStep < 0 && !g_tuned)
    {
        g_tuneStep = 0;
        memset(g_tuneN, 0, sizeof(g_tuneN)), memset(g_tuneLat, 0, sizeof(g_tuneLat)), memset(g_tuneFps, 0, sizeof(g_tuneFps));
        Log("Reflex: comparing sleep on the game thread and after Present (16 s)");
    }
    else if (g_tuneStep >= 0)
    {
        int site = (g_tuneStep / 2) % 2; // 0 game thread, 1 after Present
        double lat = 0;
        if (g_tuneStep % 2 == 1 && LatencyReport(nullptr, nullptr, nullptr, &lat, g_tuneFrom) >= 16)
            g_tuneLat[site] += lat, g_tuneFps[site] += fps, g_tuneN[site]++;
        g_tuneFrom = (uint64_t)g_simId + 1; // the next window counts only frames from here
        if (++g_tuneStep == 8)
        {
            g_tuneStep = -1;
            g_tuned = true;
            for (int i = 0; i < 2; i++)
                if (g_tuneN[i])
                    g_tuneLat[i] /= g_tuneN[i], g_tuneFps[i] /= g_tuneN[i];
            g_tunedGame = g_tuneN[0] && (!g_tuneN[1] || (g_tuneLat[0] <= g_tuneLat[1] * 1.03 &&
                                                       g_tuneFps[0] >= g_tuneFps[1] * 0.95));
            Log("Reflex: game thread %.1f ms at %.0f FPS, after Present %.1f ms at %.0f FPS -> sleep %s",
                g_tuneLat[0], g_tuneFps[0], g_tuneLat[1], g_tuneFps[1], g_tunedGame ? "on the game thread" : "after Present");
        }
    }
    SetSleepSite();
}

// Every 2 s (boot thread): pick the source that starts each simulation frame.
static void EvaluateFrameSources()
{
    static LONG64 lastPresents;
    static double lastT;
    double t = NowSec();
    LONG64 p = g_presents, dp = p - lastPresents;
    double dt = t - lastT;
    lastPresents = p, lastT = t;
    if (dt <= 0 || dp < 40 || dp / dt < 20)
    {
        ReflexTuneTick(false, 0);
        return; // loading, paused or too slow to tell
    }
    struct TuneAfter
    {
        double fps;
        ~TuneAfter() { ReflexTuneTick(true, fps); }
    } tuneAfter{dp / dt};
    int best = -1, bestSlot = -1;
    char line[512];
    int n = 0;
    for (int s = 0; s < kSrcCount; s++)
        for (int k = 0; k < kSrcThreads; k++)
        {
            SrcStat& st = g_src[s][k];
            if (!st.tid)
                continue;
            LONG64 b = st.bursts, db = b - st.seenBursts;
            st.seenBursts = b;
            double ratio = (double)db / dp;
            bool render = st.tid == g_presentTid || st.tid == g_ctxTid;
            st.goodWindows = !render && ratio > 0.9 && ratio < 1.1 ? st.goodWindows + 1 : 0;
            if (st.goodWindows >= 2 && best < 0)
                best = s, bestSlot = k; // sources are in order of preference
            if (n < (int)sizeof(line) - 80)
                n += sprintf_s(line + n, sizeof(line) - n, " %s/t%lu %.2f%s", kSrcNames[s], st.tid, ratio,
                               render ? "(render)" : "");
        }
    if (best == g_simSrc && bestSlot == g_simSlot)
        return;
    // Keep a working source through short dips (menus); give it up after 3 bad windows in a row.
    if (best < 0 && g_simSrc >= 0 && g_src[g_simSrc][g_simSlot].goodWindows == 0)
    {
        static int bad;
        if (++bad < 3)
            return;
        bad = 0;
    }
    else if (best < 0)
        return;
    InterlockedExchange(&g_simSlot, bestSlot);
    InterlockedExchange(&g_simSrc, best);
    g_tuned = false, g_tuneStep = -1; // compare the sleep sites again for the new frame start
    Log("Reflex: frame start %s (bursts per present:%s)",
        best >= 0 ? kSrcNames[best] : "after Present (render thread)", n ? line : " none");
}

// Render thread: first D3D call of a frame (from the context hooks) or Present, whichever comes first.
static volatile bool g_reflexTestStuck; // command "reflexteststuck": no RENDERSUBMIT_START (watchdog test)
static void ReflexRenderStart()
{
    if (GetCurrentThreadId() != g_ctxTid || g_reflexTestStuck)
        return;
    g_rsPending = false;
    uint64_t e = (uint64_t)g_simEnded, s = (uint64_t)g_simId;
    uint64_t id = e > g_renderId ? e : s;
    g_renderValid = id > g_renderId;
    if (!g_renderValid)
        return;
    g_renderId = id;
    SimEnd(id);
    Marker(nv::RENDERSUBMIT_START, id);
}

static thread_local int t_inPresent;

static void ReflexPresent(IDXGISwapChain* sc, bool before)
{
    if (!before)
    {
        double t = NowSec(); // frame time for the menu, with or without Reflex
        if (g_lastPresentAt > 0)
        {
            NoteFrameTime(t - g_lastPresentAt);
            double dt = std::min(t - g_lastPresentAt, 0.25);
            g_presentDt = g_presentDt * 0.95 + dt * 0.05;
            g_burstGap = std::min(std::max(g_presentDt * 0.3, 0.0003), 0.0015); // a pump loop is far tighter
        }
        g_lastPresentAt = t;
        g_presentTid = GetCurrentThreadId();
        InterlockedIncrement64(&g_presents);
    }
    // Reflex off: no NVAPI call at all (only once more, to switch the driver's low latency mode off
    // after it was on).
    bool wasOn = g_reflexApplied > 0 && (g_reflexApplied & 15) != 0;
    if (!ReflexActive() && !(before && wasOn))
    {
        g_renderValid = false, g_rsPending = false;
        return;
    }
    if (!g_reflexDev)
    {
        ID3D11Device* d = nullptr;
        if (sc && SUCCEEDED(sc->GetDevice(__uuidof(ID3D11Device), (void**)&d)))
            ReflexSetDevice(d), d->Release();
        if (!g_reflexDev)
            return;
    }
    if (before)
    {
        ApplyReflex();
        if (g_cfg.reflexBasic)
            return;
        DWORD me = GetCurrentThreadId(); // UE4 can present from another thread after loading
        if (g_ctxTid != me)
        {
            static int logged;
            if (g_ctxTid && logged++ < 8)
                Log("Reflex: frames now presented from thread %lu (was %lu)", me, (unsigned long)g_ctxTid);
            g_ctxTid = me, g_renderValid = false;
        }
        if (g_rsPending)
            ReflexRenderStart();
        if (g_renderValid)
            Marker(nv::RENDERSUBMIT_END, g_renderId), Marker(nv::PRESENT_START, g_renderId);
        return;
    }
    if (g_cfg.reflexBasic)
    {
        // Basic Reflex: the driver's low latency mode plus one Sleep per frame, right after Present on the
        // render thread. Nothing else: no frame ids, no markers, no input hooks. Borderlands 3 with the
        // full integration hung the GPU (DEVICE_HUNG) with render frame ids stuck (every frame marked with
        // the same old id, no RENDERSUBMIT_START reaching the driver).
        ReflexPoll();
        ReflexSleep();
        return;
    }
    if (g_renderValid)
        Marker(nv::PRESENT_END, g_renderId);
    g_renderValid = false; // the next frame needs its own RENDERSUBMIT_START
    ReflexPoll();
    if (g_wantBasic && !g_cfg.reflexBasic)
    {
        g_cfg.reflexBasic = 1, g_cfg.reflexMarkers = 0, g_cfg.reflexSleep = 2, g_ui.reflexSleep = 2;
        g_rsPending = false;
        SetSleepSite();
        Log("Reflex: %s: switched to basic Reflex (sleep after Present, no markers) for this session",
            g_wantBasicWhy);
        return;
    }
    bool sleepHere = g_cfg.reflexSleep != 0 && !g_sleepGame;
    if (g_simSrc < 0)
        SimFrameStart(false, sleepHere); // the render thread's next frame starts here
    else if (sleepHere)
        ReflexSleep();
    g_rsPending = true;
}

typedef HRESULT(STDMETHODCALLTYPE* PFN_Present)(IDXGISwapChain*, UINT, UINT);
typedef HRESULT(STDMETHODCALLTYPE* PFN_Present1)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
static PFN_Present g_origPresent;
static PFN_Present1 g_origPresent1;

static volatile HRESULT g_lastPresentHr;
static void PresentDone(HRESULT hr) // render thread, right after the real Present
{
    g_lastPresentHr = hr;
    if (hr == DXGI_ERROR_DEVICE_HUNG || hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
        hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR)
        CrumbDump("Present", hr);
    else
        Crumb(g_crCtx, kCrFrame); // the next frame starts here
}

static HRESULT STDMETHODCALLTYPE Hk_Present(IDXGISwapChain* sc, UINT sync, UINT flags)
{
    bool mark = !t_inPresent++ && !(flags & DXGI_PRESENT_TEST);
    if (mark)
        ReflexPresent(sc, true), Crumb(g_crCtx, kCrPresent);
    HRESULT hr = g_origPresent(sc, sync, flags);
    if (mark)
        PresentDone(hr), ReflexPresent(sc, false);
    t_inPresent--;
    return hr;
}

static HRESULT STDMETHODCALLTYPE Hk_Present1(IDXGISwapChain1* sc, UINT sync, UINT flags,
                                             const DXGI_PRESENT_PARAMETERS* pp)
{
    bool mark = !t_inPresent++ && !(flags & DXGI_PRESENT_TEST);
    if (mark)
        ReflexPresent(sc, true), Crumb(g_crCtx, kCrPresent);
    HRESULT hr = g_origPresent1(sc, sync, flags, pp);
    if (mark)
        PresentDone(hr), ReflexPresent(sc, false);
    t_inPresent--;
    return hr;
}

// ---- input / message hooks (frame start candidates)
typedef BOOL(WINAPI* PFN_PeekMessage)(LPMSG, HWND, UINT, UINT, UINT);
typedef UINT(WINAPI* PFN_GetRawInputData)(HRAWINPUT, UINT, LPVOID, PUINT, UINT);
typedef UINT(WINAPI* PFN_GetRawInputBuffer)(PRAWINPUT, PUINT, UINT);
typedef DWORD(WINAPI* PFN_XInputGetState)(DWORD, void*);
static PFN_PeekMessage g_origPeekW, g_origPeekA;
static PFN_GetRawInputData g_origRawData;
static PFN_GetRawInputBuffer g_origRawBuffer;

static BOOL WINAPI Hk_PeekMessageW(LPMSG m, HWND h, UINT a, UINT b, UINT r)
{
    FrameSource(kSrcPeekW);
    return g_origPeekW(m, h, a, b, r);
}
static BOOL WINAPI Hk_PeekMessageA(LPMSG m, HWND h, UINT a, UINT b, UINT r)
{
    FrameSource(kSrcPeekA);
    return g_origPeekA(m, h, a, b, r);
}
static UINT WINAPI Hk_GetRawInputData(HRAWINPUT ri, UINT cmd, LPVOID d, PUINT sz, UINT hs)
{
    FrameSource(kSrcRawData);
    return g_origRawData(ri, cmd, d, sz, hs);
}
static UINT WINAPI Hk_GetRawInputBuffer(PRAWINPUT d, PUINT sz, UINT hs)
{
    FrameSource(kSrcRawBuffer);
    return g_origRawBuffer(d, sz, hs);
}
// XInput can come from several DLLs, DirectInput devices from A and W interfaces: one detour per target.
template <int N> struct XInputHook
{
    static PFN_XInputGetState orig;
    static DWORD WINAPI Fn(DWORD i, void* s)
    {
        FrameSource(kSrcXInput);
        return orig(i, s);
    }
};
template <int N> PFN_XInputGetState XInputHook<N>::orig;

typedef HRESULT(STDMETHODCALLTYPE* PFN_DiState)(IUnknown*, DWORD, LPVOID);
typedef HRESULT(STDMETHODCALLTYPE* PFN_DiData)(IUnknown*, DWORD, void*, LPDWORD, DWORD);
typedef HRESULT(STDMETHODCALLTYPE* PFN_DiCreateDevice)(IUnknown*, REFGUID, IUnknown**, IUnknown*);
typedef HRESULT(WINAPI* PFN_DirectInput8Create)(HINSTANCE, DWORD, REFIID, LPVOID*, IUnknown*);
template <int N> struct DiHook
{
    static PFN_DiState origState;
    static PFN_DiData origData;
    static PFN_DiCreateDevice origCreate;
    static HRESULT STDMETHODCALLTYPE State(IUnknown* d, DWORD n, LPVOID p)
    {
        FrameSource(kSrcDiState);
        return origState(d, n, p);
    }
    static HRESULT STDMETHODCALLTYPE Data(IUnknown* d, DWORD cb, void* p, LPDWORD n, DWORD f)
    {
        FrameSource(kSrcDiData);
        return origData(d, cb, p, n, f);
    }
    static HRESULT STDMETHODCALLTYPE Create(IUnknown* di, REFGUID g, IUnknown** dev, IUnknown* o);
};
template <int N> PFN_DiState DiHook<N>::origState;
template <int N> PFN_DiData DiHook<N>::origData;
template <int N> PFN_DiCreateDevice DiHook<N>::origCreate;

static SRWLOCK g_hookLock = SRWLOCK_INIT;
static void* g_hooked[32];
static int g_hookedCount;

// Detours `target` once (MinHook). Later calls for the same target do nothing.
static bool Detour(void* target, void* hook, void** orig, const char* what)
{
    if (!target)
        return false;
    AcquireSRWLockExclusive(&g_hookLock);
    bool done = false;
    for (int i = 0; i < g_hookedCount; i++)
        done |= g_hooked[i] == target;
    MH_STATUS st = MH_OK;
    if (!done && g_hookedCount < 32)
    {
        st = MH_CreateHook(target, hook, orig);
        if (st == MH_OK)
            st = MH_EnableHook(target);
        if (st == MH_OK)
            g_hooked[g_hookedCount++] = target;
    }
    ReleaseSRWLockExclusive(&g_hookLock);
    if (!done)
    {
        HMODULE m = nullptr;
        wchar_t mod[MAX_PATH] = L"?";
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCWSTR)target, &m))
            GetModuleFileNameW(m, mod, MAX_PATH);
        const wchar_t* base = wcsrchr(mod, L'\\');
        Log("Hook %s at %p (%S): %s", what, target, base ? base + 1 : mod, st == MH_OK ? "ok" : MH_StatusToString(st));
    }
    return st == MH_OK;
}

static void HookDiDevice(IUnknown* dev);
template <int N>
HRESULT STDMETHODCALLTYPE DiHook<N>::Create(IUnknown* di, REFGUID g, IUnknown** dev, IUnknown* o)
{
    HRESULT hr = origCreate(di, g, dev, o);
    if (SUCCEEDED(hr) && dev && *dev)
        HookDiDevice(*dev);
    return hr;
}

// Each DiHook instance serves one target function: the A and W interfaces have their own tables.
static SRWLOCK g_diLock = SRWLOCK_INIT;
static void *g_diStateT[2], *g_diDataT[2], *g_diCreateT[2];
static int DiSlot(void* t, void** used) // instance for target t: 0 or 1, -1 = hooked already or none left
{
    AcquireSRWLockExclusive(&g_diLock);
    int r = -1;
    if (used[0] != t && used[1] != t)
        for (int i = 0; i < 2 && r < 0; i++)
            if (!used[i])
                used[i] = t, r = i;
    ReleaseSRWLockExclusive(&g_diLock);
    return r;
}

// IDirectInputDevice8: GetDeviceState = slot 9, GetDeviceData = slot 10.
static void HookDiDevice(IUnknown* dev)
{
    void** vt = *(void***)dev;
    int a = DiSlot(vt[9], g_diStateT), b = DiSlot(vt[10], g_diDataT);
    if (a == 0)
        Detour(vt[9], (void*)DiHook<0>::State, (void**)&DiHook<0>::origState, "DirectInput GetDeviceState");
    if (a == 1)
        Detour(vt[9], (void*)DiHook<1>::State, (void**)&DiHook<1>::origState, "DirectInput GetDeviceState (2)");
    if (b == 0)
        Detour(vt[10], (void*)DiHook<0>::Data, (void**)&DiHook<0>::origData, "DirectInput GetDeviceData");
    if (b == 1)
        Detour(vt[10], (void*)DiHook<1>::Data, (void**)&DiHook<1>::origData, "DirectInput GetDeviceData (2)");
}

static PFN_DirectInput8Create g_origDi8Create;
static HRESULT WINAPI Hk_DirectInput8Create(HINSTANCE h, DWORD v, REFIID iid, LPVOID* out, IUnknown* o)
{
    HRESULT hr = g_origDi8Create(h, v, iid, out, o);
    if (SUCCEEDED(hr) && out && *out)
    {
        void** vt = *(void***)*out; // IDirectInput8: CreateDevice = slot 3
        int a = DiSlot(vt[3], g_diCreateT);
        if (a == 0)
            Detour(vt[3], (void*)DiHook<0>::Create, (void**)&DiHook<0>::origCreate, "DirectInput CreateDevice");
        if (a == 1)
            Detour(vt[3], (void*)DiHook<1>::Create, (void**)&DiHook<1>::origCreate, "DirectInput CreateDevice (2)");
    }
    return hr;
}

// XInput DLLs may load late: called at start and again every few seconds. This mod is itself
// xinput1_3.dll: its export only jumps to the real system xinput1_3 (g_realDll), so that one is hooked.
static void HookXInput()
{
    static const wchar_t* const kDlls[] = {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll"};
    static bool tried[3];
    void* hooks[3] = {(void*)XInputHook<0>::Fn, (void*)XInputHook<1>::Fn, (void*)XInputHook<2>::Fn};
    void** origs[3] = {(void**)&XInputHook<0>::orig, (void**)&XInputHook<1>::orig, (void**)&XInputHook<2>::orig};
    for (int i = 0; i < 3; i++)
        if (!tried[i])
            if (HMODULE m = i == 1 && g_realDll ? g_realDll : GetModuleHandleW(kDlls[i]))
            {
                if (m == g_self)
                    continue; // loaded under another name: never detour the mod's own export
                tried[i] = true;
                Detour((void*)GetProcAddress(m, "XInputGetState"), hooks[i], origs[i], "XInputGetState");
            }
}

// Present / Present1 code inside dxgi.dll, read from a throwaway swap chain.
static void HookPresent(PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN createSc)
{
    HWND w = CreateWindowExW(0, L"STATIC", L"BL3DLSS", WS_POPUP, 0, 0, 64, 64, nullptr, nullptr, nullptr, nullptr);
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferDesc.Width = sd.BufferDesc.Height = 64;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 1;
    sd.OutputWindow = w;
    sd.Windowed = TRUE;
    IDXGISwapChain* sc = nullptr;
    ID3D11Device* dev = nullptr;
    HRESULT hr = E_FAIL;
    if (w && createSc)
    {
        InModScope g;
        hr = createSc(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &dev,
                      nullptr, nullptr);
    }
    if (SUCCEEDED(hr) && sc)
    {
        void** vt = *(void***)sc;
        Detour(vt[8], (void*)Hk_Present, (void**)&g_origPresent, "IDXGISwapChain::Present");
        IDXGISwapChain1* sc1 = nullptr;
        if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain1), (void**)&sc1)))
        {
            Detour((*(void***)sc1)[22], (void*)Hk_Present1, (void**)&g_origPresent1, "IDXGISwapChain1::Present1");
            sc1->Release();
        }
    }
    else
        Log("Reflex: no swap chain for the Present hook (%08lX): markers and sleep after Present are off", hr);
    SafeRelease(sc);
    SafeRelease(dev);
    if (w)
        DestroyWindow(w);
}

static void InstallReflexHooks(PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN createSc)
{
    if (!g_cfg.reflexSleep && !g_cfg.reflex)
        return;
    MH_STATUS st = MH_Initialize();
    if (st != MH_OK)
    {
        Log("Reflex: MinHook init failed (%s)", MH_StatusToString(st));
        return;
    }
    HookPresent(createSc);
    if (g_cfg.reflexBasic)
        return Log("Reflex: basic (one Sleep per frame after Present; no markers, no input hooks)");
    HMODULE u = GetModuleHandleW(L"user32.dll");
    Detour((void*)GetProcAddress(u, "PeekMessageW"), (void*)Hk_PeekMessageW, (void**)&g_origPeekW, "PeekMessageW");
    Detour((void*)GetProcAddress(u, "PeekMessageA"), (void*)Hk_PeekMessageA, (void**)&g_origPeekA, "PeekMessageA");
    Detour((void*)GetProcAddress(u, "GetRawInputData"), (void*)Hk_GetRawInputData, (void**)&g_origRawData,
           "GetRawInputData");
    Detour((void*)GetProcAddress(u, "GetRawInputBuffer"), (void*)Hk_GetRawInputBuffer, (void**)&g_origRawBuffer,
           "GetRawInputBuffer");
    // DirectInput8Create of the system dinput8.dll, if the game has loaded it (UE4 normally does not).
    HMODULE di = GetModuleHandleW(L"dinput8.dll");
    if (di && di != g_self)
        Detour((void*)GetProcAddress(di, "DirectInput8Create"), (void*)Hk_DirectInput8Create,
               (void**)&g_origDi8Create, "DirectInput8Create");
    HookXInput();
}

// Status line: Reflex state and the driver's latency report (averages over the last 64 frames).
static void LogReflex()
{
    nv::SleepStatusParams rs;
    if (!ReflexActive() || !ReflexStatusSnap(rs))
        return;
    double sim, render, gpu, total;
    int n = LatencyReport(&sim, &render, &gpu, &total);
    Log("Reflex: mode %d, frame start %s, sleep %s, driver low latency %s, game sleep %s, sleep interval %u us, "
        "fullscreen VRR %d, control panel VSync %d, Reflex sleep %.2f ms per frame; %d frames: sim %.2f ms, "
        "render submit %.2f ms, GPU %.2f ms, input -> GPU done %.2f ms",
        g_reflexApplied & 15, g_simSrc >= 0 ? kSrcNames[g_simSrc] : "render thread",
        g_cfg.reflexSleep == 0 ? "in the driver" : g_sleepGame ? "on the game thread" : "after Present",
        rs.lowLatencyMode ? "on" : "off", rs.useGameSleep ? "yes" : "no", rs.sleepIntervalUs, rs.fsVrr, rs.cplVsyncOn,
        g_sleepN ? g_sleepMs / g_sleepN : 0.0, n, sim, render, gpu, total);
    if (!n && g_cfg.reflexMarkers) // why no frame counted: which timestamps the driver left empty
    {
        int noSim = 0, noGpu = 0, noPresent = 0, noSubmit = 0;
        uint64_t newest = 0;
        for (auto& r : g_lr.frameReport)
            noSim += !r.simStartTime, noGpu += !r.gpuRenderEndTime, noPresent += !r.presentEndTime,
                noSubmit += !r.renderSubmitStartTime, newest = std::max(newest, r.frameID);
        Log("Reflex: no complete frame in the report (snapshot %s): of 64, no sim start %d, no submit %d, no present "
            "end %d, no GPU end %d; newest id %llu, sim id %lld, render id %llu %s",
            g_lrSnapOk ? "ok" : "missing", noSim, noSubmit, noPresent, noGpu, (unsigned long long)newest,
            (long long)g_simId, (unsigned long long)g_renderId, g_renderValid ? "(marked)" : "(not marked)");
    }
    const auto& f = g_lr.frameReport[63]; // newest frame, times relative to its simulation start (ms)
    if (n && f.simStartTime)
    {
        auto r = [&](uint64_t x) { return x ? ((double)x - (double)f.simStartTime) / 1000 : -1.0; };
        Log("Reflex: frame %llu: input %.2f, sim end %.2f, submit %.2f-%.2f, present %.2f-%.2f, driver %.2f-%.2f, "
            "OS queue %.2f-%.2f, GPU %.2f-%.2f ms", f.frameID, r(f.inputSampleTime), r(f.simEndTime),
            r(f.renderSubmitStartTime), r(f.renderSubmitEndTime), r(f.presentStartTime), r(f.presentEndTime),
            r(f.driverStartTime), r(f.driverEndTime), r(f.osRenderQueueStartTime), r(f.osRenderQueueEndTime),
            r(f.gpuRenderStartTime), r(f.gpuRenderEndTime));
    }
    g_sleepMs = 0, g_sleepN = 0;
}


// ================================================================== bootstrap
static bool InstallHooks()
{
    HMODULE d3d11 = LoadLibraryW(L"d3d11.dll");
    auto create = d3d11 ? (PFN_D3D11_CREATE_DEVICE)GetProcAddress(d3d11, "D3D11CreateDevice") : nullptr;
    if (!create)
    {
        Log("ERROR: d3d11.dll / D3D11CreateDevice not available");
        return false;
    }
    HookDeviceCreation(d3d11); // first, before the game can create its device; `create` stays the real one
    InstallReflexHooks(g_realCreateDeviceSc);
    D3D_FEATURE_LEVEL fls[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL got;
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    HRESULT hr = create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, fls, 2, D3D11_SDK_VERSION, &dev, &got, &ctx);
    if (FAILED(hr))
        hr = create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, fls + 1, 1, D3D11_SDK_VERSION, &dev, &got, &ctx);
    if (FAILED(hr) || !dev)
    {
        Log("ERROR: temporary D3D11 device creation failed %08lX", hr);
        return false;
    }
    InstallContextTemplates(dev, ctx);
    HookDeviceVtable(dev);
    Log("Hooks installed");
    SafeRelease(ctx);
    dev->Release();
    return true;
}

// ================================================================== render scale / TAA upsampling (game cvars)
// The game ignores [SystemSettings] in Engine.ini, so the mod writes two console variables directly.
// Found in Borderlands3.exe (static analysis of the cvar registrations): each
// TAutoConsoleVariable object is {vtable, IConsoleVariable*, TConsoleVariableData<T>*}; the data is
// T[2] = {game thread value, render thread value}. Used only if the object's vtable matches.
static const uint32_t kRvaCvarVtable = 0x4173FF8;
static const uint32_t kRvaTaaUpsampling = 0x6DB5D30; // r.TemporalAA.Upsampling (int)
static const uint32_t kRvaScreenPercentage = 0x6B5F478; // r.ScreenPercentage (float)

template <class T> struct CvarOverride
{
    const char* name;
    volatile T* p;   // TConsoleVariableData<T>: [0] game thread, [1] render thread
    T game;          // the game's own value
    T written;       // last value the mod wrote
    bool active;     // the mod's value is applied
    // Returns true when the game changed the value while the mod's value was applied.
    bool Apply(bool want, T val)
    {
        if (!p)
            return false;
        T cur = p[0];
        bool changedByGame = active && cur != written;
        if (!active || cur != written)
            game = cur; // set by the game (settings menu, scalability)
        if (changedByGame && OnGameChange())
            return true;
        if (want)
        {
            if (cur != val || p[1] != val || !active)
            {
                p[0] = val, p[1] = val;
                g_resChangedAt = NowSec();
                if (!active || written != val)
                    Log("%s = %g (game value %g)", name, (double)val, (double)game);
            }
            written = val, active = true;
        }
        else if (active)
        {
            p[0] = game, p[1] = game;
            g_resChangedAt = NowSec();
            active = false;
            Log("%s back to the game's value %g", name, (double)game);
        }
        return false;
    }
    bool (*onGameChange)(T value) = nullptr; // true: stop overriding (the game's change wins)
    bool OnGameChange()
    {
        if (!onGameChange || !onGameChange(game))
            return false;
        active = false; // keep the game's new value, written by the game itself
        return true;
    }
};
static CvarOverride<int> g_cvTaau = {"r.TemporalAA.Upsampling"};
static CvarOverride<float> g_cvScale = {"r.ScreenPercentage"};
static bool g_cvarsResolved;

static void* CvarData(uint32_t rva)
{
    uint8_t* base = (uint8_t*)GetModuleHandleW(nullptr);
    IMAGE_NT_HEADERS64* nt = (IMAGE_NT_HEADERS64*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    if (rva + 24 > nt->OptionalHeader.SizeOfImage)
        return nullptr;
    void** obj = (void**)(base + rva);
    if (obj[0] != base + kRvaCvarVtable || !obj[1] || !obj[2])
        return nullptr;
    MEMORY_BASIC_INFORMATION mi;
    if (!VirtualQuery(obj[2], &mi, sizeof(mi)) || mi.State != MEM_COMMIT || !(mi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)))
        return nullptr;
    return obj[2];
}

static void ResolveCvars()
{
    static double lastTry = -10;
    if (g_cvarsResolved || NowSec() - lastTry < 2.0)
        return;
    lastTry = NowSec();
    int* taau = (int*)CvarData(kRvaTaaUpsampling);
    float* sp = (float*)CvarData(kRvaScreenPercentage);
    if (!taau || !sp || (taau[0] != 0 && taau[0] != 1) || !(sp[0] >= 10.0f && sp[0] <= 400.0f))
        return;
    g_cvTaau.p = taau, g_cvScale.p = sp;
    g_cvarsResolved = true;
    Log("Game cvars found: r.TemporalAA.Upsampling = %d, r.ScreenPercentage = %g", taau[0], sp[0]);
}

static void Toast(const char* t);
static bool g_menuDirty;

// The player changed Resolution Scale in the game's own menu while the mod set the render scale:
// the latest change wins, so the mod hands render scale back to the game.
static bool OnGameScaleChange(float v)
{
    Log("r.ScreenPercentage changed by the game to %g: render resolution back to the game's setting", v);
    g_cfg.renderScale = 0, g_ui.scale = 0, g_menuDirty = true;
    char t[64];
    sprintf_s(t, "Render resolution: game setting (%.0f%%)", v);
    Toast(t);
    return true;
}

static void ApplyCvars()
{
    g_cvScale.onGameChange = OnGameScaleChange;
    ResolveCvars();
    bool on = g_enabled != 0;
    g_cvTaau.Apply(on && g_cfg.upscale, 1);
    g_cvScale.Apply(on && g_cfg.renderScale > 0, g_cfg.renderScale * 100.0f);
}

// ================================================================== in-game menu (Home) and notices
// From the skill template (NFS Heat): the menu thread builds a text grid; the render thread uploads
// it and draws it into the back buffer right after the game's first draw into it (pixel shader).
static const int kMenuCols = 58, kMenuRows = 15;
static uint32_t g_grid[kMenuCols * kMenuRows];
static int g_gridCols, g_gridRows; // used part; 0 rows = nothing to draw
static volatile LONG g_gridVersion;
static SRWLOCK g_gridLock = SRWLOCK_INIT;
static volatile bool g_menuOpen;   // full menu, keyboard captured
static volatile bool g_menuPinned; // compact status panel, the game keeps its input
// Failsafes: the menu only holds game input while it is actually on screen, and closes by itself after
// kMenuIdleSec without a key. Esc also closes it from the game's own window thread.
static volatile double g_menuDrawnAt; // last time the overlay drew the open menu
static volatile double g_menuInputAt; // last menu key
static const double kMenuIdleSec = 60.0, kMenuUnseenSec = 1.0;
static volatile LONG g_menuToggleCmd; // "menu" command (testing)
static double g_fpsNow;

static void CloseMenu(const char* why)
{
    if (!g_menuOpen)
        return;
    g_menuOpen = false;
    Log("Menu closed (%s)", why);
}
static int g_menuSel;
static char g_toast[64];
static double g_toastUntil;
enum
{
    kItemScale,
    kItemDlss,
    kItemUpscale,
    kItemPreset,
    kItemReflex,
    kItemReflexSleep,
    kItemPin,
    kItemSave,
    kItemCount
};
static const struct
{
    float scale;
    const char* name;
} kScales[] = {{0.0f, "game setting"}, {1.0f, "100% DLAA"}, {0.77f, "77% Ultra Quality"}, {0.667f, "67% Quality"},
               {0.58f, "58% Balanced"}, {0.5f, "50% Performance"}, {0.333f, "33% Ultra Perf."}};
static const struct
{
    int value;
    const char* name;
} kPresets[] = {{0, "NVIDIA default"}, {6, "F (CNN)"}, {10, "J (DLSS 4)"}, {11, "K (DLSS 4)"},
                {12, "L (DLSS 4.5)"}, {13, "M (DLSS 4.5)"}};
static const int kSleepOrder[] = {1, 3, 2, 0}; // menu order of ReflexSleep values: auto, game, render, driver
static const char* const kReflexNames[] = {"off", "on", "on + boost"};

static const char* PresetName(int v)
{
    for (auto& p : kPresets)
        if (p.value == v)
            return p.name;
    return "custom";
}

static const char* QualityName(float ratio)
{
    return ratio >= 0.99f ? "DLAA" : ratio >= 0.65f ? "Quality" : ratio >= 0.56f ? "Balanced"
                                 : ratio >= 0.45f   ? "Performance"
                                                    : "Ultra Performance";
}

static void GridPut(uint32_t* g, int row, int col, const char* t, int colour)
{
    for (; *t && col < kMenuCols; t++, col++)
        g[row * kMenuCols + col] = (uint8_t)*t | (colour << 8);
}

enum
{
    cWhite,
    cGrey,
    cGreen,
    cYellow,
    cCyan
};

static void RebuildGrid()
{
    uint32_t g[kMenuCols * kMenuRows] = {};
    int cols = 0, rows = 0;
    char b[96];
    if (g_menuOpen || g_menuPinned)
    {
        GridPut(g, 0, 0, "Borderlands 3 DLSS " MOD_VERSION, cCyan);
        uint32_t iw = g_inW, ih = g_inH, ow = g_outW, oh = g_outH;
        bool recent = g_nDlss > 0 && g_lastFallback[0] == 0;
        if (!g_enabled)
            sprintf_s(b, "Game TAA (DLSS off)");
        else if (!recent || !iw)
            sprintf_s(b, "DLSS waiting for the game");
        else if (iw < ow || ih < oh)
            sprintf_s(b, "DLSS %ux%u -> %ux%u  %s", iw, ih, ow, oh, QualityName((float)iw / ow));
        else
            sprintf_s(b, "DLAA %ux%u", iw, ih);
        double fps = g_presents && g_ftAvg > 0 ? 1000.0 / g_ftAvg : g_fpsNow; // Present-based when hooked
        if (fps > 0)
            sprintf_s(b + strlen(b), sizeof(b) - strlen(b), "  %.0f FPS", fps);
        GridPut(g, 1, 0, b, g_enabled ? cGreen : cYellow);
        int w = std::max((int)strlen(b), 26);
        if (g_ftAvg > 0)
        {
            int k = sprintf_s(b, "Frame time %.1f ms (max %.1f)", g_ftAvg, g_ftMax);
            if (g_latNow > 0)
                sprintf_s(b + k, sizeof(b) - k, "  Input->GPU %.1f ms", g_latNow);
            GridPut(g, 2, 0, b, cWhite);
            w = std::max(w, (int)strlen(b));
        }
        if (!g_menuOpen)
        {
            AcquireSRWLockExclusive(&g_gridLock);
            memcpy(g_grid, g, sizeof(g));
            g_gridCols = w, g_gridRows = g_ftAvg > 0 ? 3 : 2; // the shader reads the first w of each row (repacked)
            ReleaseSRWLockExclusive(&g_gridLock);
            InterlockedIncrement(&g_gridVersion);
            return;
        }
        auto item = [&](int row, int id, const char* label, const char* value) {
            bool sel = g_menuSel == id;
            GridPut(g, row, 0, sel ? ">" : " ", cYellow);
            GridPut(g, row, 2, label, cWhite);
            if (value)
            {
                sprintf_s(b, "< %s >", value);
                GridPut(g, row, 22, b, sel ? cYellow : cWhite);
            }
        };
        {
            char sv[40];
            const char* nm = nullptr;
            for (auto& k : kScales)
                if (fabsf(k.scale - g_ui.scale) < 0.002f)
                    nm = k.name;
            if (!nm)
                sprintf_s(sv, "%d%%", (int)(g_ui.scale * 100 + 0.5f)), nm = sv;
            item(3, kItemScale, "Render resolution", nm);
        }
        item(4, kItemDlss, "DLSS", g_ui.enabled ? "on" : "off (game TAA)");
        item(5, kItemUpscale, "Upscaling", g_ui.upscale ? "on (DLSS to output)" : "off (game stretches)");
        item(6, kItemPreset, "Preset", PresetName(g_ui.preset));
        {
            char rv[40];
            bool unavailable = g_cfg.reflex && (g_reflexApplied & 15) == g_cfg.reflex && !g_reflexActive;
            sprintf_s(rv, "%s%s", kReflexNames[g_ui.reflex],
                      g_reflexHold ? " (paused for switch)" : unavailable ? " (unavailable)"
                      : !g_ui.reflex && g_cfg.reflexMeasureOff ? " (measuring)" : "");
            item(7, kItemReflex, "NVIDIA Reflex", rv);
            const char* now = g_tuneStep >= 0 ? "testing" : g_sleepGame ? "game thread" : "render thread";
            int m = g_ui.reflexSleep;
            if (g_cfg.reflexBasic)
                sprintf_s(rv, "after Present (basic)");
            else if (m == 1)
                sprintf_s(rv, "auto: %s", now);
            else
                sprintf_s(rv, "%s", m == 3 ? (g_simSrc >= 0 ? "game thread" : "game thread (not found)")
                                    : m == 2 ? "render thread" : "driver");
            item(8, kItemReflexSleep, "Reflex sleep", rv);
        }
        item(9, kItemPin, "Keep status on", g_cfg.keepOnScreen ? "on (Home: play with it)" : "off");
        item(10, kItemSave, g_menuDirty ? "Save to BL3DLSS.ini (Enter) *" : "Save to BL3DLSS.ini (Enter)", nullptr);
        if (!g_cvarsResolved)
            GridPut(g, 12, 0, "Render resolution control not found:", cYellow),
                GridPut(g, 13, 0, "using the game's Resolution Scale.", cYellow);
        else if (g_ui.scale > 0)
            GridPut(g, 12, 0, "Set by the mod until changed in the game's menu.", cGrey);
        else
            GridPut(g, 12, 0, "Render resolution: the game's Resolution Scale.", cGrey);
        if (g_cvarsResolved && SwitchPending())
            GridPut(g, 13, 0, "Applying... (one change at a time, to keep the GPU safe)", cYellow);
        GridPut(g, 14, 0, g_cfg.keepOnScreen ? "Up/Down  Left/Right  Home play  Esc close" :
                                               "Up/Down select  Left/Right change  Home/Esc close", cGrey);
        cols = kMenuCols, rows = kMenuRows;
    }
    else if (NowSec() < g_toastUntil)
    {
        GridPut(g, 0, 0, g_toast, cWhite);
        cols = (int)strlen(g_toast), rows = 1;
    }
    AcquireSRWLockExclusive(&g_gridLock);
    memcpy(g_grid, g, sizeof(g));
    g_gridCols = cols, g_gridRows = rows;
    ReleaseSRWLockExclusive(&g_gridLock);
    InterlockedIncrement(&g_gridVersion);
}

static void Toast(const char* t)
{
    strncpy_s(g_toast, t, _TRUNCATE);
    g_toastUntil = NowSec() + 2.0;
    RebuildGrid();
}

// ---- switch failsafe: staged settings
// The menu, the DLSS toggle key and the on/off commands only edit g_ui. StagedApply (menu thread, every
// 15 ms) makes the real switch:
//  - 1 s after the last change, so scrolling 100% -> 77% -> 67% is one switch, not three;
//  - at least 3 s after the previous switch, and only while the game presents frames;
//  - every render-target change (DLSS on/off, upscaling, render scale, preset) together, as one switch;
//  - with Reflex held fully off (no low latency mode, sleep or markers) from 1 s before until 3 s after;
//  - Reflex changes on their own, never in the same step as a render-target change.
// Borderlands 3 hung the GPU (DXGI DEVICE_HUNG; breadcrumbs: the game's own work of the next frame never
// finished) after render scale 100% -> 77% -> 67% within 2 s with Reflex on + boost, after upscaling
// off/on/off within 1.6 s and 2.6 s after Reflex on -> off within 0.5 s.

static UiSettings LiveSettings()
{
    return {(int)g_enabled, g_cfg.upscale, g_cfg.preset, g_cfg.reflex, g_cfg.reflexSleep, g_cfg.renderScale};
}
static void UiSync() { g_ui = LiveSettings(), g_uiInit = true; }
static void UiChanged()
{
    if (!g_uiInit)
        UiSync();
    g_uiChangedAt = NowSec();
}
static bool RtPending(const UiSettings& l)
{
    return g_ui.enabled != l.enabled || g_ui.upscale != l.upscale || g_ui.preset != l.preset ||
           fabsf(g_ui.scale - l.scale) > 0.002f;
}
static bool ReflexPending(const UiSettings& l) { return g_ui.reflex != l.reflex || g_ui.reflexSleep != l.reflexSleep; }
static bool SwitchPending()
{
    UiSettings l = LiveSettings();
    return g_uiInit && (RtPending(l) || ReflexPending(l) || g_reflexHold);
}

static void StagedApply() // menu thread
{
    if (!g_uiInit)
        UiSync();
    double t = NowSec();
    UiSettings l = LiveSettings();
    bool rt = RtPending(l), rx = ReflexPending(l);
    if (g_holdStep == 1 && !rt) // the change was taken back while Reflex was held
        g_holdUntil = t;
    if (g_holdStep && t >= g_holdUntil && !rt)
    {
        g_holdStep = 0, g_reflexHold = false;
        Log("Switch: Reflex back to %s", kReflexNames[g_cfg.reflex]);
    }
    if ((!rt && !rx) || t - g_uiChangedAt < 1.0 || t - g_lastSwitchAt < 3.0 ||
        (g_presents && t - g_lastPresentAt > 0.25)) // Present not hooked: time only
        return;
    if (rt)
    {
        if (!g_reflexHold && (g_cfg.reflex || g_cfg.reflexMeasureOff || (g_reflexApplied & 15)))
        {
            g_reflexHold = true, g_holdStep = 1, g_holdUntil = t + 1.0;
            Log("Switch: Reflex held off for the switch");
            return;
        }
        if (g_holdStep == 1 && t < g_holdUntil)
            return;
        Log("Switch: DLSS %d -> %d, upscaling %d -> %d, render scale %.3f -> %.3f, preset %d -> %d", l.enabled,
            g_ui.enabled, l.upscale, g_ui.upscale, l.scale, g_ui.scale, l.preset, g_ui.preset);
        if (g_ui.enabled != l.enabled || g_ui.upscale != l.upscale)
        {
            InterlockedExchange(&g_enabled, g_ui.enabled);
            g_cfg.upscale = g_ui.upscale;
            InterlockedExchange(&g_wantReset, 1);
        }
        if (g_ui.preset != l.preset)
            g_cfg.preset = g_ui.preset, InterlockedExchange(&g_wantRecreate, 1);
        g_cfg.renderScale = g_ui.scale; // ApplyCvars, next in the menu thread loop, writes the game's cvars
        if (g_ui.enabled != l.enabled && !g_menuOpen)
            Toast(g_ui.enabled ? "DLSS on" : "DLSS off (game TAA)");
        g_lastSwitchAt = g_resChangedAt = t;
        if (g_reflexHold)
            g_holdStep = 2, g_holdUntil = t + 3.0;
        return;
    }
    if (g_reflexHold)
        return; // still settling after a render-target switch
    Log("Switch: Reflex %d -> %d, Reflex sleep %d -> %d", l.reflex, g_ui.reflex, l.reflexSleep, g_ui.reflexSleep);
    g_cfg.reflex = g_ui.reflex;
    if (g_ui.reflexSleep != l.reflexSleep)
    {
        g_cfg.reflexSleep = g_ui.reflexSleep;
        if (g_cfg.reflexSleep == 1)
            g_tuned = false; // auto: compare again
        SetSleepSite();
    }
    g_lastSwitchAt = t;
}

static void SetEnabled(bool on) // staged: StagedApply switches
{
    UiChanged();
    g_ui.enabled = on;
    Log("DLSS %s requested", on ? "on" : "off (game TAA)");
    Beep(on ? 880 : 440, 80);
}

// While the menu is open, keyboard (and raw input) messages to the game window are swallowed.
static HWND g_gameWnd;
static WNDPROC g_gameWndProc;
static LRESULT CALLBACK MenuWndProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (g_menuOpen && NowSec() - g_menuDrawnAt > kMenuUnseenSec)
        CloseMenu("not on screen"); // never block input for a menu the player cannot see
    if (g_menuOpen && m == WM_KEYDOWN && w == VK_ESCAPE)
        g_menuPinned = false, CloseMenu("Esc");
    if (g_menuOpen)
        switch (m)
        {
        case WM_KEYDOWN:
        case WM_KEYUP:
        case WM_SYSKEYDOWN:
        case WM_SYSKEYUP:
        case WM_CHAR:
            return 0;
        case WM_INPUT:
            return DefWindowProcW(h, m, w, l);
        }
    return CallWindowProcW(g_gameWndProc, h, m, w, l);
}

static void SubclassGameWindow()
{
    HWND h = GetForegroundWindow();
    DWORD pid = 0;
    if (g_gameWnd || !h || !GetWindowThreadProcessId(h, &pid) || pid != GetCurrentProcessId())
        return;
    g_gameWndProc = (WNDPROC)GetWindowLongPtrW(h, GWLP_WNDPROC);
    g_gameWnd = h;
    SetWindowLongPtrW(h, GWLP_WNDPROC, (LONG_PTR)MenuWndProc);
    Log("Menu: game window %p subclassed for input while the menu is open", h);
}

static void SaveMenuSettings() // the values chosen in the menu (applied or still staged)
{
    if (!g_uiInit)
        UiSync();
    UiSettings u = g_ui;
    wchar_t v[16];
    WritePrivateProfileStringW(L"DLSS", L"Enabled", u.enabled ? L"1" : L"0", g_iniPath);
    WritePrivateProfileStringW(L"DLSS", L"Upscale", u.upscale ? L"1" : L"0", g_iniPath);
    swprintf_s(v, L"%.3f", u.scale);
    WritePrivateProfileStringW(L"DLSS", L"RenderScale", v, g_iniPath);
    swprintf_s(v, L"%d", u.preset);
    WritePrivateProfileStringW(L"DLSS", L"Preset", v, g_iniPath);
    WritePrivateProfileStringW(L"DLSS", L"KeepOnScreen", g_cfg.keepOnScreen ? L"1" : L"0", g_iniPath);
    swprintf_s(v, L"%d", u.reflex);
    WritePrivateProfileStringW(L"DLSS", L"Reflex", v, g_iniPath);
    swprintf_s(v, L"%d", u.reflexSleep);
    if (!g_cfg.reflexBasic) // basic forces render thread; keep the user's choice for ReflexBasic=0
        WritePrivateProfileStringW(L"DLSS", L"ReflexSleep", v, g_iniPath);
    g_menuDirty = false;
    Log("Menu: settings saved (DLSS %d, upscale %d, render scale %.3f, preset %d, reflex %d, reflex sleep %d)",
        u.enabled, u.upscale, u.scale, u.preset, u.reflex, u.reflexSleep);
}

static bool GameHasFocus()
{
    HWND fg = GetForegroundWindow();
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}

// Called every 15 ms from the menu thread.
static void MenuTick()
{
    static bool was[256];
    bool focus = GameHasFocus();
    auto pressed = [&](int vk, bool repeat = false) {
        bool down = focus && (GetAsyncKeyState(vk) & 0x8000) != 0;
        static double next[256];
        bool hit = down && (!was[vk] || (repeat && NowSec() >= next[vk]));
        if (hit)
            next[vk] = NowSec() + (was[vk] ? 0.08 : 0.4);
        was[vk] = down;
        return hit;
    };
    bool changed = false;
    bool toggle = InterlockedExchange(&g_menuToggleCmd, 0) != 0;
    if ((g_cfg.menuKey && pressed(g_cfg.menuKey)) || toggle)
    {
        // Home: closed/pinned -> menu (keys captured); menu -> pinned status (if kept on) or closed.
        g_menuOpen = !g_menuOpen;
        g_menuPinned = !g_menuOpen && g_cfg.keepOnScreen;
        if (g_menuOpen)
            SubclassGameWindow(), g_menuDrawnAt = g_menuInputAt = NowSec();
        Log("Menu %s", g_menuOpen ? "opened" : g_menuPinned ? "pinned (status kept on screen)" : "closed");
        changed = true;
    }
    if (!g_menuOpen && g_cfg.toggleKey && pressed(g_cfg.toggleKey))
        UiChanged(), SetEnabled(!g_ui.enabled);
    if (g_menuOpen && NowSec() - g_menuDrawnAt > kMenuUnseenSec)
        CloseMenu("not on screen"), changed = true;
    if (g_menuOpen && NowSec() - g_menuInputAt > kMenuIdleSec)
        CloseMenu("idle"), changed = true;
    if (g_menuOpen)
    {
        if (pressed(VK_ESCAPE))
            g_menuOpen = false, g_menuPinned = false, changed = true;
        if (pressed(VK_UP, true))
            g_menuSel = (g_menuSel + kItemCount - 1) % kItemCount, changed = true;
        if (pressed(VK_DOWN, true))
            g_menuSel = (g_menuSel + 1) % kItemCount, changed = true;
        int dir = pressed(VK_LEFT, true) ? -1 : pressed(VK_RIGHT, true) ? 1 : 0;
        bool enter = pressed(VK_RETURN);
        if (changed || dir || enter)
            g_menuInputAt = NowSec();
        if (dir || enter)
        {
            changed = true;
            switch (g_menuSel)
            {
            case kItemScale:
            {
                UiChanged();
                int n = (int)(sizeof(kScales) / sizeof(kScales[0])), i = 0;
                while (i < n && fabsf(kScales[i].scale - g_ui.scale) > 0.002f)
                    i++;
                i = i >= n ? 0 : (i + (dir ? dir : 1) + n) % n;
                g_ui.scale = kScales[i].scale, g_menuDirty = true;
                Log("Menu: render scale %s", kScales[i].name);
                break;
            }
            case kItemDlss:
                UiChanged(), SetEnabled(!g_ui.enabled), g_menuDirty = true;
                break;
            case kItemUpscale:
                UiChanged();
                g_ui.upscale = !g_ui.upscale, g_menuDirty = true;
                Log("Menu: upscaling %s", g_ui.upscale ? "on" : "off");
                break;
            case kItemPreset:
            {
                UiChanged();
                int n = (int)(sizeof(kPresets) / sizeof(kPresets[0])), i = 0;
                while (i < n && kPresets[i].value != g_ui.preset)
                    i++;
                i = i >= n ? 0 : (i + (dir ? dir : 1) + n) % n;
                g_ui.preset = kPresets[i].value, g_menuDirty = true;
                Log("Menu: preset %s", kPresets[i].name);
                break;
            }
            case kItemReflex:
                UiChanged();
                g_ui.reflex = (g_ui.reflex + (dir ? dir : 1) + 3) % 3, g_menuDirty = true;
                Log("Menu: Reflex %s", kReflexNames[g_ui.reflex]);
                break;
            case kItemReflexSleep:
            {
                if (g_cfg.reflexBasic)
                    break; // fixed: basic Reflex sleeps after Present
                UiChanged();
                int i = 0;
                while (i < 3 && kSleepOrder[i] != g_ui.reflexSleep)
                    i++;
                g_ui.reflexSleep = kSleepOrder[(i + (dir ? dir : 1) + 4) % 4], g_menuDirty = true;
                Log("Menu: Reflex sleep %d (1 auto, 3 game thread, 2 render thread, 0 driver)", g_ui.reflexSleep);
                break;
            }
            case kItemPin:
                g_cfg.keepOnScreen = !g_cfg.keepOnScreen, g_menuDirty = true;
                break;
            case kItemSave:
                if (enter)
                    SaveMenuSettings();
                break;
            }
        }
    }
    else
        for (int vk : {VK_ESCAPE, VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT, VK_RETURN})
            was[vk] = focus && (GetAsyncKeyState(vk) & 0x8000) != 0;
    // FPS from the TAA pass rate (one per frame), every 0.5 s.
    static double fpsT;
    static LONG64 fpsN;
    if (NowSec() - fpsT >= 0.5)
    {
        LONG64 n = g_nTaaFrames;
        g_fpsNow = fpsT > 0 ? (n - fpsN) / (NowSec() - fpsT) : 0;
        fpsT = NowSec(), fpsN = n;
    }
    // Refresh the open menu twice a second for the status line; drop expired notices.
    static double lastRefresh;
    static bool toastShown;
    static bool openShown, pinShown;
    bool toastNow = NowSec() < g_toastUntil;
    if (changed || ((g_menuOpen || g_menuPinned) && NowSec() - lastRefresh > 0.5) || toastShown != toastNow ||
        openShown != g_menuOpen || pinShown != g_menuPinned)
    {
        lastRefresh = NowSec();
        RebuildGrid();
    }
    toastShown = toastNow, openShown = g_menuOpen, pinShown = g_menuPinned;
}

// Render thread, right after a game draw into the back buffer (RT0 still bound).
static void DrawOverlay(ID3D11DeviceContext* c)
{
    static ID3D11VertexShader* vs;
    static ID3D11PixelShader* ps;
    static ID3D11Buffer *textBuf, *cb;
    static ID3D11ShaderResourceView *textSrv, *fontSrv;
    static ID3DDeviceContextState* ovState; // own state: the menu must work before DLSS has ever run
    static LONG uploaded = -1;
    static bool failed;
    if (failed || g_gridRows == 0)
        return;
    InModScope guard;
    if (!ps)
    {
        ID3D11Device* dev = nullptr;
        c->GetDevice(&dev);
        D3D11_BUFFER_DESC tb = {sizeof(g_grid), D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE, D3D11_CPU_ACCESS_WRITE, 0, 0};
        D3D11_SHADER_RESOURCE_VIEW_DESC tv = {DXGI_FORMAT_R32_UINT, D3D11_SRV_DIMENSION_BUFFER};
        tv.Buffer.NumElements = kMenuCols * kMenuRows;
        D3D11_BUFFER_DESC cbd = {32, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
        D3D11_TEXTURE2D_DESC fd = {(UINT)kFontW, (UINT)kFontCH, 1, 1, DXGI_FORMAT_R8_UNORM, {1, 0}, D3D11_USAGE_IMMUTABLE,
                                   D3D11_BIND_SHADER_RESOURCE, 0, 0};
        D3D11_SUBRESOURCE_DATA fdat = {kFontAtlas, (UINT)kFontW, 0};
        ID3D11Texture2D* font = nullptr;
        ID3D11Device1* dev1 = nullptr;
        D3D_FEATURE_LEVEL fl = dev->GetFeatureLevel();
        bool ok = SUCCEEDED(dev->QueryInterface(__uuidof(ID3D11Device1), (void**)&dev1)) &&
                  SUCCEEDED(dev1->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device1),
                                                           nullptr, &ovState)) &&
                  SUCCEEDED(dev->CreateVertexShader(g_overlayVs, sizeof(g_overlayVs), nullptr, &vs)) &&
                  SUCCEEDED(dev->CreatePixelShader(g_overlayPs, sizeof(g_overlayPs), nullptr, &ps)) &&
                  SUCCEEDED(dev->CreateBuffer(&tb, nullptr, &textBuf)) &&
                  SUCCEEDED(dev->CreateShaderResourceView(textBuf, &tv, &textSrv)) &&
                  SUCCEEDED(dev->CreateBuffer(&cbd, nullptr, &cb)) &&
                  SUCCEEDED(dev->CreateTexture2D(&fd, &fdat, &font)) &&
                  SUCCEEDED(dev->CreateShaderResourceView(font, nullptr, &fontSrv));
        SafeRelease(font), SafeRelease(dev1);
        dev->Release();
        if (!ok)
        {
            Log("ERROR: menu overlay resources could not be created");
            failed = true;
            return;
        }
    }
    ID3D11RenderTargetView* rtv = nullptr;
    c->OMGetRenderTargets(1, &rtv, nullptr);
    ID3D11DeviceContext1* c1 = nullptr;
    if (!rtv || FAILED(c->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&c1)))
    {
        SafeRelease(rtv);
        return;
    }
    D3D11_RENDER_TARGET_VIEW_DESC rd;
    rtv->GetDesc(&rd);
    D3D11_TEXTURE2D_DESC td = {};
    if (ID3D11Resource* r = ViewResourceAny(rtv, &td))
        r->Release();
    bool srgb = rd.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || rd.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    bool hdr = rd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT;
    ID3DDeviceContextState* gameState = nullptr;
    Crumb(c, kCrOverlay);
    c1->SwapDeviceContextState(ovState, &gameState);
    int cols, rows;
    D3D11_MAPPED_SUBRESOURCE m;
    LONG ver = g_gridVersion;
    AcquireSRWLockShared(&g_gridLock);
    cols = g_gridCols, rows = g_gridRows;
    if (ver != uploaded && SUCCEEDED(c->Map(textBuf, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
    {
        // The grid is kMenuCols wide; the shader reads it with the used width, so repack.
        uint32_t* dst = (uint32_t*)m.pData;
        for (int r = 0; r < rows; r++)
            memcpy(dst + r * cols, g_grid + r * kMenuCols, cols * 4);
        c->Unmap(textBuf, 0);
        uploaded = ver;
    }
    ReleaseSRWLockShared(&g_gridLock);
    const UINT ox = 48, oy = 48;
    if (SUCCEEDED(c->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
    {
        struct
        {
            uint32_t x, y, cols, rows;
            float white;
            uint32_t srgb;
            float pad[2];
        } k = {ox, oy, (uint32_t)cols, (uint32_t)rows, hdr ? 2.5f : 1.0f, srgb ? 1u : 0u, {}};
        memcpy(m.pData, &k, sizeof(k));
        c->Unmap(cb, 0);
    }
    UINT w = cols * 12 + 24, h = rows * 24 + 24;
    if (rows > 0 && td.Width > ox + 16 && td.Height > oy + 16)
    {
        D3D11_VIEWPORT vp = {(float)ox, (float)oy, (float)std::min(w, td.Width - ox), (float)std::min(h, td.Height - oy), 0, 1};
        ID3D11ShaderResourceView* srv[2] = {textSrv, fontSrv};
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        c->VSSetShader(vs, nullptr, 0);
        c->PSSetShader(ps, nullptr, 0);
        c->PSSetShaderResources(0, 2, srv);
        c->PSSetConstantBuffers(0, 1, &cb);
        c->OMSetRenderTargets(1, &rtv, nullptr);
        c->RSSetViewports(1, &vp);
        c->Draw(3, 0);
        Crumb(c, kCrOverlayDone);
        if (g_menuOpen)
            g_menuDrawnAt = NowSec();
    }
    // The mod's state must not keep the back buffer bound: DXGI refuses ResizeBuffers while anything
    // references it (the game then asserts: DXGI_ERROR_INVALID_CALL).
    c->ClearState();
    c1->SwapDeviceContextState(gameState, nullptr);
    SafeRelease(gameState);
    SafeRelease(c1);
    rtv->Release();
}

static DWORD WINAPI MenuThread(LPVOID)
{
    for (;;)
    {
        Sleep(15);
        MenuTick();
        StagedApply();
        ApplyCvars();
    }
}

static volatile LONG g_crDumpedFlag;
static void CrumbDump(const char* via, HRESULT hr)
{
    if (InterlockedExchange(&g_crDumpedFlag, 1))
        return;
    HRESULT reason = g_crDev ? g_crDev->GetDeviceRemovedReason() : S_OK;
    double now = NowSec();
    Log("GPU LOST (seen by %s, %08lX; removed reason %08lX). GPU breadcrumbs, oldest frame first "
        "(first stage not done = where the GPU stopped):", via, (unsigned long)hr, (unsigned long)reason);
    for (int k = 7; k >= 0; k--)
    {
        const CrumbFrame& f = g_cr[(g_crFrame - k) & 7];
        if (!f.frame || f.frame + 7 < g_crFrame)
            continue;
        char line[768];
        int n = sprintf_s(line, "  frame %llu:", (unsigned long long)f.frame);
        for (int s = 0; s < kCrCount && n < (int)sizeof(line) - 80; s++)
            if (f.issued[s])
                n += sprintf_s(line + n, sizeof(line) - n, " %s %s (%.3f s ago);", kCrNames[s],
                               f.done[s] ? "done" : "NOT DONE", now - f.t[s]);
        Log("%s", line);
    }
    Log("At loss: last Present %.3f s ago (hr %08lX), DLSS %s, menu %s, Reflex %d (applied %d, markers %d, sleep site %d, "
        "sleeping %s, frame start %s), last Reflex sleep %.2f ms %.3f s ago, longest %.2f ms",
        now - g_lastPresentAt, (unsigned long)g_lastPresentHr, g_enabled ? "on" : "off",
        g_menuOpen ? "open" : g_menuPinned ? "pinned" : "closed", g_cfg.reflex, g_reflexApplied & 15, g_cfg.reflexMarkers,
        g_cfg.reflexSleep, g_cfg.reflexSleep == 0 ? "in the driver" : g_sleepGame ? "on the game thread" : "after Present",
        g_simSrc >= 0 ? kSrcNames[g_simSrc] : "render thread", (double)g_lastSleepMs,
        g_lastSleepAt > 0 ? now - g_lastSleepAt : -1.0, (double)g_maxSleepMs);
    DXGI_QUERY_VIDEO_MEMORY_INFO vm = {};
    if (g_adapter3 && SUCCEEDED(g_adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vm)))
        Log("At loss: VRAM %llu MB used of %llu MB budget", (unsigned long long)(vm.CurrentUsage >> 20),
            (unsigned long long)(vm.Budget >> 20));
}

static void LogStatus(const char* why)
{
    static LONG64 lt, ld, lf;
    static double lastT;
    double t = NowSec(), dt = t - lastT;
    LONG64 taa = g_nTaaFrames, d = g_nDlss, f = g_nFallback;
    Log("Status (%s): DLSS %s, %.1f TAA frames/s (DLSS %.1f/s, game TAA %.1f/s), totals: %lld DLSS, %lld fallback, "
        "%lld View UBs seen (%lld read back), %ld TAA/candidate shaders%s%s",
        why, g_enabled ? "on" : "off", dt > 0 ? (taa - lt) / dt : 0.0, dt > 0 ? (d - ld) / dt : 0.0,
        dt > 0 ? (f - lf) / dt : 0.0, d, f, (long long)g_nViewUbs, (long long)g_nViewReadbacks, (long)g_shaderCount,
        g_lastFallback[0] ? ", last fallback: " : "", g_lastFallback);
    lt = taa, ld = d, lf = f, lastT = t;
    DXGI_QUERY_VIDEO_MEMORY_INFO vm = {};
    if (g_adapter3 && SUCCEEDED(g_adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vm)))
        Log("VRAM: %llu MB used of %llu MB budget", (unsigned long long)(vm.CurrentUsage >> 20),
            (unsigned long long)(vm.Budget >> 20));
    LogReflex();
}

static void RunCommandNow(const char* line);
static void RunCommand(const char* line)
{
    if (!g_uiInit)
        UiSync();
    UiSettings a = LiveSettings();
    RunCommandNow(line);
    UiSettings l = LiveSettings(); // commands that set g_cfg directly (reflex, preset, reload): menu follows
    if (l.enabled != a.enabled)
        g_ui.enabled = l.enabled;
    if (l.upscale != a.upscale)
        g_ui.upscale = l.upscale;
    if (l.preset != a.preset)
        g_ui.preset = l.preset;
    if (l.reflex != a.reflex)
        g_ui.reflex = l.reflex;
    if (l.reflexSleep != a.reflexSleep)
        g_ui.reflexSleep = l.reflexSleep;
    if (l.scale != a.scale)
        g_ui.scale = l.scale;
}
static void RunCommandNow(const char* line)
{
    Log("Command: %s", line);
    if (!_stricmp(line, "on"))
        SetEnabled(true);
    else if (!_stricmp(line, "off"))
        SetEnabled(false);
    else if (!_stricmp(line, "toggle"))
        UiChanged(), SetEnabled(!g_ui.enabled);
    else if (!_stricmp(line, "reload"))
    {
        LoadConfig(false);
        InterlockedExchange(&g_wantReset, 1);
        Log("Config reloaded: preset %d flags %X MVScale %.3f %.3f JitterScale %.3f %.3f WeaponDepth %.3f MVClamp %.2f",
            g_cfg.preset, g_cfg.createFlags, g_cfg.mvScaleX, g_cfg.mvScaleY, g_cfg.jitterScaleX, g_cfg.jitterScaleY,
            g_cfg.weaponDepth, g_cfg.mvClamp);
    }
    else if (!_stricmp(line, "reset"))
        InterlockedExchange(&g_wantReset, 1);
    else if (!_stricmp(line, "recreate"))
        InterlockedExchange(&g_wantRecreate, 1);
    else if (!_stricmp(line, "diag"))
        InterlockedExchange(&g_wantDiag, 1);
    else if (!_stricmp(line, "status"))
        LogStatus("command");
    else if (!_stricmp(line, "menu"))
        InterlockedExchange(&g_menuToggleCmd, 1);
    else if (!_stricmp(line, "pin"))
        g_menuOpen = false, g_menuPinned = !g_menuPinned;
    else if (!_stricmp(line, "passlog"))
        g_passLogLines = 0, InterlockedExchange(&g_passLog, 1);
    else if (!_strnicmp(line, "reflex ", 7))
    {
        g_cfg.reflex = std::min(std::max(atoi(line + 7), 0), 2);
        Log("Reflex: %s", kReflexNames[g_cfg.reflex]);
    }
    else if (!_strnicmp(line, "reflexsleep ", 12))
    {
        g_cfg.reflexSleep = std::min(std::max(atoi(line + 12), 0), 3);
        if (g_cfg.reflexSleep == 1)
            g_tuned = false;
        SetSleepSite();
        Log("Reflex: sleep site %d (1 auto, 2 after Present, 3 game thread, 0 driver only)", g_cfg.reflexSleep);
    }
    else if (!_strnicmp(line, "reflexmarkers ", 14))
    {
        g_cfg.reflexMarkers = atoi(line + 14) != 0;
        Log("Reflex: latency markers %s", g_cfg.reflexMarkers ? "on" : "off");
    }
    else if (!_stricmp(line, "reflexteststuck"))
        g_reflexTestStuck = true, Log("Reflex: test: render frames get no RENDERSUBMIT_START (watchdog should trip)");
    else if (!_stricmp(line, "crumbs"))
        CrumbDump("command (test, device not lost)", S_OK), InterlockedExchange(&g_crDumpedFlag, 0);
    else if (!_stricmp(line, "reflextune"))
        g_tuned = false, Log("Reflex: sleep sites will be compared again");
    else if (!_strnicmp(line, "upscale ", 8))
    {
        UiChanged();
        g_ui.upscale = atoi(line + 8) != 0;
        Log("Upscaling %s requested", g_ui.upscale ? "on" : "off");
    }
    else if (!_strnicmp(line, "scale ", 6))
    {
        float v = (float)atof(line + 6);
        UiChanged();
        g_ui.scale = v > 1.5f ? v / 100.0f : v; // "scale 67" or "scale 0.67"; 0 = game setting
        if (g_ui.scale != 0 && (g_ui.scale < 0.3f || g_ui.scale > 1.0f))
            g_ui.scale = 0;
        Log("Render scale %s %.3f (staged)", g_ui.scale > 0 ? "set to" : "back to the game setting", g_ui.scale);
    }
    else
        Log("Unknown command (on, off, toggle, reload, reset, recreate, diag, status, menu, passlog, upscale 0|1, "
            "scale <percent|0>, reflex 0-2, reflexsleep 0-3, reflexmarkers 0|1, reflextune)");
}

static void PollCommandFile()
{
    wchar_t cp[MAX_PATH];
    swprintf_s(cp, L"%scommand.txt", g_outDir);
    if (GetFileAttributesW(cp) == INVALID_FILE_ATTRIBUTES)
        return;
    FILE* f = nullptr;
    if (_wfopen_s(&f, cp, L"rb") != 0 || !f)
        return;
    char buf[512] = {};
    fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    DeleteFileW(cp);
    char* ctx = nullptr;
    for (char* line = strtok_s(buf, "\r\n", &ctx); line; line = strtok_s(nullptr, "\r\n", &ctx))
    {
        while (*line == ' ')
            line++;
        if (*line)
            RunCommand(line);
    }
}

static DWORD WINAPI BootThread(LPVOID)
{
    if (!InstallHooks())
        return 0;
    if (HANDLE mt = CreateThread(nullptr, 0, MenuThread, nullptr, 0, nullptr))
        CloseHandle(mt);
    double lastStats = NowSec(), lastCmd = 0, lastReflex = 0, lastLat = 0;
    for (;;)
    {
        Sleep(20);
        double t = NowSec();
        if (t - lastCmd >= 0.25)
            lastCmd = t, PollCommandFile();
        if (t - lastLat >= 0.5 && !ReflexActive())
            lastLat = t, g_latNow = 0;
        if (t - lastLat >= 0.5)
        {
            lastLat = t;
            double lat = 0;
            g_latNow = LatencyReport(nullptr, nullptr, nullptr, &lat) >= 8 ? (float)lat : 0.0f;
        }
        if (g_crDev && !g_crDumpedFlag)
        {
            HRESULT why = g_crDev->GetDeviceRemovedReason(); // free-threaded
            if (FAILED(why))
                CrumbDump("device check", why);
        }
        if (t - lastReflex >= 2.0)
        {
            lastReflex = t;
            if (!g_cfg.reflexBasic)
                HookXInput(), EvaluateFrameSources();
        }
        if (g_cfg.statsEverySec > 0 && t - lastStats >= g_cfg.statsEverySec)
            lastStats = t, LogStatus("periodic");
    }
}

extern "C" BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID)
{
    if (reason != DLL_PROCESS_ATTACH)
        return TRUE;
    g_self = hinst;
    DisableThreadLibraryCalls(hinst);
    InitThunks();

    LARGE_INTEGER li;
    QueryPerformanceFrequency(&li);
    g_qpcFreq = (uint64_t)li.QuadPart;
    QueryPerformanceCounter(&li);
    g_qpcStart = (uint64_t)li.QuadPart;
    InitializeCriticalSection(&g_logCs);

    wchar_t mtx[64];
    swprintf_s(mtx, L"Local\\BL3DLSS_%lu", GetCurrentProcessId());
    HANDLE m = CreateMutexW(nullptr, FALSE, mtx);
    if (m && GetLastError() == ERROR_ALREADY_EXISTS)
        return TRUE;

    // Only the game itself (not launchers or crash reporters that load the same DLL name).
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const wchar_t* exeBase = wcsrchr(exe, L'\\');
    exeBase = exeBase ? exeBase + 1 : exe;
    if (_wcsnicmp(exeBase, L"Borderlands3", 12) != 0)
        return TRUE;

    wchar_t self[MAX_PATH];
    GetModuleFileNameW(hinst, self, MAX_PATH);
    lstrcpyW(g_dllDir, self);
    wchar_t* sl = wcsrchr(g_dllDir, L'\\');
    if (sl)
        sl[1] = 0;
    lstrcpyW(g_iniPath, g_dllDir);
    lstrcatW(g_iniPath, L"BL3DLSS.ini");
    LoadConfig(true);
    g_enabled = g_cfg.enabled ? 1 : 0;

    lstrcpyW(g_outDir, g_dllDir);
    lstrcatW(g_outDir, L"BL3DLSS\\");
    CreateDirectoryW(g_outDir, nullptr);
    wchar_t p[MAX_PATH];
    swprintf_s(p, L"%sBL3DLSS.log", g_outDir);
    g_log = _wfsopen(p, L"w", _SH_DENYWR); // readable while the game runs
    Log("BL3DLSS %s loaded into %ls (real xinput1_3 %s), DLSS %s, %d TAA shader hash(es)", MOD_VERSION, exe,
        g_realDll ? "loaded" : "MISSING", g_enabled ? "on" : "off", g_taaHashCount);
    HANDLE th = CreateThread(nullptr, 0, BootThread, nullptr, 0, nullptr);
    if (th)
        CloseHandle(th);
    return TRUE;
}
