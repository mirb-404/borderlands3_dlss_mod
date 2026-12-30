// Reflex test host for the Borderlands 3 DLSS mod (from the dlss-creator skill's host_reflex.cpp).
// Build: testhost\build_reflex.bat -> run_reflex\Borderlands3.exe (the mod only activates in an exe of that name),
// next to xinput1_3.dll (the mod) and BL3DLSS.ini. Args: [gpuLoad loops, e.g. 5000] [order: 0 wait after sim,
// 1 UE4-like wait before input] [seconds]. No args: CPU-bound 26 s run that sends "reflexsleep 2" at 14 s.
// Every run sends "reflexsleep 1" and "status" at 21 s.
// Fake game for the Reflex code: game thread (window, PeekMessage, XInput through the mod's xinput1_3
// export, DirectInput per frame) hands frames to a render thread (Map + Clear + Present), like UE4.
#define DIRECTINPUT_VERSION 0x0800
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <dinput.h>
#include <xinput.h>
#include <stdio.h>
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "dxguid.lib")
#pragma comment(lib, "dinput8.lib")
#include <d3dcompiler.h>
#pragma comment(lib, "d3dcompiler.lib")
static ID3D11Device* d; static ID3D11DeviceContext* c; static IDXGISwapChain1* sc; static ID3D11RenderTargetView* rtv;
static void Spin(double ms){LARGE_INTEGER f,a,b;QueryPerformanceFrequency(&f);QueryPerformanceCounter(&a);do QueryPerformanceCounter(&b);while((b.QuadPart-a.QuadPart)*1000.0/f.QuadPart<ms);}
static ID3D11VertexShader* hvs; static ID3D11PixelShader* hps;
static ID3D11Buffer* cb; static ID3D11RenderTargetView* heavy; static int gpuLoad, ueOrder; static DWORD runMs = 26000; static HANDLE evFrame, evDone; static volatile bool quit; static HWND wnd;
static DWORD WINAPI Render(LPVOID) {
    unsigned n = 0;
    while (!quit) {
        WaitForSingleObject(evFrame, INFINITE);
        D3D11_MAPPED_SUBRESOURCE m; c->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m); ((float*)m.pData)[0] = (float)n; c->Unmap(cb, 0);
        float col[4] = {0.1f, (n % 60) / 60.f, 0.3f, 1}; c->ClearRenderTargetView(rtv, col); if (gpuLoad) { c->OMSetRenderTargets(1, &heavy, 0); D3D11_VIEWPORT vp = {0, 0, 2048, 2048, 0, 1}; c->RSSetViewports(1, &vp); c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); c->VSSetShader(hvs, 0, 0); c->PSSetShader(hps, 0, 0); c->PSSetConstantBuffers(0, 1, &cb); c->Draw(3, 0); }
        Spin(4); // render thread CPU work
        SetEvent(evDone);
        sc->Present(0, 0); n++;
    }
    return 0;
}
int main(int argc, char** argv) {
    if (argc > 1) gpuLoad = atoi(argv[1]), runMs = 36000; if (argc > 2) ueOrder = atoi(argv[2]); if (argc > 3) runMs = atoi(argv[3]) * 1000;
    LoadLibraryW(L"dinput8.dll"); HMODULE mod = LoadLibraryW(L"xinput1_3.dll"); Sleep(1500);
    typedef DWORD(WINAPI * XGS)(DWORD, XINPUT_STATE*); XGS xget = mod ? (XGS)GetProcAddress(mod, "XInputGetState") : nullptr;
    printf("mod %p XInputGetState %p\n", mod, xget);
    wnd = CreateWindowW(L"STATIC", L"host", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 50, 50, 640, 360, 0, 0, 0, 0);
    D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &d, nullptr, &c);
    IDXGIDevice* xd; d->QueryInterface(__uuidof(IDXGIDevice), (void**)&xd); IDXGIAdapter* ad; xd->GetAdapter(&ad);
    IDXGIFactory2* f; ad->GetParent(__uuidof(IDXGIFactory2), (void**)&f);
    DXGI_SWAP_CHAIN_DESC1 sd = {640, 360, DXGI_FORMAT_R8G8B8A8_UNORM, FALSE, {1, 0}, DXGI_USAGE_RENDER_TARGET_OUTPUT, 2};
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    HRESULT hr = f->CreateSwapChainForHwnd(d, wnd, &sd, nullptr, nullptr, &sc); printf("swapchain %08lX\n", hr);
    ID3D11Texture2D* bb; sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb); d->CreateRenderTargetView(bb, 0, &rtv);
    { static const char* src = "cbuffer C : register(b0) { float n; };\n"
      "float4 vs(uint i : SV_VertexID) : SV_Position { return float4((i == 1) ? 3 : -1, (i == 2) ? -3 : 1, 0, 1); }\n"
      "float4 ps(float4 p : SV_Position) : SV_Target { float v = p.x * 0.001 + n; [loop] for (int i = 0; i < LOOPS; i++) v = sin(v) * 1.0001 + 0.1; return v; }\n";
      char loops[16]; sprintf(loops, "%d", gpuLoad > 0 ? gpuLoad : 1); D3D_SHADER_MACRO mac[] = {{"LOOPS", loops}, {0, 0}};
      ID3DBlob *bv, *bp; D3DCompile(src, strlen(src), 0, mac, 0, "vs", "vs_5_0", 0, 0, &bv, 0); D3DCompile(src, strlen(src), 0, mac, 0, "ps", "ps_5_0", 0, 0, &bp, 0);
      d->CreateVertexShader(bv->GetBufferPointer(), bv->GetBufferSize(), 0, &hvs); d->CreatePixelShader(bp->GetBufferPointer(), bp->GetBufferSize(), 0, &hps); }
    { D3D11_TEXTURE2D_DESC td = {2048, 2048, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET}; ID3D11Texture2D* ht; d->CreateTexture2D(&td, 0, &ht); d->CreateRenderTargetView(ht, 0, &heavy); }
    D3D11_BUFFER_DESC bd = {256, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE}; d->CreateBuffer(&bd, 0, &cb);
    typedef HRESULT(WINAPI * DI8C)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
    DI8C di8 = (DI8C)GetProcAddress(GetModuleHandleW(L"dinput8.dll"), "DirectInput8Create");
    IDirectInput8W* di = nullptr; IDirectInputDevice8W* kb = nullptr;
    printf("di %08lX\n", di8(GetModuleHandleW(0), DIRECTINPUT_VERSION, IID_IDirectInput8W, (void**)&di, 0));
    if (di && SUCCEEDED(di->CreateDevice(GUID_SysKeyboard, &kb, 0))) kb->SetDataFormat(&c_dfDIKeyboard), kb->Acquire();
    evFrame = CreateEventW(0, FALSE, FALSE, 0); evDone = CreateEventW(0, FALSE, TRUE, 0);
    CreateThread(0, 0, Render, 0, 0, 0);
    DWORD t0 = GetTickCount(); unsigned frames = 0; bool sent2 = false, sent3 = false;
    while (GetTickCount() - t0 < runMs) {
        if (ueOrder) WaitForSingleObject(evDone, INFINITE); // UE4 style: wait for the render thread before input
        MSG m; while (PeekMessageW(&m, 0, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        XINPUT_STATE xs; if (xget) xget(0, &xs);
        BYTE keys[256]; if (kb) kb->GetDeviceState(256, keys);
        Spin(3); // sim work
        if (!ueOrder) WaitForSingleObject(evDone, INFINITE); // one frame in flight, after the simulation
        SetEvent(evFrame); frames++;
        if (!gpuLoad && !sent2 && GetTickCount() - t0 > 14000) { sent2 = true; FILE* q = _wfopen(L"BL3DLSS\\command.txt", L"w"); fputs("reflexsleep 2\n", q); fclose(q); }
        if (!sent3 && GetTickCount() - t0 > 21000) { sent3 = true; FILE* q = _wfopen(L"BL3DLSS\\command.txt", L"w"); fputs("reflexsleep 1\nstatus\n", q); fclose(q); }
    }
    quit = true; SetEvent(evFrame); Sleep(200);
    printf("frames %u\n", frames);
    return 0;
}
