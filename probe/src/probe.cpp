// Borderlands 3 render probe (from the NFS Heat probe template).
//
// Purpose: find the TAA pass in Borderlands 3 (Unreal Engine 4, D3D11) so a DLSS mod can replace it.
// The probe only observes: every hook calls the game's original function unchanged and records what
// it sees. Nothing is drawn, nothing in the game's memory is patched except D3D11/DXGI vtable slots.
//
// Output (folder BL3Probe\ next to the DLL):
//   BL3Probe.log   load info, device/swapchain info, per-10s stats, capture start/stop
//   shaders.txt        every unique shader the game creates: hash, size, reflection (RDEF) names
//   shaders\*.dxbc     raw shader bytecode (DumpShaders=1), for offline disassembly
//   capture_N.txt      every draw/dispatch/copy/clear/execute during CaptureMs with bound shaders,
//                      render targets, SRVs/UAVs, viewport and constant-buffer contents
//
// Loaded as dinput8.dll or version.dll (proxy; exports jump to the real system DLL).
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <stdio.h>
#include <ctype.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <string>
#include <vector>
#include <unordered_map>

#define PROBE_VERSION "0.8.0-bl3"

// ================================================================== proxy exports
extern "C" void* g_thunkTargets[48];
static const char* const kThunkNames[] = {
    // dinput8.dll (0..5)
    "DirectInput8Create", "DllCanUnloadNow", "DllGetClassObject", "DllRegisterServer", "DllUnregisterServer",
    "GetdfDIJoystick",
    // version.dll (6..22)
    "GetFileVersionInfoA", "GetFileVersionInfoByHandle", "GetFileVersionInfoExA", "GetFileVersionInfoExW",
    "GetFileVersionInfoSizeA", "GetFileVersionInfoSizeExA", "GetFileVersionInfoSizeExW", "GetFileVersionInfoSizeW",
    "GetFileVersionInfoW", "VerFindFileA", "VerFindFileW", "VerInstallFileA", "VerInstallFileW", "VerLanguageNameA",
    "VerLanguageNameW", "VerQueryValueA", "VerQueryValueW",
    // xinput1_3.dll (23..33). Borderlands 3 imports it directly, so the copy in the game folder is
    // loaded; version.dll is not (the app-compat shim loads the system one first). 30..33 are the
    // ordinal-only exports 100..103 (XInputGetStateEx and friends), resolved by ordinal below.
    "XInputGetState", "XInputSetState", "XInputGetCapabilities", "XInputEnable", "XInputGetDSoundAudioDeviceGuids",
    "XInputGetBatteryInformation", "XInputGetKeystroke", nullptr, nullptr, nullptr, nullptr};

extern "C" INT_PTR WINAPI ThunkMissing() { return 0; }
extern "C" __declspec(noinline) const char* WINAPI BL3Probe_Version() { return PROBE_VERSION; }

static HMODULE g_self;
static HMODULE g_realDll;
static wchar_t g_dllDir[MAX_PATH];   // folder of this DLL, with trailing backslash
static wchar_t g_outDir[MAX_PATH];   // g_dllDir + BL3Probe\ (trailing backslash)
static char g_proxyName[64];

static void InitThunks()
{
    for (auto& t : g_thunkTargets)
        t = (void*)ThunkMissing;
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(g_self, self, MAX_PATH);
    const wchar_t* base = wcsrchr(self, L'\\');
    base = base ? base + 1 : self;
    WideCharToMultiByte(CP_UTF8, 0, base, -1, g_proxyName, sizeof(g_proxyName), nullptr, nullptr);
    int first = -1, last = -1;
    const wchar_t* sysName = nullptr;
    if (_wcsicmp(base, L"dinput8.dll") == 0)
        first = 0, last = 5, sysName = L"dinput8.dll";
    else if (_wcsicmp(base, L"version.dll") == 0)
        first = 6, last = 22, sysName = L"version.dll";
    else if (_wcsicmp(base, L"xinput1_3.dll") == 0)
        first = 23, last = 33, sysName = L"xinput1_3.dll";
    if (!sysName)
        return; // loaded under another name (e.g. ASI loader): no forwarding needed
    wchar_t p[MAX_PATH];
    UINT n = GetSystemDirectoryW(p, MAX_PATH);
    if (n == 0 || n > MAX_PATH - 20)
        return;
    lstrcatW(p, L"\\");
    lstrcatW(p, sysName);
    g_realDll = LoadLibraryW(p);
    if (!g_realDll)
        return;
    for (int i = first; i <= last; i++)
    {
        FARPROC f = GetProcAddress(g_realDll, kThunkNames[i] ? kThunkNames[i] : MAKEINTRESOURCEA(100 + (i - 30)));
        if (f)
            g_thunkTargets[i] = (void*)f;
    }
}

// ================================================================== logging / config
static CRITICAL_SECTION g_logCs, g_capCs, g_shFileCs;
static FILE* g_log;
static FILE* g_shFile;
static FILE* g_cap;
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
    int enabled = 1;
    int captureKey = VK_F9;
    int captureMs = 200;         // minimum capture length
    int captureMaxMs = 6000;     // hard limit while waiting for the target shaders
    int captureTargetHits = 4;   // stop once every TargetShaders entry was recorded this often
    int dumpShaders = 1;
    int dumpShadersMaxMB = 512;
    int cbDumpMode = 1;          // 0 none, 1 fullscreen draws + dispatches + keyword shaders, 2 every draw,
                                 // 3 TargetShaders only (+ VS constants of every VSSampleEvery-th draw)
    int vsSampleEvery = 400;
    std::vector<uint64_t> targets;
    int cbDumpBytesPerBuffer = 2048;
    int cbDumpMaxKB = 16384;     // raw CB bytes per capture
    int cbShadowMaxBytes = 65536;
    int cbReadback = 1;          // immediate context: read CB contents back from the GPU (exact)
    int autoCaptureSec = 0;      // >0: capture once, this many seconds after the first frame
    int statsEverySec = 10;
    int hookDelayMs = 0;
    int texCaptureMs = 1000;     // "texcapture": capture length (texture readbacks slow frames down)
    int texDumpMaxMB = 256;      // raw texture bytes written per texture capture
    int texRawStep = 2;          // raw files keep every Nth texel in x and y (2 = half resolution)
    int texMinWidth = 640;       // smaller render targets (bloom mips, shadow tiles...) are skipped
    std::vector<std::string> keywords;
};
static Config g_cfg;

static int IniInt(const wchar_t* ini, const wchar_t* key, int def)
{
    wchar_t v[64];
    GetPrivateProfileStringW(L"Probe", key, L"", v, 64, ini);
    if (!v[0])
        return def;
    wchar_t* end = nullptr;
    long n = wcstol(v, &end, 0); // accepts decimal and 0x hex
    return end == v ? def : (int)n;
}

