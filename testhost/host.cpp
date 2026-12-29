// Test host for the Borderlands 3 DLSS mod. Build as Borderlands3.exe (the mod only activates in an exe
// of that name) next to xinput1_3.dll (the mod), BL3DLSS.ini, nvngx_dlss.dll and the game's two TAA
// pixel shaders dumped by the probe (P_9b05174aefe03f40.dxbc, P_de1182be21b3dfa9.dxbc: the
// publisher's code, keep them out of git).
//
// It reproduces the game's TAA draw: same shader bytecode (so the mod's hash match fires), same
// formats and bindings (t0 depth R32G8X24, t1 colour R11G11B10, t2 velocity RGBA16 UNORM, t3 history,
// RT0 RGBA16F, cb1 = 4096-byte View UB written with Map WRITE_DISCARD), two DrawIndexed(3, 6, 0) per
// frame. Then it checks the output: DLSS should reproduce the flat test colour, and the alpha mask
// should be 1 exactly where the velocity buffer was written.
// Env: HOST_FRAMES (default 120), HOST_W / HOST_H output size (default 2560x1440), HOST_SCALE render
// scale (default 1), HOST_DIAG=1 (send "diag"), HOST_MODE:
//   ps  the game's TAA pixel shaders (DLAA, or upscaling with HOST_SCALE < 1): must be replaced
//   cs  a stand-in compute TAA variant (decodes velocity like the TAA, upscales): must be replaced
//   mb  a stand-in same-size pass that decodes velocity (like motion blur): must NOT be replaced
// HOST_MENU=1: a swap chain gets a final pass (copy of the TAA output); the "menu" command opens the
// mod's menu and the back buffer is saved to host_menu.bmp and checked for the panel.
#include <windows.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <vector>
#include <dxgi.h>

static std::vector<char> ReadFile(const char* p)
{
    std::vector<char> v;
    FILE* f = fopen(p, "rb");
    if (!f)
        return v;
    fseek(f, 0, SEEK_END);
    v.resize(ftell(f));
    fseek(f, 0, SEEK_SET);
    fread(v.data(), 1, v.size(), f);
    fclose(f);
    return v;
}

static int EnvInt(const char* n, int d)
{
    const char* v = getenv(n);
    return v ? atoi(v) : d;
}

static float Half(uint16_t h)
{
    uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023, u;
    u = e == 0 ? (s << 31) : e == 31 ? ((s << 31) | 0x7F800000 | (m << 13)) : ((s << 31) | ((e + 112) << 23) | (m << 13));
    float f;
    memcpy(&f, &u, 4);
    return f;
}