static void LoadConfig(bool reload = false)
{
    wchar_t ini[MAX_PATH];
    lstrcpyW(ini, g_dllDir);
    lstrcatW(ini, L"BL3Probe.ini");
    g_cfg.enabled = IniInt(ini, L"Enabled", g_cfg.enabled);
    g_cfg.captureKey = IniInt(ini, L"CaptureKey", g_cfg.captureKey);
    g_cfg.captureMs = IniInt(ini, L"CaptureMs", g_cfg.captureMs);
    g_cfg.captureMaxMs = IniInt(ini, L"CaptureMaxMs", g_cfg.captureMaxMs);
    g_cfg.captureTargetHits = IniInt(ini, L"CaptureTargetHits", g_cfg.captureTargetHits);
    g_cfg.dumpShaders = IniInt(ini, L"DumpShaders", g_cfg.dumpShaders);
    g_cfg.dumpShadersMaxMB = IniInt(ini, L"DumpShadersMaxMB", g_cfg.dumpShadersMaxMB);
    g_cfg.cbDumpMode = IniInt(ini, L"CBDumpMode", g_cfg.cbDumpMode);
    g_cfg.cbDumpBytesPerBuffer = IniInt(ini, L"CBDumpBytesPerBuffer", g_cfg.cbDumpBytesPerBuffer);
    g_cfg.cbDumpMaxKB = IniInt(ini, L"CBDumpMaxKB", g_cfg.cbDumpMaxKB);
    g_cfg.cbShadowMaxBytes = IniInt(ini, L"CBShadowMaxBytes", g_cfg.cbShadowMaxBytes);
    g_cfg.cbReadback = IniInt(ini, L"CBReadback", g_cfg.cbReadback);
    g_cfg.vsSampleEvery = IniInt(ini, L"VSSampleEvery", g_cfg.vsSampleEvery);
    {
        wchar_t tw[1024];
        GetPrivateProfileStringW(L"Probe", L"TargetShaders", L"", tw, 1024, ini);
        g_cfg.targets.clear(); // only read while a capture runs, and reloads happen between captures
        for (wchar_t* q = tw; *q;)
        {
            wchar_t* end = nullptr;
            unsigned long long h = wcstoull(q, &end, 16);
            if (end == q)
            {
                q++;
                continue;
            }
            g_cfg.targets.push_back((uint64_t)h);
            q = end;
        }
    }
    g_cfg.autoCaptureSec = IniInt(ini, L"AutoCaptureSec", g_cfg.autoCaptureSec);
    g_cfg.statsEverySec = IniInt(ini, L"StatsEverySec", g_cfg.statsEverySec);
    g_cfg.hookDelayMs = IniInt(ini, L"HookDelayMs", g_cfg.hookDelayMs);
    g_cfg.texCaptureMs = IniInt(ini, L"TexCaptureMs", g_cfg.texCaptureMs);
    g_cfg.texDumpMaxMB = IniInt(ini, L"TexDumpMaxMB", g_cfg.texDumpMaxMB);
    g_cfg.texMinWidth = IniInt(ini, L"TexMinWidth", g_cfg.texMinWidth);
    g_cfg.texRawStep = IniInt(ini, L"TexRawStep", g_cfg.texRawStep);
    if (g_cfg.texRawStep < 1)
        g_cfg.texRawStep = 1;
    if (g_cfg.texCaptureMs < 100)
        g_cfg.texCaptureMs = 100;
    if (g_cfg.texCaptureMs > 20000)
        g_cfg.texCaptureMs = 20000;
    if (g_cfg.captureMs < 20)
        g_cfg.captureMs = 20;
    if (g_cfg.captureMs > 2000)
        g_cfg.captureMs = 2000;
    if (g_cfg.captureMaxMs < g_cfg.captureMs)
        g_cfg.captureMaxMs = g_cfg.captureMs;
    if (g_cfg.captureMaxMs > 20000)
        g_cfg.captureMaxMs = 20000;
    if (reload)
        return; // keywords are read by shader creation on game threads: keep them
    if (g_cfg.cbDumpBytesPerBuffer < 16)
        g_cfg.cbDumpBytesPerBuffer = 16;
    if (g_cfg.cbShadowMaxBytes < 256)
        g_cfg.cbShadowMaxBytes = 256;

    wchar_t kww[1024];
    GetPrivateProfileStringW(L"Probe", L"Keywords",
                             L"taa,temporal,jitter,velocity,motion,history,resolve,upscale,resample", kww, 1024, ini);
    char kw[1024];
    WideCharToMultiByte(CP_UTF8, 0, kww, -1, kw, sizeof(kw), nullptr, nullptr);
    std::string cur;
    for (const char* p = kw;; p++)
    {
        if (*p == ',' || *p == 0)
        {
            while (!cur.empty() && cur.back() == ' ')
                cur.pop_back();
            if (!cur.empty())
                g_cfg.keywords.push_back(cur);
            cur.clear();
            if (!*p)
                break;
        }
        else if (!(cur.empty() && *p == ' '))
            cur += (char)tolower((unsigned char)*p);
    }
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

static std::string Fmt(const char* fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    return buf;
}

static std::string DebugName(ID3D11DeviceChild* o)
{
    if (!o)
        return "";
    char n[160];
    UINT sz = sizeof(n) - 1;
    if (SUCCEEDED(o->GetPrivateData(WKPDID_D3DDebugObjectName, &sz, n)) && sz > 0)
    {
        n[sz < sizeof(n) - 1 ? sz : sizeof(n) - 1] = 0;
        return n;
    }
    return "";
}

static bool ContainsKeyword(const std::string& lower)
{
    for (auto& k : g_cfg.keywords)
        if (lower.find(k) != std::string::npos)
            return true;
    return false;
}

// ================================================================== vtable hooking
struct VtRec
{
    void** vt;
    const char* what;
    void* orig[160];
};
static VtRec g_vts[48];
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

// Returns the record for vt (creates it). Caller holds g_vtLock exclusive.
static VtRec* RecCreate(void** vt, const char* what)
{
    VtRec* r = RecFor(vt);
    if (r)
        return r;
    if (g_vtCount >= (LONG)(sizeof(g_vts) / sizeof(g_vts[0])))
        return nullptr;
    r = &g_vts[g_vtCount];
    r->vt = vt;
    r->what = what;
    MemoryBarrier();
    g_vtCount = g_vtCount + 1;
    return r;
}

static bool PatchSlot(VtRec* r, int idx, void* hook)
{
    void** vt = r->vt;
    if (vt[idx] == hook)
        return true;
    // Hooked before and another layer has since put its own hook in front of ours: leave it.
    if (r->orig[idx] && vt[idx] != r->orig[idx])
        return true;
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

// ================================================================== shader registry
struct ShaderInfo
{
    uint64_t hash;
    char kind; // V P C
    uint32_t size;
    bool interesting;
};
static bool IsTarget(const struct ShaderInfo* si);
static std::unordered_map<void*, ShaderInfo*> g_shByPtr;
static std::unordered_map<uint64_t, ShaderInfo*> g_shByHash;
static SRWLOCK g_shLock = SRWLOCK_INIT;
static volatile LONG g_shaderCount;
static volatile LONG64 g_dumpedBytes;

static const uint8_t* FindChunk(const uint8_t* b, size_t len, const char* cc, uint32_t* outSize)
{
    if (len < 32 || memcmp(b, "DXBC", 4) != 0)
        return nullptr;
    uint32_t count = *(const uint32_t*)(b + 28);
    if (32ull + count * 4ull > len)
        return nullptr;
    for (uint32_t i = 0; i < count; i++)
    {
        uint32_t off = *(const uint32_t*)(b + 32 + 4 * i);
        if ((uint64_t)off + 8 > len)
            continue;
        if (memcmp(b + off, cc, 4) == 0)
        {
            uint32_t sz = *(const uint32_t*)(b + off + 4);
            if ((uint64_t)off + 8 + sz > len)
                return nullptr;
            *outSize = sz;
            return b + off + 8;
        }
    }
    return nullptr;
}

static const char* RdefStr(const uint8_t* r, uint32_t sz, uint32_t off)
{
    if (off >= sz)
        return "?";
    const char* s = (const char*)r + off;
    if (!memchr(s, 0, sz - off))
        return "?";
    return s;
}

static char SitPrefix(uint32_t t)
{
    switch (t)
    {
    case 0: case 1: return 'b';
    case 2: case 5: case 7: return 't';
    case 3: return 's';
    default: return 'u';
    }
}

// Builds the shaders.txt text for one shader and collects every name for the keyword test.
static void DescribeReflection(const uint8_t* code, size_t len, std::string& text, std::string& lowerNames)
{
    uint32_t sz = 0;
    const uint8_t* r = FindChunk(code, len, "RDEF", &sz);
    uint32_t dsz = 0;
    if (FindChunk(code, len, "SDBG", &dsz) || FindChunk(code, len, "SPDB", &dsz))
        text += "  (has debug info chunk)\n";
    if (!r || sz < 28)
    {
        text += "  (no RDEF reflection)\n";
        return;
    }
    const uint32_t* h = (const uint32_t*)r;
    uint32_t cbCount = h[0], cbOff = h[1], bindCount = h[2], bindOff = h[3], target = h[4];
    bool rd11 = sz >= 32 && memcmp(r + 28, "RD11", 4) == 0;
    uint32_t varStride = rd11 ? 40 : 24;
    text += Fmt("  target=%04X creator=%s\n", target & 0xFFFF, RdefStr(r, sz, h[6]));
    auto addName = [&](const char* n) {
        for (const char* p = n; *p; p++)
            lowerNames += (char)tolower((unsigned char)*p);
        lowerNames += '|';
    };
    for (uint32_t i = 0; i < bindCount; i++)
    {
        uint64_t o = (uint64_t)bindOff + i * 32ull;
        if (o + 32 > sz)
            break;
        const uint32_t* b = (const uint32_t*)(r + o);
        const char* n = RdefStr(r, sz, b[0]);
        addName(n);
        text += Fmt("  %c%u%s %s (type=%u dim=%u ret=%u)\n", SitPrefix(b[1]), b[5],
                    b[6] > 1 ? Fmt("..%u", b[5] + b[6] - 1).c_str() : "", n, b[1], b[3], b[2]);
    }
    for (uint32_t i = 0; i < cbCount; i++)
    {
        uint64_t o = (uint64_t)cbOff + i * 24ull;
        if (o + 24 > sz)
            break;
        const uint32_t* c = (const uint32_t*)(r + o);
        const char* n = RdefStr(r, sz, c[0]);
        addName(n);
        text += Fmt("  cbuffer %s size=%u vars=%u\n", n, c[3], c[1]);
        for (uint32_t v = 0; v < c[1]; v++)
        {
            uint64_t vo = (uint64_t)c[2] + v * (uint64_t)varStride;
            if (vo + varStride > sz)
                break;
            const uint32_t* vv = (const uint32_t*)(r + vo);
            const char* vn = RdefStr(r, sz, vv[0]);
            addName(vn);
            text += Fmt("    +%-5u %-4u %s%s\n", vv[1], vv[2], vn, (vv[3] & 2) ? "" : "  (unused)");
        }
    }
}

static void DumpBlob(char kind, uint64_t hash, const void* code, size_t len)
{
    if (!g_cfg.dumpShaders)
        return;
    if (InterlockedAdd64(&g_dumpedBytes, (LONG64)len) > (LONG64)g_cfg.dumpShadersMaxMB * 1024 * 1024)
        return;
    wchar_t p[MAX_PATH];
    swprintf_s(p, L"%sshaders\\%c_%016llx.dxbc", g_outDir, kind, (unsigned long long)hash);
    FILE* f = nullptr;
    if (_wfopen_s(&f, p, L"wb") == 0 && f)
    {
        fwrite(code, 1, len, f);
        fclose(f);
    }
}

static void RegisterShader(char kind, const void* code, SIZE_T len, void* obj)
{
    if (!code || !len || !obj)
        return;
    uint64_t hash = Fnv(code, len);
    uint64_t key = hash ^ ((uint64_t)kind << 56);
    ShaderInfo* si = nullptr;
    bool fresh = false;
    AcquireSRWLockExclusive(&g_shLock);
    auto it = g_shByHash.find(key);
    if (it != g_shByHash.end())
        si = it->second;
    else
    {
        si = new ShaderInfo{hash, kind, (uint32_t)len, false};
        g_shByHash[key] = si;
        fresh = true;
    }
    g_shByPtr[obj] = si;
    ReleaseSRWLockExclusive(&g_shLock);
    if (!fresh)
        return;
    InterlockedIncrement(&g_shaderCount);

    std::string text, names;
    DescribeReflection((const uint8_t*)code, len, text, names);
    si->interesting = ContainsKeyword(names);
    EnterCriticalSection(&g_shFileCs);
    if (g_shFile)
    {
        fprintf(g_shFile, "%cS %016llx size=%u%s\n%s", kind, (unsigned long long)hash, (unsigned)len,
                si->interesting ? "  *KEYWORD*" : "", text.c_str());
        fflush(g_shFile);
    }
    LeaveCriticalSection(&g_shFileCs);
    DumpBlob(kind, hash, code, len);
}

static ShaderInfo* LookupShader(void* obj)
{
    if (!obj)
        return nullptr;
    AcquireSRWLockShared(&g_shLock);
    auto it = g_shByPtr.find(obj);
    ShaderInfo* si = it != g_shByPtr.end() ? it->second : nullptr;
    ReleaseSRWLockShared(&g_shLock);
    return si;
}

static volatile LONG g_targetHits[16];
static bool IsTarget(const ShaderInfo* si)
{
    if (!si)
        return false;
    for (size_t i = 0; i < g_cfg.targets.size(); i++)
        if (g_cfg.targets[i] == si->hash)
        {
            if (i < 16)
                InterlockedIncrement(&g_targetHits[i]);
            return true;
        }
    return false;
}

static std::string ShaderTag(const char* stage, void* obj, ShaderInfo* si)
{
    if (!obj)
        return Fmt(" %s=-", stage);
    std::string s = si ? Fmt(" %s=%016llx%s", stage, (unsigned long long)si->hash, si->interesting ? "*" : "")
                       : Fmt(" %s=?%p", stage, obj);
    std::string n = DebugName((ID3D11DeviceChild*)obj);
    if (!n.empty())
        s += "\"" + n + "\"";
    return s;
}

// ================================================================== constant-buffer shadow
// CB contents are copied at Unmap / UpdateSubresource while a capture is armed, keyed by
// (context, buffer) because deferred contexts record their own copies.
struct PairKey
{
    void* a;
    void* b;
    bool operator==(const PairKey& o) const { return a == o.a && b == o.b; }
};
struct PairHash
{
    size_t operator()(const PairKey& k) const { return (size_t)((uintptr_t)k.a * 0x9E3779B97F4A7C15ull ^ (uintptr_t)k.b); }
};
struct PendingMap
{
    void* data;
    uint32_t size;
};
static std::unordered_map<PairKey, PendingMap, PairHash> g_pending;
static std::unordered_map<PairKey, std::vector<uint8_t>, PairHash> g_shadow;
static std::unordered_map<void*, std::vector<uint8_t>> g_shadowLatest;
static SRWLOCK g_shadowLock = SRWLOCK_INIT;
static volatile LONG g_shadowOn;

static uint32_t CbByteWidth(ID3D11Resource* r)
{
    if (!r)
        return 0;
    D3D11_RESOURCE_DIMENSION d;
    r->GetType(&d);
    if (d != D3D11_RESOURCE_DIMENSION_BUFFER)
        return 0;
    D3D11_BUFFER_DESC bd;
    ((ID3D11Buffer*)r)->GetDesc(&bd);
    return (bd.BindFlags & D3D11_BIND_CONSTANT_BUFFER) ? bd.ByteWidth : 0;
}

static void ShadowWrite(void* ctx, void* buf, uint32_t offset, const void* src, uint32_t size, uint32_t width)
{
    uint32_t cap = (uint32_t)g_cfg.cbShadowMaxBytes;
    uint32_t keep = width < cap ? width : cap;
    if (offset >= keep)
        return;
    if (size > keep - offset)
        size = keep - offset;
    AcquireSRWLockExclusive(&g_shadowLock);
    auto& v = g_shadow[PairKey{ctx, buf}];
    if (v.size() < keep)
        v.resize(keep);
    memcpy(v.data() + offset, src, size);
    auto& l = g_shadowLatest[buf];
    if (l.size() < keep)
        l.resize(keep);
    memcpy(l.data() + offset, src, size);
    ReleaseSRWLockExclusive(&g_shadowLock);
}

static bool ShadowRead(void* ctx, void* buf, uint32_t offset, uint32_t size, std::vector<uint8_t>& out, bool* stale)
{
    bool ok = false;
    AcquireSRWLockShared(&g_shadowLock);
    const std::vector<uint8_t>* v = nullptr;
    auto it = g_shadow.find(PairKey{ctx, buf});
    if (it != g_shadow.end())
        v = &it->second, *stale = false;
    else
    {
        auto jt = g_shadowLatest.find(buf);
        if (jt != g_shadowLatest.end())
            v = &jt->second, *stale = true;
    }
    if (v && offset < v->size())
    {
        uint32_t n = (uint32_t)v->size() - offset;
        if (n > size)
            n = size;
        out.assign(v->data() + offset, v->data() + offset + n);
        ok = true;
    }
    ReleaseSRWLockShared(&g_shadowLock);
    return ok;
}

static void ShadowClear()
{
    AcquireSRWLockExclusive(&g_shadowLock);
    g_pending.clear();
    g_shadow.clear();
    g_shadowLatest.clear();
    ReleaseSRWLockExclusive(&g_shadowLock);
}

// ================================================================== capture
static volatile LONG g_capOn;          // hooks write events while set
static volatile LONG g_capIndex;
static volatile LONG64 g_seq;
static volatile LONG64 g_cbBudget;
static std::unordered_map<PairKey, uint64_t, PairHash> g_cbLastHash; // under g_capCs
static volatile LONG64 g_nDraw, g_nDispatch, g_nExec, g_nFinish;

static void CapWrite(const std::string& s)
{
    EnterCriticalSection(&g_capCs);
    if (g_cap)
        fwrite(s.data(), 1, s.size(), g_cap);
    LeaveCriticalSection(&g_capCs);
}

static void CaptureStart(const char* why)
{
    EnterCriticalSection(&g_capCs);
    if (!g_cap)
    {
        LONG idx = InterlockedIncrement(&g_capIndex);
        wchar_t p[MAX_PATH];
        swprintf_s(p, L"%scapture_%ld.txt", g_outDir, idx);
        _wfopen_s(&g_cap, p, L"wb");
        if (g_cap)
        {
            setvbuf(g_cap, nullptr, _IOFBF, 1 << 20);
            fprintf(g_cap,
                    "# BL3Probe %s capture %ld (%s). Columns: #seq thread ctx I=immediate/D=deferred event args\n"
                    "# RT=render targets, DS=depth, T=SRV slot, U=UAV slot, VP=viewport, b=constant buffer "
                    "(first/num in 16-byte constants). Shader hashes are in shaders.txt; * = keyword match.\n"
                    "# Formats are DXGI_FORMAT numbers.\n",
                    PROBE_VERSION, idx, why);
            g_cbLastHash.clear();
            g_cbBudget = (LONG64)g_cfg.cbDumpMaxKB * 1024;
            g_capOn = 1;
            Log("Capture %ld started (%s)", idx, why);
        }
        else
            Log("Capture: cannot create capture file");
    }
    LeaveCriticalSection(&g_capCs);
}

static void CaptureStop()
{
    EnterCriticalSection(&g_capCs);
    g_capOn = 0;
    if (g_cap)
    {
        fclose(g_cap);
        g_cap = nullptr;
        Log("Capture %ld finished, %lld events", (long)g_capIndex, (long long)g_seq);
    }
    LeaveCriticalSection(&g_capCs);
    g_shadowOn = 0;
    ShadowClear();
}

static void AppendResource(std::string& s, ID3D11Resource* r)
{
    if (!r)
        return;
    D3D11_RESOURCE_DIMENSION d;
    r->GetType(&d);
    switch (d)
    {
    case D3D11_RESOURCE_DIMENSION_BUFFER:
    {
        D3D11_BUFFER_DESC b;
        ((ID3D11Buffer*)r)->GetDesc(&b);
        s += Fmt("%p buf %u bind=%X misc=%X stride=%u", r, b.ByteWidth, b.BindFlags, b.MiscFlags, b.StructureByteStride);
        break;
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
    {
        D3D11_TEXTURE1D_DESC t;
        ((ID3D11Texture1D*)r)->GetDesc(&t);
        s += Fmt("%p tex1d %u a%u m%u f%u", r, t.Width, t.ArraySize, t.MipLevels, t.Format);
        break;
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
    {
        D3D11_TEXTURE2D_DESC t;
        ((ID3D11Texture2D*)r)->GetDesc(&t);
        s += Fmt("%p %ux%u a%u m%u f%u", r, t.Width, t.Height, t.ArraySize, t.MipLevels, t.Format);
        if (t.SampleDesc.Count > 1)
            s += Fmt(" msaa%u", t.SampleDesc.Count);
        s += Fmt(" bind=%X", t.BindFlags);
        break;
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
    {
        D3D11_TEXTURE3D_DESC t;
        ((ID3D11Texture3D*)r)->GetDesc(&t);
        s += Fmt("%p %ux%ux%u 3d m%u f%u", r, t.Width, t.Height, t.Depth, t.MipLevels, t.Format);
        break;
    }
    default:
        s += Fmt("%p ?", r);
    }
    std::string n = DebugName(r);
    if (!n.empty())
        s += " \"" + n + "\"";
}

template <class V> static void AppendView(std::string& s, const char* label, V* v, int viewFmt)
{
    if (!v)
        return;
    ID3D11Resource* r = nullptr;
    v->GetResource(&r);
    s += Fmt("\n    %s vf%d ", label, viewFmt);
    AppendResource(s, r);
    SafeRelease(r);
}

static bool ReadbackCB(ID3D11DeviceContext* c, ID3D11Buffer* b, uint32_t off, uint32_t size, uint32_t width,
                       std::vector<uint8_t>& out);

static void DumpCBs(std::string& s, ID3D11DeviceContext* c, ID3D11Buffer** cbs, UINT* first, UINT* num, int count,
                    const char* stage)
{
    for (int i = 0; i < count; i++)
    {
        if (!cbs[i])
            continue;
        D3D11_BUFFER_DESC bd;
        cbs[i]->GetDesc(&bd);
        UINT f = first ? first[i] : 0;
        UINT n = num ? num[i] : 0;
        s += Fmt("\n    %s.b%d %p width=%u first=%u num=%u", stage, i, cbs[i], bd.ByteWidth, f, n);
        std::string nm = DebugName(cbs[i]);
        if (!nm.empty())
            s += " \"" + nm + "\"";
        uint32_t off = f * 16;
        uint32_t want = n ? n * 16 : bd.ByteWidth;
        if (want > (uint32_t)g_cfg.cbDumpBytesPerBuffer)
            want = (uint32_t)g_cfg.cbDumpBytesPerBuffer;
        if (g_cbBudget <= 0)
        {
            s += " [budget used up]";
            continue;
        }
        std::vector<uint8_t> data;
        bool stale = false;
        bool got = g_cfg.cbReadback && c->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE &&
                   ReadbackCB(c, cbs[i], off, want, bd.ByteWidth, data);
        if (!got)
            got = ShadowRead(c, cbs[i], off, want, data, &stale);
        if (!got || data.empty())
        {
            s += " [no shadow data]";
            continue;
        }
        uint64_t h = Fnv(data.data(), data.size());
        PairKey key{cbs[i], (void*)(uintptr_t)off};
        bool same = false;
        EnterCriticalSection(&g_capCs);
        auto it = g_cbLastHash.find(key);
        same = it != g_cbLastHash.end() && it->second == h;
        g_cbLastHash[key] = h;
        LeaveCriticalSection(&g_capCs);
        if (same)
        {
            s += " [same as last dump]";
            continue;
        }
        InterlockedAdd64(&g_cbBudget, -(LONG64)data.size());
        if (stale)
            s += " [from other context]";
        for (size_t o = 0; o + 16 <= data.size(); o += 16)
        {
            const uint32_t* u = (const uint32_t*)(data.data() + o);
            const float* fl = (const float*)u;
            s += Fmt("\n      c%03u %08X %08X %08X %08X  %.6g %.6g %.6g %.6g", (unsigned)(o / 16), u[0], u[1], u[2], u[3],
                     fl[0], fl[1], fl[2], fl[3]);
        }
    }
}

// Texture snapshots (texcapture): defined after ReadbackCB.
static volatile LONG g_texOn;
static void TexSnap(ID3D11DeviceContext* c, ID3D11ShaderResourceView* v, const char* label, LONG64 seq, std::string& s,
                    uintptr_t shader, int slot);
static void TexBump(ID3D11Resource* r);
template <class V> static void TexBumpView(V* v)
{
    if (!g_texOn || !v)
        return;
    ID3D11Resource* r = nullptr;
    v->GetResource(&r);
    TexBump(r);
    SafeRelease(r);
}

static void OnDraw(ID3D11DeviceContext* c, const char* name, const std::string& args, bool fullscreen, bool compute)
{
    LONG64 seq = InterlockedIncrement64(&g_seq);
    std::string s;
    s.reserve(1024);
    s += Fmt("#%lld t%lu %p %c %s %s", seq, GetCurrentThreadId(), c,
             c->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE ? 'I' : 'D', name, args.c_str());
    bool interesting = g_cfg.cbDumpMode == 2;
    uintptr_t curShader = 0; // identity only (for texcapture raw-file dedupe), never dereferenced
    ID3D11DeviceContext1* c1 = nullptr;
    c->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&c1);
    ID3D11Buffer* cbs[14] = {};
    UINT first[14] = {}, num[14] = {};
    if (compute)
    {
        ID3D11ComputeShader* cs = nullptr;
        c->CSGetShader(&cs, nullptr, nullptr);
        ShaderInfo* si = LookupShader(cs);
        curShader = (uintptr_t)cs;
        s += ShaderTag("CS", cs, si);
        if (g_cfg.cbDumpMode == 1 || (g_cfg.cbDumpMode == 3 && IsTarget(si)))
            interesting = true;
        SafeRelease(cs);
        ID3D11ShaderResourceView* srv[32] = {};
        c->CSGetShaderResources(0, 32, srv);
        for (int i = 0; i < 32; i++)
            if (srv[i])
            {
                D3D11_SHADER_RESOURCE_VIEW_DESC d;
                srv[i]->GetDesc(&d);
                AppendView(s, Fmt("T%d", i).c_str(), srv[i], d.Format);
                TexSnap(c, srv[i], Fmt("%sT%d", compute ? "CS" : "PS", i).c_str(), seq, s, curShader, i);
                srv[i]->Release();
            }
        ID3D11UnorderedAccessView* uav[8] = {};
        c->CSGetUnorderedAccessViews(0, 8, uav);
        for (int i = 0; i < 8; i++)
            if (uav[i])
            {
                D3D11_UNORDERED_ACCESS_VIEW_DESC d;
                uav[i]->GetDesc(&d);
                AppendView(s, Fmt("U%d", i).c_str(), uav[i], d.Format);
                TexBumpView(uav[i]);
                uav[i]->Release();
            }
        if (c1)
            c1->CSGetConstantBuffers1(0, 14, cbs, first, num);
        else
            c->CSGetConstantBuffers(0, 14, cbs);
    }
    else
    {
        ID3D11VertexShader* vs = nullptr;
        ID3D11PixelShader* ps = nullptr;
        c->VSGetShader(&vs, nullptr, nullptr);
        c->PSGetShader(&ps, nullptr, nullptr);
        ShaderInfo* vsi = LookupShader(vs);
        ShaderInfo* psi = LookupShader(ps);
        curShader = (uintptr_t)ps;
        s += ShaderTag("VS", vs, vsi);
        s += ShaderTag("PS", ps, psi);
        if (g_cfg.cbDumpMode == 1 && (fullscreen || (psi && psi->interesting) || (vsi && vsi->interesting)))
            interesting = true;
        if (g_cfg.cbDumpMode == 3 && (IsTarget(psi) || IsTarget(vsi)))
            interesting = true;
        if (g_cfg.cbDumpMode == 3 && g_cfg.vsSampleEvery > 0 && seq % g_cfg.vsSampleEvery == 0 && vs)
        {
            ID3D11Buffer* vcb[14] = {};
            UINT vf[14] = {}, vn[14] = {};
            if (c1)
                c1->VSGetConstantBuffers1(0, 14, vcb, vf, vn);
            else
                c->VSGetConstantBuffers(0, 14, vcb);
            DumpCBs(s, c, vcb, c1 ? vf : nullptr, c1 ? vn : nullptr, 14, "VS");
            for (auto& b : vcb)
                SafeRelease(b);
        }
        SafeRelease(vs);
        SafeRelease(ps);
        D3D11_VIEWPORT vp = {};
        UINT nvp = 1;
        c->RSGetViewports(&nvp, &vp);
        if (nvp)
            s += Fmt(" VP=%.0f,%.0f %.0fx%.0f", vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height);
        ID3D11RenderTargetView* rtv[8] = {};
        ID3D11DepthStencilView* dsv = nullptr;
        ID3D11UnorderedAccessView* uav[8] = {};
        c->OMGetRenderTargetsAndUnorderedAccessViews(8, rtv, &dsv, 0, 8, uav);
        for (int i = 0; i < 8; i++)
            if (rtv[i])
            {
                D3D11_RENDER_TARGET_VIEW_DESC d;
                rtv[i]->GetDesc(&d);
                AppendView(s, Fmt("RT%d", i).c_str(), rtv[i], d.Format);
                TexBumpView(rtv[i]);
                rtv[i]->Release();
            }
        if (dsv)
        {
            D3D11_DEPTH_STENCIL_VIEW_DESC d;
            dsv->GetDesc(&d);
            AppendView(s, d.Flags ? "DS(ro)" : "DS", dsv, d.Format);
            if (!d.Flags)
                TexBumpView(dsv);
            dsv->Release();
        }
        for (int i = 0; i < 8; i++)
            if (uav[i])
            {
                D3D11_UNORDERED_ACCESS_VIEW_DESC d;
                uav[i]->GetDesc(&d);
                AppendView(s, Fmt("PU%d", i).c_str(), uav[i], d.Format);
                TexBumpView(uav[i]);
                uav[i]->Release();
            }
        ID3D11ShaderResourceView* srv[32] = {};
        c->PSGetShaderResources(0, 32, srv);
        for (int i = 0; i < 32; i++)
            if (srv[i])
            {
                D3D11_SHADER_RESOURCE_VIEW_DESC d;
                srv[i]->GetDesc(&d);
                AppendView(s, Fmt("T%d", i).c_str(), srv[i], d.Format);
                TexSnap(c, srv[i], Fmt("%sT%d", compute ? "CS" : "PS", i).c_str(), seq, s, curShader, i);
                srv[i]->Release();
            }
        if (c1)
            c1->PSGetConstantBuffers1(0, 14, cbs, first, num);
        else
            c->PSGetConstantBuffers(0, 14, cbs);
    }
    if (interesting)
        DumpCBs(s, c, cbs, c1 ? first : nullptr, c1 ? num : nullptr, 14, compute ? "CS" : "PS");
    else
    {
        // still list which CBs are bound, without contents
        for (int i = 0; i < 14; i++)
            if (cbs[i])
                s += Fmt(" b%d=%p", i, cbs[i]);
    }
    for (auto& b : cbs)
        SafeRelease(b);
    SafeRelease(c1);
    s += "\n";
    CapWrite(s);
}

static void OnSimpleEvent(ID3D11DeviceContext* c, const std::string& body)
{
    LONG64 seq = InterlockedIncrement64(&g_seq);
    CapWrite(Fmt("#%lld t%lu %p %c ", seq, GetCurrentThreadId(), c,
                 c->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE ? 'I' : 'D') +
             body + "\n");
}

static std::string ResStr(ID3D11Resource* r)
{
    std::string s;
    AppendResource(s, r);
    return s;
}

// ================================================================== D3D11 context hooks
enum
{
    C_DrawIndexed = 12,
    C_Draw = 13,
    C_Map = 14,
    C_Unmap = 15,
    C_DrawIndexedInstanced = 20,
    C_DrawInstanced = 21,
    C_DrawIndexedInstancedIndirect = 39,
    C_DrawInstancedIndirect = 40,
    C_Dispatch = 41,
    C_DispatchIndirect = 42,
    C_CopySubresourceRegion = 46,
    C_CopyResource = 47,
    C_UpdateSubresource = 48,
    C_ClearRenderTargetView = 50,
    C_ResolveSubresource = 57,
    C_ExecuteCommandList = 58,
    C_FinishCommandList = 114,
    C1_UpdateSubresource1 = 116,
};

typedef void(STDMETHODCALLTYPE* PFN_DrawIndexed)(ID3D11DeviceContext*, UINT, UINT, INT);
typedef void(STDMETHODCALLTYPE* PFN_Draw)(ID3D11DeviceContext*, UINT, UINT);
typedef HRESULT(STDMETHODCALLTYPE* PFN_Map)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT,
                                            D3D11_MAPPED_SUBRESOURCE*);
typedef void(STDMETHODCALLTYPE* PFN_Unmap)(ID3D11DeviceContext*, ID3D11Resource*, UINT);
typedef void(STDMETHODCALLTYPE* PFN_DrawIndexedInstanced)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
typedef void(STDMETHODCALLTYPE* PFN_DrawInstanced)(ID3D11DeviceContext*, UINT, UINT, UINT, UINT);
typedef void(STDMETHODCALLTYPE* PFN_DrawIndirect)(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
typedef void(STDMETHODCALLTYPE* PFN_Dispatch)(ID3D11DeviceContext*, UINT, UINT, UINT);
typedef void(STDMETHODCALLTYPE* PFN_DispatchIndirect)(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
typedef void(STDMETHODCALLTYPE* PFN_CopySubresourceRegion)(ID3D11DeviceContext*, ID3D11Resource*, UINT, UINT, UINT, UINT,
                                                           ID3D11Resource*, UINT, const D3D11_BOX*);
typedef void(STDMETHODCALLTYPE* PFN_CopyResource)(ID3D11DeviceContext*, ID3D11Resource*, ID3D11Resource*);
typedef void(STDMETHODCALLTYPE* PFN_UpdateSubresource)(ID3D11DeviceContext*, ID3D11Resource*, UINT, const D3D11_BOX*,
                                                       const void*, UINT, UINT);
typedef void(STDMETHODCALLTYPE* PFN_ClearRTV)(ID3D11DeviceContext*, ID3D11RenderTargetView*, const FLOAT[4]);
typedef void(STDMETHODCALLTYPE* PFN_ResolveSubresource)(ID3D11DeviceContext*, ID3D11Resource*, UINT, ID3D11Resource*,
                                                        UINT, DXGI_FORMAT);
typedef void(STDMETHODCALLTYPE* PFN_ExecuteCommandList)(ID3D11DeviceContext*, ID3D11CommandList*, BOOL);
typedef HRESULT(STDMETHODCALLTYPE* PFN_FinishCommandList)(ID3D11DeviceContext*, BOOL, ID3D11CommandList**);
typedef void(STDMETHODCALLTYPE* PFN_UpdateSubresource1)(ID3D11DeviceContext1*, ID3D11Resource*, UINT, const D3D11_BOX*,
                                                        const void*, UINT, UINT, UINT);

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

typedef void(STDMETHODCALLTYPE* PFN_CopySubresourceRegion0)(ID3D11DeviceContext*, ID3D11Resource*, UINT, UINT, UINT,
                                                            UINT, ID3D11Resource*, UINT, const D3D11_BOX*);
typedef HRESULT(STDMETHODCALLTYPE* PFN_Map0)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT,
                                             D3D11_MAPPED_SUBRESOURCE*);
typedef void(STDMETHODCALLTYPE* PFN_Unmap0)(ID3D11DeviceContext*, ID3D11Resource*, UINT);
static ID3D11Buffer* g_stage;
static ID3D11Device* g_stageDev;
static const uint32_t kStageBytes = 65536;

// Copies a constant-buffer range to a staging buffer and reads it back (a GPU sync; capture only).
// The copy is queued after everything the game has submitted, so it sees exactly what the next
// draw/dispatch reads. Uses the original d3d11 functions so the probe does not record itself.
static bool ReadbackCB(ID3D11DeviceContext* c, ID3D11Buffer* b, uint32_t off, uint32_t size, uint32_t width,
                       std::vector<uint8_t>& out)
{
    if (off >= width)
        return false;
    if (size > width - off)
        size = width - off;
    if (size == 0 || size > kStageBytes)
        return false;
    ID3D11Device* d = nullptr;
    c->GetDevice(&d);
    if (!d)
        return false;
    if (d != g_stageDev)
    {
        SafeRelease(g_stage);
        D3D11_BUFFER_DESC bd = {};
        bd.ByteWidth = kStageBytes;
        bd.Usage = D3D11_USAGE_STAGING;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        HRESULT chr = d->CreateBuffer(&bd, nullptr, &g_stage);
        if (FAILED(chr))
        {
            g_stage = nullptr;
            Log("CB readback: staging buffer creation failed %08lX", chr);
        }
        g_stageDev = d;
    }
    d->Release();
    if (!g_stage)
        return false;
    auto copy = (PFN_CopySubresourceRegion0)OrigCtx(c, C_CopySubresourceRegion);
    auto map = (PFN_Map0)OrigCtx(c, C_Map);
    auto unmap = (PFN_Unmap0)OrigCtx(c, C_Unmap);
    if (!copy || !map || !unmap)
    {
        static LONG once;
        if (!InterlockedExchange(&once, 1))
            Log("CB readback: original functions missing (%p %p %p)", copy, map, unmap);
        return false;
    }
    D3D11_BOX box = {off, 0, 0, off + size, 1, 1};
    copy(c, g_stage, 0, 0, 0, 0, b, 0, &box);
    D3D11_MAPPED_SUBRESOURCE m = {};
    HRESULT hr = map(c, g_stage, 0, D3D11_MAP_READ, 0, &m);
    if (FAILED(hr) || !m.pData)
    {
        static LONG once;
        if (!InterlockedExchange(&once, 1))
            Log("CB readback: staging Map failed %08lX", hr);
        return false;
    }
    out.assign((const uint8_t*)m.pData, (const uint8_t*)m.pData + size);
    unmap(c, g_stage, 0);
    return true;
}


// ================================================================== texture snapshots (texcapture)
// While a texture capture runs, every render-target/UAV/depth texture a draw or dispatch reads
// (SRV, 2D, not MSAA, width >= TexMinWidth) is copied to a staging texture and written raw to
// BL3Probe\tex_N\ (tight rows, mip = the view's most detailed mip), with per-channel statistics in
// the capture line. A texture is saved again only after something wrote to it (a "generation":
// bumped when it is bound as RTV/UAV/writable DSV, cleared, or a copy destination), so each distinct
// state is saved once: TAA inputs (colour, depth, velocity, history) of every captured frame.
// Immediate context only (deferred contexts cannot Map). Uses the original d3d11 functions.
static SRWLOCK g_texLock = SRWLOCK_INIT;
static std::unordered_map<void*, uint32_t> g_texGen;        // resource -> generation
static std::unordered_map<PairKey, LONG64, PairHash> g_texSaved; // (resource, gen) -> event seq
static std::unordered_map<PairKey, LONG64, PairHash> g_texRawSaved; // (shader, slot) -> event seq of its raw file
static volatile LONG64 g_texBudget;
static wchar_t g_texDir[MAX_PATH];
static LONG g_texFiles;

static void TexBump(ID3D11Resource* r)
{
    if (!g_texOn || !r)
        return;
    AcquireSRWLockExclusive(&g_texLock);
    g_texGen[r]++;
    ReleaseSRWLockExclusive(&g_texLock);
}

static uint32_t FormatBytes(DXGI_FORMAT f)
{
    if (f >= 1 && f <= 4) return 16;
    if (f >= 5 && f <= 8) return 12;
    if (f >= 9 && f <= 22) return 8;
    if (f >= 23 && f <= 47) return 4;
    if (f >= 48 && f <= 59) return 2;
    if (f >= 60 && f <= 65) return 1;
    if (f >= 87 && f <= 93) return 4;
    return 0; // compressed / video / unknown: skipped
}

static float HalfToFloat(uint16_t h)
{
    uint32_t sign = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023, u;
    if (e == 0)
    {
        if (m == 0)
            u = sign << 31;
        else
        {
            e = 1;
            while (!(m & 1024)) { m <<= 1; e--; }
            m &= 1023;
            u = (sign << 31) | ((e + 112) << 23) | (m << 13);
        }
    }
    else if (e == 31)
        u = (sign << 31) | 0x7F800000 | (m << 13);
    else
        u = (sign << 31) | ((e + 112) << 23) | (m << 13);
    float f;
    memcpy(&f, &u, 4);
    return f;
}

static float SmallFloat(uint32_t bits, int mBits) // unsigned 10/11-bit floats of R11G11B10
{
    uint32_t e = bits >> mBits, m = bits & ((1u << mBits) - 1);
    if (e == 31)
        return m ? NAN : INFINITY;
    if (e == 0)
        return ldexpf((float)m / (float)(1 << mBits), -14);
    return ldexpf(1.0f + (float)m / (float)(1 << mBits), (int)e - 15);
}

// Decodes one texel of view format vf into up to 4 floats; returns the channel count (0 = unknown).
static int DecodeTexel(DXGI_FORMAT vf, const uint8_t* p, float* o)
{
    switch (vf)
    {
    case DXGI_FORMAT_R32G32B32A32_FLOAT: memcpy(o, p, 16); return 4;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        for (int i = 0; i < 4; i++) o[i] = HalfToFloat(((const uint16_t*)p)[i]);
        return 4;
    case DXGI_FORMAT_R16G16B16A16_UNORM:
        for (int i = 0; i < 4; i++) o[i] = ((const uint16_t*)p)[i] / 65535.0f;
        return 4;
    case DXGI_FORMAT_R32G32_FLOAT: memcpy(o, p, 8); return 2;
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: memcpy(o, p, 4); return 1;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    {
        uint32_t u = *(const uint32_t*)p;
        o[0] = (u & 1023) / 1023.0f, o[1] = ((u >> 10) & 1023) / 1023.0f, o[2] = ((u >> 20) & 1023) / 1023.0f;
        o[3] = (u >> 30) / 3.0f;
        return 4;
    }
    case DXGI_FORMAT_R11G11B10_FLOAT:
    {
        uint32_t u = *(const uint32_t*)p;
        o[0] = SmallFloat(u & 2047, 6), o[1] = SmallFloat((u >> 11) & 2047, 6), o[2] = SmallFloat(u >> 22, 5);
        return 3;
    }
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        for (int i = 0; i < 4; i++) o[i] = p[i] / 255.0f;
        return 4;
    case DXGI_FORMAT_R8G8B8A8_UINT:
        for (int i = 0; i < 4; i++) o[i] = p[i];
        return 4;
    case DXGI_FORMAT_R16G16_FLOAT:
        o[0] = HalfToFloat(((const uint16_t*)p)[0]), o[1] = HalfToFloat(((const uint16_t*)p)[1]);
        return 2;
    case DXGI_FORMAT_R16G16_UNORM:
        o[0] = ((const uint16_t*)p)[0] / 65535.0f, o[1] = ((const uint16_t*)p)[1] / 65535.0f;
        return 2;
    case DXGI_FORMAT_R16G16_SNORM:
        o[0] = fmaxf(((const int16_t*)p)[0] / 32767.0f, -1.f), o[1] = fmaxf(((const int16_t*)p)[1] / 32767.0f, -1.f);
        return 2;
    case DXGI_FORMAT_R32_FLOAT: memcpy(o, p, 4); return 1;
    case DXGI_FORMAT_R32_UINT: o[0] = (float)*(const uint32_t*)p; return 1;
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: o[0] = (*(const uint32_t*)p & 0xFFFFFF) / 16777215.0f; return 1;
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT: o[0] = (float)(*(const uint32_t*)p >> 24); return 1;
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT: o[0] = (float)p[4]; return 1;
    case DXGI_FORMAT_R8G8_UNORM: o[0] = p[0] / 255.0f, o[1] = p[1] / 255.0f; return 2;
    case DXGI_FORMAT_R16_FLOAT: o[0] = HalfToFloat(*(const uint16_t*)p); return 1;
    case DXGI_FORMAT_R16_UNORM: o[0] = *(const uint16_t*)p / 65535.0f; return 1;
    case DXGI_FORMAT_R8_UNORM: o[0] = p[0] / 255.0f; return 1;
    case DXGI_FORMAT_R8_UINT: o[0] = p[0]; return 1;
    default: return 0;
    }
}

struct StageTex
{
    uint32_t w, h;
    DXGI_FORMAT f;
    ID3D11Texture2D* t;
};
static std::vector<StageTex> g_texStage; // render thread only (immediate context)

static void TexSnap(ID3D11DeviceContext* c, ID3D11ShaderResourceView* v, const char* label, LONG64 seq, std::string& s,
                    uintptr_t shader, int slot)
{
    if (!g_texOn || !v || c->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
        return;
    D3D11_SHADER_RESOURCE_VIEW_DESC vd;
    v->GetDesc(&vd);
    UINT mip, slice = 0;
    if (vd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D)
        mip = vd.Texture2D.MostDetailedMip;
    else if (vd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY && vd.Texture2DArray.ArraySize == 1)
        mip = vd.Texture2DArray.MostDetailedMip, slice = vd.Texture2DArray.FirstArraySlice;
    else
        return;
    ID3D11Resource* r = nullptr;
    v->GetResource(&r);
    if (!r)
        return;
    D3D11_TEXTURE2D_DESC td;
    ((ID3D11Texture2D*)r)->GetDesc(&td);
    uint32_t w = td.Width >> mip, h = td.Height >> mip;
    uint32_t bpp = FormatBytes(td.Format);
    if (!w) w = 1;
    if (!h) h = 1;
    if (td.SampleDesc.Count > 1 || w < (uint32_t)g_cfg.texMinWidth || !bpp ||
        !(td.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_DEPTH_STENCIL)))
    {
        r->Release();
        return;
    }
    AcquireSRWLockExclusive(&g_texLock);
    uint32_t gen = g_texGen[r];
    PairKey key{r, (void*)(uintptr_t)gen};
    auto it = g_texSaved.find(key);
    LONG64 prev = it != g_texSaved.end() ? it->second : 0;
    if (!prev)
        g_texSaved[key] = seq;
    ReleaseSRWLockExclusive(&g_texLock);
    if (prev)
    {
        s += Fmt(" [snap = #%lld]", prev);
        r->Release();
        return;
    }
    // Raw file only the first time this (shader, slot) is seen in the capture, at 1/TexRawStep
    // resolution and within TexDumpMaxMB; every later state gets statistics only (text).
    uint32_t step = (uint32_t)g_cfg.texRawStep;
    uint32_t rw = (w + step - 1) / step, rh = (h + step - 1) / step;
    uint64_t bytes = (uint64_t)rw * rh * bpp;
    bool writeRaw = false;
    {
        PairKey pk{(void*)shader, (void*)(uintptr_t)slot};
        AcquireSRWLockExclusive(&g_texLock);
        if (shader && !g_texRawSaved.count(pk) && g_texBudget >= (LONG64)bytes)
        {
            g_texRawSaved[pk] = seq;
            writeRaw = true;
        }
        ReleaseSRWLockExclusive(&g_texLock);
    }
    ID3D11Texture2D* st = nullptr;
    for (auto& e : g_texStage)
        if (e.w == w && e.h == h && e.f == td.Format)
            st = e.t;
    if (!st)
    {
        ID3D11Device* d = nullptr;
        c->GetDevice(&d);
        D3D11_TEXTURE2D_DESC sd = td;
        sd.Width = w, sd.Height = h, sd.MipLevels = 1, sd.ArraySize = 1;
        sd.SampleDesc.Count = 1, sd.SampleDesc.Quality = 0;
        sd.Usage = D3D11_USAGE_STAGING, sd.BindFlags = 0, sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ, sd.MiscFlags = 0;
        HRESULT hr = d ? d->CreateTexture2D(&sd, nullptr, &st) : E_FAIL;
        SafeRelease(d);
        if (FAILED(hr) || !st)
        {
            s += Fmt(" [snap: staging f%u failed %08lX]", td.Format, hr);
            r->Release();
            return;
        }
        g_texStage.push_back({w, h, td.Format, st});
    }
    auto copy = (PFN_CopySubresourceRegion0)OrigCtx(c, C_CopySubresourceRegion);
    auto map = (PFN_Map0)OrigCtx(c, C_Map);
    auto unmap = (PFN_Unmap0)OrigCtx(c, C_Unmap);
    copy(c, st, 0, 0, 0, 0, r, D3D11CalcSubresource(mip, slice, td.MipLevels), nullptr);
    D3D11_MAPPED_SUBRESOURCE m = {};
    HRESULT hr = map(c, st, 0, D3D11_MAP_READ, 0, &m);
    if (FAILED(hr) || !m.pData)
    {
        s += Fmt(" [snap: map failed %08lX]", hr);
        r->Release();
        return;
    }
    if (writeRaw)
    {
        InterlockedAdd64(&g_texBudget, -(LONG64)bytes);
        wchar_t fn[MAX_PATH];
        swprintf_s(fn, L"%se%06lld_%hs_%p_g%u_%ux%u_s%u_f%u_vf%u.raw", g_texDir, seq, label, r, gen, rw, rh, step,
                   td.Format, vd.Format);
        FILE* f = nullptr;
        if (_wfopen_s(&f, fn, L"wb") == 0 && f)
        {
            std::vector<uint8_t> row((size_t)rw * bpp);
            for (uint32_t y = 0; y < h; y += step)
            {
                const uint8_t* src = (const uint8_t*)m.pData + (size_t)y * m.RowPitch;
                for (uint32_t x = 0, i = 0; x < w; x += step, i++)
                    memcpy(&row[(size_t)i * bpp], src + (size_t)x * bpp, bpp);
                fwrite(row.data(), 1, row.size(), f);
            }
            fclose(f);
            InterlockedIncrement(&g_texFiles);
        }
    }
    // Statistics on a 1/4 x 1/4 grid (every 4th texel in x and y), enough to see units and ranges.
    double mn[4] = {1e30, 1e30, 1e30, 1e30}, mx[4] = {-1e30, -1e30, -1e30, -1e30}, sum[4] = {}, sumAbs[4] = {};
    uint64_t n = 0, bad = 0, allZero = 0, rawZero = 0;
    int ch = 0;
    for (uint32_t y = 0; y < h; y += 4)
        for (uint32_t x = 0; x < w; x += 4)
        {
            const uint8_t* p = (const uint8_t*)m.pData + (size_t)y * m.RowPitch + (size_t)x * bpp;
            bool rz = true;
            for (uint32_t b = 0; b < bpp; b++)
                rz = rz && p[b] == 0;
            rawZero += rz;
            float o[4] = {};
            ch = DecodeTexel(vd.Format, p, o);
            if (!ch)
                continue;
            n++;
            bool z = true, isBad = false;
            for (int i = 0; i < ch; i++)
            {
                if (!isfinite(o[i]))
                {
                    isBad = true;
                    continue;
                }
                mn[i] = fmin(mn[i], o[i]), mx[i] = fmax(mx[i], o[i]), sum[i] += o[i], sumAbs[i] += fabs(o[i]);
                z = z && o[i] == 0;
            }
            bad += isBad, allZero += z;
        }
    unmap(c, st, 0);
    uint64_t total = ((h + 3) / 4) * (uint64_t)((w + 3) / 4);
    s += Fmt("\n      snap %s %ux%u mip%u%s rawzero=%.1f%%", label, w, h, mip,
             writeRaw ? Fmt(" -> tex_%ld\\e%06lld_*.raw", (long)g_capIndex, seq).c_str() : " (stats only)",
             total ? 100.0 * rawZero / total : 0.0);
    if (ch && n)
    {
        s += Fmt(" allzero=%.1f%% nan/inf=%llu", 100.0 * allZero / n, (unsigned long long)bad);
        for (int i = 0; i < ch; i++)
            s += Fmt(" | c%d min %.6g max %.6g mean %.6g meanabs %.6g", i, mn[i], mx[i], sum[i] / n, sumAbs[i] / n);
    }
    else
        s += " (format not decoded, raw file only)";
    r->Release();
}

static void TexCaptureBegin()
{
    AcquireSRWLockExclusive(&g_texLock);
    g_texGen.clear();
    g_texSaved.clear();
    g_texRawSaved.clear();
    ReleaseSRWLockExclusive(&g_texLock);
    g_texBudget = (LONG64)g_cfg.texDumpMaxMB << 20;
    g_texFiles = 0;
    swprintf_s(g_texDir, L"%stex_%ld\\", g_outDir, (long)g_capIndex + 1); // CaptureStart increments
    CreateDirectoryW(g_texDir, nullptr);
    g_texOn = 1;
}

static void TexCaptureEnd()
{
    g_texOn = 0;
    Log("Texture capture: %ld files, %lld MB", (long)g_texFiles,
        (long long)((((LONG64)g_cfg.texDumpMaxMB << 20) - g_texBudget) >> 20));
}

static void STDMETHODCALLTYPE Hk_DrawIndexed(ID3D11DeviceContext* c, UINT ic, UINT si, INT bv)
{
    InterlockedIncrement64(&g_nDraw);
    if (g_capOn)
        OnDraw(c, "DrawIndexed", Fmt("ic=%u si=%u bv=%d", ic, si, bv), ic <= 6, false);
    ((PFN_DrawIndexed)OrigCtx(c, C_DrawIndexed))(c, ic, si, bv);
}
static void STDMETHODCALLTYPE Hk_Draw(ID3D11DeviceContext* c, UINT vc, UINT sv)
{
    InterlockedIncrement64(&g_nDraw);
    if (g_capOn)
        OnDraw(c, "Draw", Fmt("vc=%u sv=%u", vc, sv), vc <= 4, false);
    ((PFN_Draw)OrigCtx(c, C_Draw))(c, vc, sv);
}
static void STDMETHODCALLTYPE Hk_DrawIndexedInstanced(ID3D11DeviceContext* c, UINT ic, UINT inst, UINT si, INT bv,
                                                      UINT sinst)
{
    InterlockedIncrement64(&g_nDraw);
    if (g_capOn)
        OnDraw(c, "DrawIndexedInstanced", Fmt("ic=%u inst=%u si=%u bv=%d", ic, inst, si, bv), ic <= 6 && inst == 1,
               false);
    ((PFN_DrawIndexedInstanced)OrigCtx(c, C_DrawIndexedInstanced))(c, ic, inst, si, bv, sinst);
}
static void STDMETHODCALLTYPE Hk_DrawInstanced(ID3D11DeviceContext* c, UINT vc, UINT inst, UINT sv, UINT sinst)
{
    InterlockedIncrement64(&g_nDraw);
    if (g_capOn)
        OnDraw(c, "DrawInstanced", Fmt("vc=%u inst=%u sv=%u", vc, inst, sv), vc <= 4 && inst == 1, false);
    ((PFN_DrawInstanced)OrigCtx(c, C_DrawInstanced))(c, vc, inst, sv, sinst);
}
static void STDMETHODCALLTYPE Hk_DrawIndexedInstancedIndirect(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT off)
{
    InterlockedIncrement64(&g_nDraw);
    if (g_capOn)
        OnDraw(c, "DrawIndexedInstancedIndirect", Fmt("args=%p+%u", b, off), false, false);
    ((PFN_DrawIndirect)OrigCtx(c, C_DrawIndexedInstancedIndirect))(c, b, off);
}
static void STDMETHODCALLTYPE Hk_DrawInstancedIndirect(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT off)
{
    InterlockedIncrement64(&g_nDraw);
    if (g_capOn)
        OnDraw(c, "DrawInstancedIndirect", Fmt("args=%p+%u", b, off), false, false);
    ((PFN_DrawIndirect)OrigCtx(c, C_DrawInstancedIndirect))(c, b, off);
}
static void STDMETHODCALLTYPE Hk_Dispatch(ID3D11DeviceContext* c, UINT x, UINT y, UINT z)
{
    InterlockedIncrement64(&g_nDispatch);
    if (g_capOn)
        OnDraw(c, "Dispatch", Fmt("%ux%ux%u", x, y, z), false, true);
    ((PFN_Dispatch)OrigCtx(c, C_Dispatch))(c, x, y, z);
}
static void STDMETHODCALLTYPE Hk_DispatchIndirect(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT off)
{
    InterlockedIncrement64(&g_nDispatch);
    if (g_capOn)
        OnDraw(c, "DispatchIndirect", Fmt("args=%p+%u", b, off), false, true);
    ((PFN_DispatchIndirect)OrigCtx(c, C_DispatchIndirect))(c, b, off);
}

static HRESULT STDMETHODCALLTYPE Hk_Map(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, D3D11_MAP type, UINT flags,
                                        D3D11_MAPPED_SUBRESOURCE* m)
{
    HRESULT hr = ((PFN_Map)OrigCtx(c, C_Map))(c, r, sub, type, flags, m);
    if (g_shadowOn && SUCCEEDED(hr) && m && m->pData && sub == 0 &&
        (type == D3D11_MAP_WRITE_DISCARD || type == D3D11_MAP_WRITE_NO_OVERWRITE))
    {
        uint32_t w = CbByteWidth(r);
        if (w)
        {
            AcquireSRWLockExclusive(&g_shadowLock);
            g_pending[PairKey{c, r}] = PendingMap{m->pData, w};
            ReleaseSRWLockExclusive(&g_shadowLock);
        }
    }
    return hr;
}
static void STDMETHODCALLTYPE Hk_Unmap(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub)
{
    if (g_shadowOn && sub == 0)
    {
        PendingMap pm = {};
        bool have = false;
        AcquireSRWLockExclusive(&g_shadowLock);
        auto it = g_pending.find(PairKey{c, r});
        if (it != g_pending.end())
        {
            pm = it->second;
            have = true;
            g_pending.erase(it);
        }
        ReleaseSRWLockExclusive(&g_shadowLock);
        if (have)
        {
            uint32_t n = pm.size < (uint32_t)g_cfg.cbShadowMaxBytes ? pm.size : (uint32_t)g_cfg.cbShadowMaxBytes;
            ShadowWrite(c, r, 0, pm.data, n, pm.size);
        }
    }
    ((PFN_Unmap)OrigCtx(c, C_Unmap))(c, r, sub);
}
static void ShadowUpdate(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, const D3D11_BOX* box, const void* src)
{
    if (!g_shadowOn || sub != 0 || !src)
        return;
    uint32_t w = CbByteWidth(r);
    if (!w)
        return;
    uint32_t off = box ? box->left : 0;
    uint32_t size = box ? (box->right > box->left ? box->right - box->left : 0) : w;
    if (size)
        ShadowWrite(c, r, off, src, size, w);
}
static void STDMETHODCALLTYPE Hk_UpdateSubresource(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub,
                                                   const D3D11_BOX* box, const void* src, UINT rp, UINT dp)
{
    ShadowUpdate(c, r, sub, box, src);
    if (g_capOn && !CbByteWidth(r))
        OnSimpleEvent(c, "UpdateSubresource dst=" + ResStr(r) + Fmt(" sub=%u", sub));
    ((PFN_UpdateSubresource)OrigCtx(c, C_UpdateSubresource))(c, r, sub, box, src, rp, dp);
}
static void STDMETHODCALLTYPE Hk_UpdateSubresource1(ID3D11DeviceContext1* c, ID3D11Resource* r, UINT sub,
                                                    const D3D11_BOX* box, const void* src, UINT rp, UINT dp, UINT fl)
{
    ShadowUpdate(c, r, sub, box, src);
    ((PFN_UpdateSubresource1)OrigCtx(c, C1_UpdateSubresource1))(c, r, sub, box, src, rp, dp, fl);
}
static void STDMETHODCALLTYPE Hk_CopySubresourceRegion(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT dsub, UINT x,
                                                       UINT y, UINT z, ID3D11Resource* src, UINT ssub, const D3D11_BOX* box)
{
    if (g_capOn)
    {
        std::string b = box ? Fmt(" box=%u,%u-%u,%u", box->left, box->top, box->right, box->bottom) : "";
        OnSimpleEvent(c, Fmt("CopySubresourceRegion dsub=%u at %u,%u,%u ssub=%u%s\n    dst ", dsub, x, y, z, ssub,
                             b.c_str()) +
                             ResStr(dst) + "\n    src " + ResStr(src));
    }
    if (g_texOn)
        TexBump(dst);
    ((PFN_CopySubresourceRegion)OrigCtx(c, C_CopySubresourceRegion))(c, dst, dsub, x, y, z, src, ssub, box);
}
static void STDMETHODCALLTYPE Hk_CopyResource(ID3D11DeviceContext* c, ID3D11Resource* dst, ID3D11Resource* src)
{
    if (g_capOn)
        OnSimpleEvent(c, "CopyResource\n    dst " + ResStr(dst) + "\n    src " + ResStr(src));
    if (g_texOn)
        TexBump(dst);
    ((PFN_CopyResource)OrigCtx(c, C_CopyResource))(c, dst, src);
}
static void STDMETHODCALLTYPE Hk_ClearRTV(ID3D11DeviceContext* c, ID3D11RenderTargetView* v, const FLOAT col[4])
{
    if (g_capOn && v)
    {
        ID3D11Resource* r = nullptr;
        v->GetResource(&r);
        OnSimpleEvent(c, Fmt("ClearRTV %g %g %g %g ", col[0], col[1], col[2], col[3]) + ResStr(r));
        SafeRelease(r);
    }
    TexBumpView(v);
    ((PFN_ClearRTV)OrigCtx(c, C_ClearRenderTargetView))(c, v, col);
}
static void STDMETHODCALLTYPE Hk_ResolveSubresource(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT dsub,
                                                    ID3D11Resource* src, UINT ssub, DXGI_FORMAT f)
{
    if (g_capOn)
        OnSimpleEvent(c, Fmt("ResolveSubresource f%u\n    dst ", f) + ResStr(dst) + "\n    src " + ResStr(src));
    ((PFN_ResolveSubresource)OrigCtx(c, C_ResolveSubresource))(c, dst, dsub, src, ssub, f);
}
static void STDMETHODCALLTYPE Hk_ExecuteCommandList(ID3D11DeviceContext* c, ID3D11CommandList* l, BOOL restore)
{
    InterlockedIncrement64(&g_nExec);
    if (g_capOn)
        OnSimpleEvent(c, Fmt("ExecuteCommandList list=%p restore=%d", l, restore));
    ((PFN_ExecuteCommandList)OrigCtx(c, C_ExecuteCommandList))(c, l, restore);
}
static HRESULT STDMETHODCALLTYPE Hk_FinishCommandList(ID3D11DeviceContext* c, BOOL restore, ID3D11CommandList** out)
{
    InterlockedIncrement64(&g_nFinish);
    HRESULT hr = ((PFN_FinishCommandList)OrigCtx(c, C_FinishCommandList))(c, restore, out);
    if (g_capOn)
        OnSimpleEvent(c, Fmt("FinishCommandList -> list=%p hr=%08lX", (SUCCEEDED(hr) && out) ? *out : nullptr, hr));
    return hr;
}

// d3d11 gives every context its own copy of the vtable (inside the object) and swaps 24 of its slots
// between a "steady" and a "first call after Flush" variant all the time. A patched object table is
// therefore undone at the next Flush. The steady variant is copied from a static template table in
// d3d11.dll's .rdata, and the flush variant re-dispatches through the table after restoring it, so
// patching the template catches every call. The templates are found by matching a fresh dummy
// context's table (immediate and deferred have different ones).
static const struct
{
    int slot;
    void* hook;
} kCtxHooks[] = {
    {C_DrawIndexed, (void*)Hk_DrawIndexed},
    {C_Draw, (void*)Hk_Draw},
    {C_Map, (void*)Hk_Map},
    {C_Unmap, (void*)Hk_Unmap},
    {C_DrawIndexedInstanced, (void*)Hk_DrawIndexedInstanced},
    {C_DrawInstanced, (void*)Hk_DrawInstanced},
    {C_DrawIndexedInstancedIndirect, (void*)Hk_DrawIndexedInstancedIndirect},
    {C_DrawInstancedIndirect, (void*)Hk_DrawInstancedIndirect},
    {C_Dispatch, (void*)Hk_Dispatch},
    {C_DispatchIndirect, (void*)Hk_DispatchIndirect},
    {C_CopySubresourceRegion, (void*)Hk_CopySubresourceRegion},
    {C_CopyResource, (void*)Hk_CopyResource},
    {C_UpdateSubresource, (void*)Hk_UpdateSubresource},
    {C_ClearRenderTargetView, (void*)Hk_ClearRTV},
    {C_ResolveSubresource, (void*)Hk_ResolveSubresource},
    {C_ExecuteCommandList, (void*)Hk_ExecuteCommandList},
    {C_FinishCommandList, (void*)Hk_FinishCommandList},
    {C1_UpdateSubresource1, (void*)Hk_UpdateSubresource1},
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
        for (void** q = (void**)p + C_Draw; (uint8_t*)(q - C_Draw + kTableSlots) <= e; q++)
        {
            if (*q != live[C_Draw])
                continue;
            void** tb = q - C_Draw;
            int score = 0;
            for (int i = 0; i < kTableSlots; i++)
                score += tb[i] == live[i];
            if (score > bestScore)
                bestScore = score, best = tb;
        }
    }
    if (!best || bestScore < 100)
    {
        Log("WARNING: %s context template not found (best match %d/%d) - hooks may miss calls", what, bestScore,
            kTableSlots);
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

static std::unordered_map<void*, int> g_ctxSeen; // under g_vtLock

// Patches the context's own table for the slots that currently hold the steady variant (the
// others are restored from the patched template at the next call).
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
                continue; // template slot not hooked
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
    bool fresh = g_ctxSeen.emplace(ctx, 1).second;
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
    D_CreateVertexShader = 12,
    D_CreatePixelShader = 15,
    D_CreateComputeShader = 18,
    D_CreateDeferredContext = 27,
    D1_CreateDeferredContext1 = 44,
    D2_CreateDeferredContext2 = 51,
    D3_CreateDeferredContext3 = 62,
    D_GetImmediateContext = 40,
};
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateShader)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, void**);
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateDeferred)(ID3D11Device*, UINT, ID3D11DeviceContext**);

static void EnsureDevice(ID3D11Device* dev);

static HRESULT STDMETHODCALLTYPE Hk_CreateVertexShader(ID3D11Device* d, const void* code, SIZE_T len,
                                                       ID3D11ClassLinkage* l, void** out)
{
    HRESULT hr = ((PFN_CreateShader)Orig(d, D_CreateVertexShader))(d, code, len, l, out);
    if (SUCCEEDED(hr) && out && *out)
    {
        EnsureDevice(d);
        RegisterShader('V', code, len, *out);
    }
    return hr;
}
static HRESULT STDMETHODCALLTYPE Hk_CreatePixelShader(ID3D11Device* d, const void* code, SIZE_T len,
                                                      ID3D11ClassLinkage* l, void** out)
{
    HRESULT hr = ((PFN_CreateShader)Orig(d, D_CreatePixelShader))(d, code, len, l, out);
    if (SUCCEEDED(hr) && out && *out)
    {
        EnsureDevice(d);
        RegisterShader('P', code, len, *out);
    }
    return hr;
}
static HRESULT STDMETHODCALLTYPE Hk_CreateComputeShader(ID3D11Device* d, const void* code, SIZE_T len,
                                                        ID3D11ClassLinkage* l, void** out)
{
    HRESULT hr = ((PFN_CreateShader)Orig(d, D_CreateComputeShader))(d, code, len, l, out);
    if (SUCCEEDED(hr) && out && *out)
    {
        EnsureDevice(d);
        RegisterShader('C', code, len, *out);
    }
    return hr;
}
static HRESULT STDMETHODCALLTYPE Hk_CreateDeferredContext(ID3D11Device* d, UINT f, ID3D11DeviceContext** out)
{
    HRESULT hr = ((PFN_CreateDeferred)Orig(d, D_CreateDeferredContext))(d, f, out);
    if (SUCCEEDED(hr) && out && *out)
        HookContext(*out);
    return hr;
}
static HRESULT STDMETHODCALLTYPE Hk_CreateDeferredContext1(ID3D11Device* d, UINT f, ID3D11DeviceContext** out)
{
    HRESULT hr = ((PFN_CreateDeferred)Orig(d, D1_CreateDeferredContext1))(d, f, out);
    if (SUCCEEDED(hr) && out && *out)
        HookContext(*out);
    return hr;
}
static HRESULT STDMETHODCALLTYPE Hk_CreateDeferredContext2(ID3D11Device* d, UINT f, ID3D11DeviceContext** out)
{
    HRESULT hr = ((PFN_CreateDeferred)Orig(d, D2_CreateDeferredContext2))(d, f, out);
    if (SUCCEEDED(hr) && out && *out)
        HookContext(*out);
    return hr;
}
static HRESULT STDMETHODCALLTYPE Hk_CreateDeferredContext3(ID3D11Device* d, UINT f, ID3D11DeviceContext** out)
{
    HRESULT hr = ((PFN_CreateDeferred)Orig(d, D3_CreateDeferredContext3))(d, f, out);
    if (SUCCEEDED(hr) && out && *out)
        HookContext(*out);
    return hr;
}

typedef void(STDMETHODCALLTYPE* PFN_GetImmediateContext)(ID3D11Device*, ID3D11DeviceContext**);
static void STDMETHODCALLTYPE Hk_GetImmediateContext(ID3D11Device* d, ID3D11DeviceContext** out)
{
    ((PFN_GetImmediateContext)Orig(d, D_GetImmediateContext))(d, out);
    if (out && *out)
        HookContext(*out);
}

static void HookDeviceVtable(ID3D11Device* dev)
{
    struct
    {
        const IID* iid;
        int slot;
        void* hook;
    } extra[] = {{&__uuidof(ID3D11Device1), D1_CreateDeferredContext1, (void*)Hk_CreateDeferredContext1},
                 {&__uuidof(ID3D11Device2), D2_CreateDeferredContext2, (void*)Hk_CreateDeferredContext2},
                 {&__uuidof(ID3D11Device3), D3_CreateDeferredContext3, (void*)Hk_CreateDeferredContext3}};
    AcquireSRWLockExclusive(&g_vtLock);
    VtRec* r = RecCreate(*(void***)dev, "device");
    if (r)
    {
        PatchSlot(r, D_CreateVertexShader, (void*)Hk_CreateVertexShader);
        PatchSlot(r, D_CreatePixelShader, (void*)Hk_CreatePixelShader);
        PatchSlot(r, D_CreateComputeShader, (void*)Hk_CreateComputeShader);
        PatchSlot(r, D_CreateDeferredContext, (void*)Hk_CreateDeferredContext);
        PatchSlot(r, D_GetImmediateContext, (void*)Hk_GetImmediateContext);
    }
    for (auto& e : extra)
    {
        IUnknown* u = nullptr;
        if (SUCCEEDED(dev->QueryInterface(*e.iid, (void**)&u)) && u)
        {
            VtRec* r2 = RecCreate(*(void***)u, "device1+");
            if (r2)
                PatchSlot(r2, e.slot, e.hook);
            u->Release();
        }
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
    Log("Game D3D11 device %p: feature level %X, creation flags %X, vtable %p", dev, dev->GetFeatureLevel(),
        dev->GetCreationFlags(), *(void**)dev);
    HookDeviceVtable(dev);
    ID3D11DeviceContext* imm = nullptr;
    dev->GetImmediateContext(&imm);
    HookContext(imm);
    SafeRelease(imm);
}

// ================================================================== D3D11CreateDevice interception
// Frostbite appears to copy the context's method pointers when it creates the device: hooking the
// context vtable later (at the first shader) saw no draws at all in probe 0.2.0. So the creation
// functions are intercepted, and the new device and immediate context are hooked before the game
// gets them back. Done two ways: the d3d11.dll export table (for later GetProcAddress calls), and
// every copy of the real function address already stored in the game's image (its import table,
// which Denuvo resolves itself).
static PFN_D3D11_CREATE_DEVICE g_realCreateDevice;
static PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN g_realCreateDeviceSc;

static void OnDeviceCreated(const char* fn, HRESULT hr, ID3D11Device** dev, ID3D11DeviceContext** ctx, UINT flags)
{
    Log("%s(flags %X) -> %08lX device %p context %p", fn, flags, hr, dev ? *dev : nullptr, ctx ? *ctx : nullptr);
    if (FAILED(hr))
        return;
    if (dev && *dev)
    {
        // Log the adapter: on Optimus laptops the game may land on the iGPU (no DLSS there).
        IDXGIDevice* dx = nullptr;
        if (SUCCEEDED((*dev)->QueryInterface(__uuidof(IDXGIDevice), (void**)&dx)) && dx)
        {
            IDXGIAdapter* ad = nullptr;
            DXGI_ADAPTER_DESC d = {};
            if (SUCCEEDED(dx->GetAdapter(&ad)) && ad && SUCCEEDED(ad->GetDesc(&d)))
                Log("Adapter: %ls (vendor %04X, %llu MB VRAM), feature level %X", d.Description, d.VendorId,
                    (unsigned long long)(d.DedicatedVideoMemory >> 20), (*dev)->GetFeatureLevel());
            if (ad) ad->Release();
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
                            Log("Game pointer to the real %s at exe+0x%llX replaced", i ? "D3D11CreateDeviceAndSwapChain" : "D3D11CreateDevice",
                                (unsigned long long)((uint8_t*)q - base));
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

// ================================================================== bootstrap
// No DXGI swap-chain hooks: the Steam overlay re-hooks the shared swap-chain vtable and saves our hook
// as its "original", so the two hooks call each other until the stack overflows (crash at startup in
// probe 0.1.0, via ResizeBuffers). Captures are therefore time-based (CaptureMs).
static bool InstallHooks()
{
    HMODULE d3d11 = LoadLibraryW(L"d3d11.dll");
    auto create = d3d11 ? (PFN_D3D11_CREATE_DEVICE)GetProcAddress(d3d11, "D3D11CreateDevice") : nullptr;
    if (!create)
    {
        Log("ERROR: d3d11.dll / D3D11CreateDevice not available");
        return false;
    }
    // First, before the game can create its device. `create` stays the real function.
    HookDeviceCreation(d3d11);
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
    // Device vtables live in d3d11.dll and are shared by all devices. Context vtables can be per device,
    // so the game's contexts are hooked when its device shows up (first shader creation).
    InstallContextTemplates(dev, ctx); // before the device hooks, so the dummy deferred context is not hooked
    HookDeviceVtable(dev);
    Log("Hooks installed: device vtable %p", *(void**)dev);
    SafeRelease(ctx);
    dev->Release();
    return true;
}

static void LogStats()
{
    static LONG64 ld, lc, le, lfi;
    static double lt;
    double t = NowSec();
    LONG64 d = g_nDraw, c = g_nDispatch, e = g_nExec, fi = g_nFinish;
    double dt = t - lt;
    if (dt > 0)
        Log("Stats per second: %.0f draws, %.0f dispatches, %.1f ExecuteCommandList, %.1f FinishCommandList; "
            "%ld unique shaders; totals %lld draws %lld dispatches %lld exec %lld finish",
            (d - ld) / dt, (c - lc) / dt, (e - le) / dt, (fi - lfi) / dt, (long)g_shaderCount, d, c, e, fi);
    ld = d, lc = c, le = e, lfi = fi, lt = t;
}

static DWORD WINAPI BootThread(LPVOID)
{
    if (g_cfg.hookDelayMs > 0)
        Sleep(g_cfg.hookDelayMs);
    if (!InstallHooks())
        return 0;
    bool keyWasDown = false;
    bool autoDone = false;
    bool texCap = false;
    double firstDrawAt = -1, lastStats = NowSec(), lastCmdCheck = 0;
    for (;;)
    {
        Sleep(25);
        double t = NowSec();
        if (firstDrawAt < 0 && g_nDraw > 0)
            firstDrawAt = t;
        bool down = g_cfg.captureKey && (GetAsyncKeyState(g_cfg.captureKey) & 0x8000) != 0;
        bool trigger = down && !keyWasDown;
        keyWasDown = down;
        if (!autoDone && g_cfg.autoCaptureSec > 0 && firstDrawAt >= 0 && t - firstDrawAt >= g_cfg.autoCaptureSec)
        {
            autoDone = true;
            trigger = true;
        }
        const char* why = "hotkey";
        if (autoDone && trigger && !down)
            why = "auto";
        // Remote control: BL3Probe\command.txt with one command per line (capture, reload, stats).
        // The file is deleted once read; results go to BL3Probe.log.
        if (t - lastCmdCheck >= 0.25)
        {
            lastCmdCheck = t;
            wchar_t cp[MAX_PATH];
            swprintf_s(cp, L"%scommand.txt", g_outDir);
            FILE* f = nullptr;
            if (GetFileAttributesW(cp) != INVALID_FILE_ATTRIBUTES && _wfopen_s(&f, cp, L"rb") == 0 && f)
            {
                char buf[512] = {};
                fread(buf, 1, sizeof(buf) - 1, f);
                fclose(f);
                DeleteFileW(cp);
                for (char* line = strtok(buf, "\r\n"); line; line = strtok(nullptr, "\r\n"))
                {
                    while (*line == ' ')
                        line++;
                    Log("Command: %s", line);
                    if (!_stricmp(line, "capture"))
                        trigger = true, why = "command";
                    else if (!_stricmp(line, "texcapture"))
                        trigger = true, why = "texcapture", texCap = true;
                    else if (!_stricmp(line, "reload"))
                    {
                        LoadConfig(true);
                        Log("Config reloaded: CBDumpMode=%d CaptureMs=%d CaptureMaxMs=%d CaptureTargetHits=%d "
                            "%zu target shader(s), VSSampleEvery=%d",
                            g_cfg.cbDumpMode, g_cfg.captureMs, g_cfg.captureMaxMs, g_cfg.captureTargetHits,
                            g_cfg.targets.size(), g_cfg.vsSampleEvery);
                    }
                    else if (!_stricmp(line, "stats"))
                        LogStats();
                    else
                        Log("Unknown command (use capture, texcapture, reload or stats)");
                }
            }
        }
        if (trigger)
        {
            Beep(880, 80);
            ShadowClear();
            g_shadowOn = 1; // collect CB contents a little before the capture too
            Sleep(60);
            for (auto& h : g_targetHits)
                h = 0;
            if (texCap)
                TexCaptureBegin();
            CaptureStart(why);
            // Runs at least CaptureMs, then until every target shader was recorded CaptureTargetHits
            // times (so the TAA pass is in the file), at most CaptureMaxMs.
            double t0 = NowSec();
            size_t nt = g_cfg.targets.size() < 16 ? g_cfg.targets.size() : 16;
            int limit = texCap ? g_cfg.texCaptureMs : nt ? g_cfg.captureMaxMs : g_cfg.captureMs;
            bool complete = nt == 0;
            for (;;)
            {
                Sleep(10);
                double ms = (NowSec() - t0) * 1000.0;
                if (nt && !texCap && ms >= g_cfg.captureMs)
                {
                    complete = true;
                    for (size_t i = 0; i < nt; i++)
                        if (g_targetHits[i] < g_cfg.captureTargetHits)
                            complete = false;
                    if (complete)
                        break;
                }
                if (ms >= limit)
                    break;
            }
            CaptureStop();
            if (texCap)
                TexCaptureEnd();
            texCap = false;
            std::string hits;
            for (size_t i = 0; i < nt; i++)
                hits += Fmt(" %016llx=%ld", (unsigned long long)g_cfg.targets[i], (long)g_targetHits[i]);
            Log("Capture took %.0f ms, target hits:%s%s", (NowSec() - t0) * 1000.0, hits.empty() ? " (no targets)" : hits.c_str(),
                complete ? "" : "  - INCOMPLETE: a target shader did not run (TAA off? menu or loading screen?)");
            Beep(660, 80);
        }
        if (g_cfg.statsEverySec > 0 && t - lastStats >= g_cfg.statsEverySec)
        {
            lastStats = t;
            LogStats();
        }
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
    InitializeCriticalSection(&g_capCs);
    InitializeCriticalSection(&g_shFileCs);

    // Only one copy hooks, even if the probe is installed under two names.
    wchar_t mtx[64];
    swprintf_s(mtx, L"Local\\BL3Probe_%lu", GetCurrentProcessId());
    HANDLE m = CreateMutexW(nullptr, FALSE, mtx);
    if (m && GetLastError() == ERROR_ALREADY_EXISTS)
        return TRUE;

    wchar_t self[MAX_PATH];
    GetModuleFileNameW(hinst, self, MAX_PATH);
    lstrcpyW(g_dllDir, self);
    wchar_t* sl = wcsrchr(g_dllDir, L'\\');
    if (sl)
        sl[1] = 0;
    LoadConfig();
    if (!g_cfg.enabled)
        return TRUE;

    // Only probe the game itself (not launchers or crash reporters that load the same DLL name).
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const wchar_t* exeBase = wcsrchr(exe, L'\\');
    exeBase = exeBase ? exeBase + 1 : exe;
    if (_wcsnicmp(exeBase, L"Borderlands3", 12) != 0)
        return TRUE;

    lstrcpyW(g_outDir, g_dllDir);
    lstrcatW(g_outDir, L"BL3Probe\\");
    CreateDirectoryW(g_outDir, nullptr);
    wchar_t p[MAX_PATH];
    swprintf_s(p, L"%sshaders", g_outDir);
    CreateDirectoryW(p, nullptr);
    swprintf_s(p, L"%sBL3Probe.log", g_outDir);
    _wfopen_s(&g_log, p, L"w");
    swprintf_s(p, L"%sshaders.txt", g_outDir);
    _wfopen_s(&g_shFile, p, L"w");

    char a[MAX_PATH * 3];
    WideCharToMultiByte(CP_UTF8, 0, exe, -1, a, sizeof(a), nullptr, nullptr);
    Log("BL3Probe %s loaded as %s into %s (real DLL %s)", PROBE_VERSION, g_proxyName, a,
        g_realDll ? "loaded" : "NOT loaded");
    Log("Config: CaptureKey=0x%X CaptureMs=%d DumpShaders=%d CBDumpMode=%d AutoCaptureSec=%d", g_cfg.captureKey,
        g_cfg.captureMs, g_cfg.dumpShaders, g_cfg.cbDumpMode, g_cfg.autoCaptureSec);

    HANDLE t = CreateThread(nullptr, 0, BootThread, nullptr, 0, nullptr);
    if (t)
        CloseHandle(t);
    return TRUE;
}