int main()
{
    const UINT OW = EnvInt("HOST_W", 2560), OH = EnvInt("HOST_H", 1440), frames = EnvInt("HOST_FRAMES", 120);
    const char* modeS = getenv("HOST_MODE");
    const char mode = modeS ? modeS[0] : 'p';
    const float scale = mode == 'm' ? 1.0f : (float)atof(getenv("HOST_SCALE") ? getenv("HOST_SCALE") : "1");
    const UINT W = (UINT)(OW * scale + 0.5f), H = (UINT)(OH * scale + 0.5f);
    printf("mode %c: render %ux%u -> output %ux%u\n", mode, W, H, OW, OH);
    if (!LoadLibraryW(L"xinput1_3.dll"))
        return printf("FAIL: xinput1_3.dll (mod) not loaded\n"), 1;
    Sleep(1500); // the mod installs its hooks on its own thread

    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* c = nullptr;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1, got;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &dev, &got, &c)))
        return printf("FAIL: device\n"), 1;

    std::vector<char> ps0 = ReadFile("P_9b05174aefe03f40.dxbc"), ps1 = ReadFile("P_de1182be21b3dfa9.dxbc");
    if (ps0.empty() || ps1.empty())
        return printf("FAIL: TAA shader dumps missing\n"), 1;
    ID3D11PixelShader *taa0, *taa1;
    dev->CreatePixelShader(ps0.data(), ps0.size(), nullptr, &taa0);
    dev->CreatePixelShader(ps1.data(), ps1.size(), nullptr, &taa1);
    // VS with the TAA PS input signature (TEXCOORD0..4 + SV_Position), full-screen triangle.
    const char* vsSrc =
        "struct O{float2 t0:TEXCOORD0; float2 t3:TEXCOORD3; float3 t1:TEXCOORD1; float4 t2:TEXCOORD2; float2 t4:TEXCOORD4; float4 p:SV_Position;};"
        "O main(uint i:SV_VertexID){O o; float2 u=float2((i<<1)&2,i&2); o.t0=u; o.t3=0; o.t1=1; o.t2=0; o.t4=0;"
        "o.p=float4(u*float2(2,-2)+float2(-1,1),0,1); return o;}";
    ID3DBlob *vb, *err;
    if (FAILED(D3DCompile(vsSrc, strlen(vsSrc), 0, 0, 0, "main", "vs_5_0", 0, 0, &vb, &err)))
        return printf("FAIL: vs %s\n", (char*)err->GetBufferPointer()), 1;
    ID3D11VertexShader* vs;
    dev->CreateVertexShader(vb->GetBufferPointer(), vb->GetBufferSize(), nullptr, &vs);
    // Stand-ins that decode velocity with the TAA's constants (4.008016, -2.003978): a compute TAA
    // variant writing red, and a "motion blur" pixel pass writing green.
    const char* fakeSrc =
        "Texture2D<float> D:register(t0); Texture2D<float4> C:register(t1); Texture2D<float4> V:register(t2);"
        "cbuffer View:register(b1){float4 Vw[141];};"
        "float2 dec(uint2 p){return V.Load(int3(p,0)).xy*asfloat(0x408041AB)+asfloat(0xC000412B);}"
        "RWTexture2D<float4> O:register(u0);"
        "[numthreads(8,8,1)] void cs(uint2 i:SV_DispatchThreadID){O[i]=float4(1,saturate(dec(i).x+D.Load(int3(i,0))+Vw[139].x)*1e-6,C.Load(int3(i,0)).x*1e-6,1);}"
        "float4 ps(float4 p:SV_Position):SV_Target{uint2 i=uint2(p.xy); return float4(saturate(dec(i).x+D.Load(int3(i,0))+Vw[139].x)*1e-6,1,C.Load(int3(i,0)).x*1e-6,1);}";
    ID3DBlob *fcb = nullptr, *fpb = nullptr;
    if (FAILED(D3DCompile(fakeSrc, strlen(fakeSrc), 0, 0, 0, "cs", "cs_5_0", 0, 0, &fcb, &err)) ||
        FAILED(D3DCompile(fakeSrc, strlen(fakeSrc), 0, 0, 0, "ps", "ps_5_0", 0, 0, &fpb, &err)))
        return printf("FAIL: fake shaders %s\n", (char*)err->GetBufferPointer()), 1;
    ID3D11ComputeShader* fakeCs;
    ID3D11PixelShader* fakePs;
    dev->CreateComputeShader(fcb->GetBufferPointer(), fcb->GetBufferSize(), nullptr, &fakeCs);
    dev->CreatePixelShader(fpb->GetBufferPointer(), fpb->GetBufferSize(), nullptr, &fakePs);
    UINT idx[12] = {0, 0, 0, 0, 0, 0, 0, 1, 2, 0, 0, 0};
    D3D11_BUFFER_DESC ibd = {sizeof(idx), D3D11_USAGE_DEFAULT, D3D11_BIND_INDEX_BUFFER, 0, 0, 0};
    D3D11_SUBRESOURCE_DATA isd = {idx};
    ID3D11Buffer* ib;
    dev->CreateBuffer(&ibd, &isd, &ib);

    auto tex = [&](DXGI_FORMAT f, UINT bind, ID3D11Texture2D** t, UINT tw = 0, UINT th = 0) {
        D3D11_TEXTURE2D_DESC d = {tw ? tw : W, th ? th : H, 1, 1, f, {1, 0}, D3D11_USAGE_DEFAULT, bind, 0, 0};
        return dev->CreateTexture2D(&d, nullptr, t);
    };
    const UINT RS = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D *tDepth, *tColor, *tVel, *tHist, *tOut;
    tex(DXGI_FORMAT_R32G8X24_TYPELESS, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, &tDepth);
    tex(DXGI_FORMAT_R11G11B10_FLOAT, RS, &tColor);
    tex(DXGI_FORMAT_R16G16B16A16_UNORM, RS, &tVel);
    tex(DXGI_FORMAT_R16G16B16A16_FLOAT, RS, &tHist, OW, OH);
    tex(DXGI_FORMAT_R16G16B16A16_FLOAT, RS | D3D11_BIND_UNORDERED_ACCESS, &tOut, OW, OH);
    D3D11_DEPTH_STENCIL_VIEW_DESC dsd = {DXGI_FORMAT_D32_FLOAT_S8X24_UINT, D3D11_DSV_DIMENSION_TEXTURE2D};
    ID3D11DepthStencilView* dsv;
    dev->CreateDepthStencilView(tDepth, &dsd, &dsv);
    D3D11_SHADER_RESOURCE_VIEW_DESC sdd = {DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, D3D11_SRV_DIMENSION_TEXTURE2D};
    sdd.Texture2D.MipLevels = 1;
    ID3D11ShaderResourceView *sDepth, *sColor, *sVel, *sHist;
    dev->CreateShaderResourceView(tDepth, &sdd, &sDepth);
    dev->CreateShaderResourceView(tColor, nullptr, &sColor);
    dev->CreateShaderResourceView(tVel, nullptr, &sVel);
    dev->CreateShaderResourceView(tHist, nullptr, &sHist);
    ID3D11RenderTargetView *rColor, *rVel, *rOut;
    dev->CreateRenderTargetView(tColor, nullptr, &rColor);
    dev->CreateRenderTargetView(tVel, nullptr, &rVel);
    dev->CreateRenderTargetView(tOut, nullptr, &rOut);
    ID3D11UnorderedAccessView* uOut;
    dev->CreateUnorderedAccessView(tOut, nullptr, &uOut);

    // Two pooled View UBs (the game alternates buffers), 4096 bytes, dynamic.
    ID3D11Buffer* ub[2];
    D3D11_BUFFER_DESC ubd = {4096, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
    dev->CreateBuffer(&ubd, nullptr, &ub[0]);
    dev->CreateBuffer(&ubd, nullptr, &ub[1]);

    static const float halton[8][2] = {{0.5f, 0.333f}, {0.25f, 0.667f}, {0.75f, 0.111f}, {0.125f, 0.444f},
                                       {0.625f, 0.778f}, {0.375f, 0.222f}, {0.875f, 0.556f}, {0.0625f, 0.889f}};
    const float testColor[4] = {0.18f, 0.36f, 0.72f, 0};
    D3D11_VIEWPORT vp = {0, 0, (float)OW, (float)OH, 0, 1};
    // Left half: velocity written (moving object, small motion); right half: 0 = camera motion.
    D3D11_RECT left = {0, 0, (LONG)W / 2, (LONG)H};
    // Swap chain + final pass (HOST_MENU)
    const bool menu = EnvInt("HOST_MENU", 0) != 0;
    IDXGISwapChain* sc = nullptr;
    ID3D11RenderTargetView* rBB = nullptr;
    ID3D11Texture2D* bb = nullptr;
    ID3D11PixelShader* copyPs = nullptr;
    ID3D11ShaderResourceView* sOut = nullptr;
    if (menu)
    {
        WNDCLASSW wc = {0, DefWindowProcW, 0, 0, GetModuleHandleW(nullptr), 0, 0, 0, 0, L"bl3host"};
        RegisterClassW(&wc);
        HWND hw = CreateWindowW(L"bl3host", L"host", WS_OVERLAPPEDWINDOW, 0, 0, OW, OH, 0, 0, wc.hInstance, 0);
        IDXGIDevice* dd;
        IDXGIAdapter* ad;
        IDXGIFactory* fac;
        dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dd);
        dd->GetAdapter(&ad);
        ad->GetParent(__uuidof(IDXGIFactory), (void**)&fac);
        DXGI_SWAP_CHAIN_DESC scd = {};
        scd.BufferDesc = {OW, OH, {60, 1}, DXGI_FORMAT_R8G8B8A8_UNORM};
        scd.SampleDesc = {1, 0};
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scd.BufferCount = 1;
        scd.OutputWindow = hw;
        scd.Windowed = TRUE;
        scd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        if (FAILED(fac->CreateSwapChain(dev, &scd, &sc)))
            return printf("FAIL: swap chain\n"), 1;
        sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb);
        dev->CreateRenderTargetView(bb, nullptr, &rBB);
        const char* cp = "Texture2D T:register(t0); float4 main(float4 p:SV_Position):SV_Target{return float4(saturate(T.Load(int3(p.xy,0)).rgb),1);}";
        ID3DBlob* pb;
        D3DCompile(cp, strlen(cp), 0, 0, 0, "main", "ps_5_0", 0, 0, &pb, &err);
        dev->CreatePixelShader(pb->GetBufferPointer(), pb->GetBufferSize(), nullptr, &copyPs);
        dev->CreateShaderResourceView(tOut, nullptr, &sOut);
    }
    ID3D11DeviceContext1* c1;
    c->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&c1);

    if (EnvInt("HOST_DIAG", 1))
        CreateDirectoryW(L"BL3DLSS", nullptr);
    for (UINT f = 0; f < frames; f++)
    {
        if (f == frames / 2 && EnvInt("HOST_DIAG", 1))
        {
            FILE* cf = fopen("BL3DLSS\\command.txt", "w");
            fputs("diag\n", cf);
            fclose(cf);
            Sleep(400);
        }
        c->ClearRenderTargetView(rColor, testColor);
        float vel0[4] = {0, 0, 0, 0};
        c->ClearRenderTargetView(rVel, vel0);
        float velMoving[4] = {0.5f + 0.01f * 0.2495f, 0.49999f, 0, 0}; // +0.01 NDC in x
        c1->ClearView(rVel, velMoving, &left, 1);
        c->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.01f, 0);
        // View UB: sizes (c139), jitter (c135), ClipToPrevClip (c127..130, slight camera pan), weapon copy.
        ID3D11Buffer* b = ub[f & 1];
        D3D11_MAPPED_SUBRESOURCE m;
        c->Map(b, 0, D3D11_MAP_WRITE_DISCARD, 0, &m);
        float* V = (float*)m.pData;
        memset(V, 0, 4096);
        float jx = (halton[f % 8][0] - 0.5f) * 2.0f / W, jy = -(halton[f % 8][1] - 0.5f) * 2.0f / H;
        float* r = V + 135 * 4;
        r[0] = jx, r[1] = jy, r[2] = (halton[(f + 7) % 8][0] - 0.5f) * 2.0f / W, r[3] = 0;
        r = V + 139 * 4;
        r[0] = (float)W, r[1] = (float)H, r[2] = 1.0f / W, r[3] = 1.0f / H;
        memcpy(V + 140 * 4, r, 16);
        for (int k = 0; k < 8; k += 4) // identity in .xyw, plus a 0.005 NDC pan in x
        {
            float* M = V + (127 + k) * 4;
            M[0] = 1, M[4 + 1] = 1, M[8 + 2] = 1, M[12 + 3] = 1, M[12 + 0] = 0.005f;
        }
        c->Unmap(b, 0);

        ID3D11ShaderResourceView* srv[4] = {sDepth, sColor, sVel, sHist};
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        c->IASetIndexBuffer(ib, DXGI_FORMAT_R32_UINT, 0);
        c->IASetInputLayout(nullptr);
        c->VSSetShader(vs, nullptr, 0);
        c->RSSetViewports(1, &vp);
        c->OMSetRenderTargets(1, &rOut, nullptr);
        c->PSSetShaderResources(0, 4, srv);
        ID3D11Buffer* cbs[2] = {ub[f & 1], ub[f & 1]}; // b0 is the TAA params in the game; any buffer here
        c->PSSetConstantBuffers(0, 2, cbs);
        ID3D11ShaderResourceView* nul[4] = {};
        if (mode == 'c')
        {
            c->OMSetRenderTargets(0, nullptr, nullptr);
            c->CSSetShaderResources(0, 4, srv);
            c->CSSetConstantBuffers(0, 2, cbs);
            c->CSSetUnorderedAccessViews(0, 1, &uOut, nullptr);
            c->CSSetShader(fakeCs, nullptr, 0);
            c->Dispatch((OW + 7) / 8, (OH + 7) / 8, 1);
            ID3D11UnorderedAccessView* nu = nullptr;
            c->CSSetUnorderedAccessViews(0, 1, &nu, nullptr);
            c->CSSetShaderResources(0, 4, nul);
        }
        else if (mode == 'm')
        {
            c->PSSetShader(fakePs, nullptr, 0);
            c->Draw(3, 0);
        }
        else
        {
            c->PSSetShader(taa0, nullptr, 0);
            c->DrawIndexed(3, 6, 0);
            c->PSSetShader(taa1, nullptr, 0);
            c->DrawIndexed(3, 6, 0);
        }
        c->PSSetShaderResources(0, 4, nul);
        c->CopyResource(tHist, tOut);
        if (menu)
        {
            if (f == frames / 3)
            {
                FILE* cf = fopen("BL3DLSS\\command.txt", "w");
                fputs(EnvInt("HOST_PIN", 0) ? "pin\n" : "menu\n", cf);
                fclose(cf);
                Sleep(300);
            }
            ID3D11RenderTargetView* nrt = nullptr;
            c->OMSetRenderTargets(1, &nrt, nullptr);
            c->OMSetRenderTargets(1, &rBB, nullptr); // final pass into the back buffer
            c->PSSetShader(copyPs, nullptr, 0);
            c->PSSetShaderResources(0, 1, &sOut);
            c->Draw(3, 0);
            ID3D11ShaderResourceView* n1 = nullptr;
            c->PSSetShaderResources(0, 1, &n1);
            if (f == frames - 1)
                break; // read the back buffer before presenting
            sc->Present(0, 0);
        }
        c->Flush();
        Sleep(5);
    }

    if (menu)
    {
        D3D11_TEXTURE2D_DESC bd;
        bb->GetDesc(&bd);
        bd.Usage = D3D11_USAGE_STAGING, bd.BindFlags = 0, bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ, bd.MiscFlags = 0;
        ID3D11Texture2D* st;
        dev->CreateTexture2D(&bd, nullptr, &st);
        c->CopyResource(st, bb);
        D3D11_MAPPED_SUBRESOURCE m;
        c->Map(st, 0, D3D11_MAP_READ, 0, &m);
        // BMP of the top-left 800x420 (the panel)
        const UINT bw = 800, bh = 420;
        FILE* bf = fopen("host_menu.bmp", "wb");
        uint32_t size = 54 + bw * bh * 3;
        uint8_t hd[54] = {'B', 'M'};
        memcpy(hd + 2, &size, 4);
        uint32_t v = 54;
        memcpy(hd + 10, &v, 4);
        v = 40;
        memcpy(hd + 14, &v, 4);
        memcpy(hd + 18, &bw, 4);
        int32_t nh = -(int32_t)bh;
        memcpy(hd + 22, &nh, 4);
        hd[26] = 1, hd[28] = 24;
        fwrite(hd, 1, 54, bf);
        for (UINT y = 0; y < bh; y++)
            for (UINT x = 0; x < bw; x++)
            {
                const uint8_t* q = (const uint8_t*)m.pData + y * m.RowPitch + x * 4;
                uint8_t px3[3] = {q[2], q[1], q[0]};
                fwrite(px3, 1, 3, bf);
            }
        fclose(bf);
        const uint8_t* border = (const uint8_t*)m.pData + 49 * m.RowPitch + 49 * 4;  // 2 px border
        const bool pin = EnvInt("HOST_PIN", 0) != 0; // compact 2-row status panel
        const uint8_t* inside = (const uint8_t*)m.pData + (pin ? 114 : 300) * m.RowPitch + (pin ? 300 : 700) * 4;
        const uint8_t* below = (const uint8_t*)m.pData + 200 * m.RowPitch + 300 * 4;
        printf("menu: border %u %u %u, inside %u %u %u\n", border[0], border[1], border[2], inside[0], inside[1], inside[2]);
        bool okm = border[2] > 120 && border[0] < 90 && inside[0] < 20 && inside[2] < 25 && (!pin || below[2] > 100);
        c->Unmap(st, 0);
        printf(okm ? "PASS menu drawn\n" : "FAIL menu not found in the back buffer\n");
        if (!okm)
            return 3;
        // The game resizes its swap chain on settings changes: no reference to the back buffer may remain.
        c->ClearState();
        rBB->Release(), bb->Release();
        c->Flush();
        HRESULT rh = sc->ResizeBuffers(1, OW / 2, OH / 2, DXGI_FORMAT_R8G8B8A8_UNORM, 0);
        printf("ResizeBuffers -> %08lX\n", (unsigned long)rh);
        if (FAILED(rh))
            return printf("FAIL: back buffer still referenced\n"), 4;
    }
    // Check the output.
    D3D11_TEXTURE2D_DESC sd;
    tOut->GetDesc(&sd);
    sd.Usage = D3D11_USAGE_STAGING, sd.BindFlags = 0, sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* st;
    dev->CreateTexture2D(&sd, nullptr, &st);
    c->CopyResource(st, tOut);
    D3D11_MAPPED_SUBRESOURCE m;
    c->Map(st, 0, D3D11_MAP_READ, 0, &m);
    auto px = [&](UINT x, UINT y, float* o) {
        const uint16_t* p = (const uint16_t*)((const uint8_t*)m.pData + (size_t)y * m.RowPitch + x * 8);
        for (int i = 0; i < 4; i++)
            o[i] = Half(p[i]);
    };
    float a[4], b2[4];
    px(OW / 4, OH / 2, a);
    px(3 * OW / 4, OH / 2, b2);
    c->Unmap(st, 0);
    printf("left (velocity written): %.3f %.3f %.3f a=%.0f | right (camera): %.3f %.3f %.3f a=%.0f | expected rgb %.2f %.2f %.2f\n",
           a[0], a[1], a[2], a[3], b2[0], b2[1], b2[2], b2[3], testColor[0], testColor[1], testColor[2]);
    if (mode == 'm')
    {
        bool okm = a[1] > 0.99f && b2[1] > 0.99f && a[0] < 0.01f;
        printf(okm ? "PASS (pass not replaced)\n" : "FAIL: same-size velocity pass was replaced\n");
        return okm ? 0 : 2;
    }
    bool ok = fabsf(a[0] - testColor[0]) < 0.03f && fabsf(a[2] - testColor[2]) < 0.06f && a[3] == 1.0f &&
              fabsf(b2[1] - testColor[1]) < 0.04f && b2[3] == 0.0f;
    printf(ok ? "PASS\n" : "CHECK OUTPUT (see BL3DLSS\\BL3DLSS.log)\n");
    return ok ? 0 : 2;
}
