#define NOMINMAX
#include <Windows.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <d3dcompiler.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include "MinHook.h"
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3dcompiler.lib")

static const char* kShader = R"(
cbuffer C : register(b0) { float Keep; float ClearZ; uint Reset; uint Mode; uint Samples; };
Texture2D<float4> Before : register(t0);
Texture2D<float4> After  : register(t1);
Texture2DMS<float> Depth : register(t2);
Texture2D<float4> Hist   : register(t3);

float4 vs(uint i : SV_VertexID) : SV_Position {
    return float4(float2((i << 1) & 2, i & 2) * float2(2, -2) + float2(-1, 1), 0, 1);
}

uint Count(uint2 p) {
    uint n = 0;
    [loop] for (uint s = 0; s < Samples; ++s)
        if (Depth.Load(p, s) != ClearZ) ++n;
    return n;
}

float4 psHist(float4 pos : SV_Position) : SV_Target {
    uint2 p = uint2(pos.xy);
    uint n = Count(p);
    float cov = (float)n / Samples;
    float4 c = 0;
    if (n != 0) {
        float3 a = max(After.Load(int3(p, 0)).rgb - Before.Load(int3(p, 0)).rgb * (1 - cov), 0) / cov;
        c = float4(a / (1 + max(a.r, max(a.g, a.b))) * cov, cov);
    }
    float4 h = c;
    if (Reset == 0) h = Hist.Load(int3(p, 0));
    float4 t = lerp(c, h, Keep);
    if (n == 0 && t.a < 0.004) t = 0;
    return t;
}

float4 psOut(float4 pos : SV_Position) : SV_Target {
    uint2 p = uint2(pos.xy);
    uint n = Count(p);
    if (Mode == 0) {
        float m = 0.6 * n / Samples;
        return float4(m, 0, 0, m);
    }
    float4 t = Hist.Load(int3(p, 0));
    if (n == 0 && t.a == 0) return 0;
    if (Mode == 2) { float g = saturate(t.a * 2); return float4(0, g, 0, g); }
    if (n != 0 && t.a < 0.0001) return float4(After.Load(int3(p, 0)).rgb, 1);
    float3 a = t.rgb / t.a;
    a /= max(1 - max(a.r, max(a.g, a.b)), 0.0001);
    float alpha = max(t.a, (float)n / Samples);
    if (n == 0) return float4(a * alpha, alpha);
    return float4(a * alpha + Before.Load(int3(p, 0)).rgb * (1 - alpha), 1);
}
)";

using Ctx = ID3D11DeviceContext;
using Present_t = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1_t = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
using DrawIdx_t = void(STDMETHODCALLTYPE*)(Ctx*, UINT, UINT, INT);
using Draw_t = void(STDMETHODCALLTYPE*)(Ctx*, UINT, UINT);
using DrawIdxInst_t = void(STDMETHODCALLTYPE*)(Ctx*, UINT, UINT, UINT, INT, UINT);
using DrawInst_t = void(STDMETHODCALLTYPE*)(Ctx*, UINT, UINT, UINT, UINT);
using OMSet_t = void(STDMETHODCALLTYPE*)(Ctx*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
using OMSetUAV_t = void(STDMETHODCALLTYPE*)(Ctx*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*,
    UINT, UINT, ID3D11UnorderedAccessView* const*, const UINT*);
using ClearDSV_t = void(STDMETHODCALLTYPE*)(Ctx*, ID3D11DepthStencilView*, UINT, FLOAT, UINT8);

static Present_t oPresent; static Present1_t oPresent1;
static DrawIdx_t oDrawIdx; static Draw_t oDraw;
static DrawIdxInst_t oDrawIdxInst; static DrawInst_t oDrawInst;
static OMSet_t oOMSet; static OMSetUAV_t oOMSetUAV;
static ClearDSV_t oClearDSV;

static int g_layer = 0, g_target = -1, g_mode = 1;
static float g_keep = 0.8f, g_tau = 0.025f, g_clearZ = 1.0f;
static bool g_done = false, g_reset = true, g_waiting = false;

static ID3D11Resource* g_armDepth = nullptr;
static Ctx* g_ctx = nullptr;
static ID3D11RenderTargetView* g_rtv = nullptr;
static ID3D11DepthStencilView* g_dsv = nullptr;

struct Gpu {
    ID3D11VertexShader* vs;
    ID3D11PixelShader* psHist, * psOut;
    ID3D11Buffer* cb;
    ID3D11BlendState* blend;
    ID3DDeviceContextState* state;
    ID3D11Texture2D* before, * after, * depth, * hist[2];
    ID3D11ShaderResourceView* beforeSrv, * afterSrv, * depthSrv, * histSrv[2];
    ID3D11RenderTargetView* histRtv[2];
    ID3D11Device* dev;
    UINT w, h, samples, cur;
    DXGI_FORMAT colorRes, colorView, depthRes;
} g{};

template <class T>
static void Release(T*& p)
{
    if (p) { p->Release(); p = nullptr; }
}

static ID3D11Resource* Res(ID3D11View* v)
{
    if (!v) return nullptr;
    ID3D11Resource* r = nullptr;
    v->GetResource(&r);
    r->Release();
    return r;
}

static void ReleaseGpu()
{
    Release(g.vs); Release(g.psHist); Release(g.psOut); Release(g.cb);
    Release(g.blend); Release(g.state);
    Release(g.before); Release(g.after); Release(g.depth);
    Release(g.beforeSrv); Release(g.afterSrv); Release(g.depthSrv);
    for (int i = 0; i < 2; ++i) {
        Release(g.hist[i]); Release(g.histSrv[i]); Release(g.histRtv[i]);
    }
    g = Gpu{};
}

static ID3DBlob* Compile(const char* entry, const char* target)
{
    ID3DBlob* code = nullptr, * err = nullptr;
    if (FAILED(D3DCompile(kShader, strlen(kShader), nullptr, nullptr, nullptr, entry, target,
        D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err)) && err)
        OutputDebugStringA((const char*)err->GetBufferPointer());
    if (err) err->Release();
    return code;
}

static bool CreateShaders(ID3D11Device* dev)
{
    ID3DBlob* v = Compile("vs", "vs_5_0"), * h = Compile("psHist", "ps_5_0"), * o = Compile("psOut", "ps_5_0");
    const bool ok = v && h && o
        && SUCCEEDED(dev->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &g.vs))
        && SUCCEEDED(dev->CreatePixelShader(h->GetBufferPointer(), h->GetBufferSize(), nullptr, &g.psHist))
        && SUCCEEDED(dev->CreatePixelShader(o->GetBufferPointer(), o->GetBufferSize(), nullptr, &g.psOut));
    Release(v); Release(h); Release(o);
    return ok;
}

static bool Prepare(ID3D11RenderTargetView* rtv, ID3D11DepthStencilView* dsv)
{
    D3D11_RENDER_TARGET_VIEW_DESC rv{};
    D3D11_DEPTH_STENCIL_VIEW_DESC dv{};
    rtv->GetDesc(&rv);
    dsv->GetDesc(&dv);
    if (rv.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2DMS) return false;
    if (dv.ViewDimension != D3D11_DSV_DIMENSION_TEXTURE2DMS) return false;

    D3D11_TEXTURE2D_DESC c{}, d{};
    static_cast<ID3D11Texture2D*>(Res(rtv))->GetDesc(&c);
    static_cast<ID3D11Texture2D*>(Res(dsv))->GetDesc(&d);
    if (c.Width != d.Width || c.Height != d.Height || c.SampleDesc.Count != d.SampleDesc.Count) return false;

    ID3D11Device* dev = nullptr;
    rtv->GetDevice(&dev);
    dev->Release();
    if (g.dev == dev && g.w == c.Width && g.h == c.Height && g.samples == c.SampleDesc.Count
        && g.colorRes == c.Format && g.colorView == rv.Format && g.depthRes == d.Format) return true;

    ReleaseGpu();

    char info[128];
    snprintf(info, sizeof(info), "[ArmBlur] color=%d view=%d depth=%d samples=%u %ux%u\n",
        (int)c.Format, (int)rv.Format, (int)d.Format, c.SampleDesc.Count, c.Width, c.Height);
    OutputDebugStringA(info);

    DXGI_FORMAT typeless, srv;
    switch (d.Format) {
    case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_D32_FLOAT:
        typeless = DXGI_FORMAT_R32_TYPELESS; srv = DXGI_FORMAT_R32_FLOAT; break;
    case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_D24_UNORM_S8_UINT:
        typeless = DXGI_FORMAT_R24G8_TYPELESS; srv = DXGI_FORMAT_R24_UNORM_X8_TYPELESS; break;
    case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        typeless = DXGI_FORMAT_R32G8X24_TYPELESS; srv = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS; break;
    default: return false;
    }

    if (!CreateShaders(dev)) return false;

    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = 32;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(dev->CreateBuffer(&bd, nullptr, &g.cb))) return false;

    D3D11_BLEND_DESC bl{};
    D3D11_RENDER_TARGET_BLEND_DESC& rt = bl.RenderTarget[0];
    rt.BlendEnable = TRUE;
    rt.SrcBlend = D3D11_BLEND_ONE;
    rt.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    rt.BlendOp = D3D11_BLEND_OP_ADD;
    rt.SrcBlendAlpha = D3D11_BLEND_ZERO;
    rt.DestBlendAlpha = D3D11_BLEND_ONE;
    rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
    rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(dev->CreateBlendState(&bl, &g.blend))) return false;

    ID3D11Device1* dev1 = nullptr;
    if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&dev1)))) return false;
    const D3D_FEATURE_LEVEL level = dev->GetFeatureLevel();
    const UINT flags = (dev->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED)
        ? D3D11_1_CREATE_DEVICE_CONTEXT_STATE_SINGLETHREADED : 0;
    const HRESULT hr = dev1->CreateDeviceContextState(flags, &level, 1, D3D11_SDK_VERSION,
        __uuidof(ID3D11Device), nullptr, &g.state);
    dev1->Release();
    if (FAILED(hr)) return false;

    D3D11_TEXTURE2D_DESC td = c;
    td.SampleDesc = { 1, 0 };
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    td.CPUAccessFlags = 0;
    td.MiscFlags = 0;
    D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = rv.Format;
    sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D.MipLevels = 1;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &g.before))
        || FAILED(dev->CreateTexture2D(&td, nullptr, &g.after))
        || FAILED(dev->CreateShaderResourceView(g.before, &sv, &g.beforeSrv))
        || FAILED(dev->CreateShaderResourceView(g.after, &sv, &g.afterSrv))) return false;

    D3D11_TEXTURE2D_DESC dd = d;
    dd.Format = typeless;
    dd.Usage = D3D11_USAGE_DEFAULT;
    dd.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    dd.MiscFlags = 0;
    D3D11_SHADER_RESOURCE_VIEW_DESC ds{};
    ds.Format = srv;
    ds.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
    if (FAILED(dev->CreateTexture2D(&dd, nullptr, &g.depth))
        || FAILED(dev->CreateShaderResourceView(g.depth, &ds, &g.depthSrv))) return false;

    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    for (int i = 0; i < 2; ++i)
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &g.hist[i]))
            || FAILED(dev->CreateShaderResourceView(g.hist[i], nullptr, &g.histSrv[i]))
            || FAILED(dev->CreateRenderTargetView(g.hist[i], nullptr, &g.histRtv[i]))) return false;

    g.dev = dev;
    g.w = c.Width; g.h = c.Height; g.samples = c.SampleDesc.Count;
    g.colorRes = c.Format; g.colorView = rv.Format; g.depthRes = d.Format;
    g_reset = true;
    return true;
}

static void Step(const char* s)
{
    static int n = 0;
    if (n < 100) { ++n; OutputDebugStringA(s); }
}

static void Flush()
{
    static bool busy = false;
    if (!g_rtv || busy) return;
    busy = true;
    Ctx* ctx = g_ctx;

    // 保存
    ID3D11RenderTargetView* rt[8]{};
    ID3D11DepthStencilView* ds = nullptr;
    ID3D11UnorderedAccessView* uav[8]{};
    ctx->OMGetRenderTargets(8, rt, &ds);
    UINT n = 8;
    while (n && !rt[n - 1]) --n;
    if (n < 8) ctx->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, n, 8 - n, uav);
    bool hasUav = false;
    for (auto u : uav) if (u) hasUav = true;

    ID3D11BlendState* blend = nullptr; FLOAT factor[4]; UINT mask;
    ctx->OMGetBlendState(&blend, factor, &mask);
    ID3D11RasterizerState* rs = nullptr;
    ctx->RSGetState(&rs);
    UINT nvp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_VIEWPORT oldVp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    ctx->RSGetViewports(&nvp, oldVp);
    D3D11_PRIMITIVE_TOPOLOGY topo;
    ctx->IAGetPrimitiveTopology(&topo);
    ID3D11VertexShader* vs = nullptr; ID3D11HullShader* hs = nullptr;
    ID3D11DomainShader* dms = nullptr; ID3D11GeometryShader* gs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ctx->VSGetShader(&vs, nullptr, nullptr);
    ctx->HSGetShader(&hs, nullptr, nullptr);
    ctx->DSGetShader(&dms, nullptr, nullptr);
    ctx->GSGetShader(&gs, nullptr, nullptr);
    ctx->PSGetShader(&ps, nullptr, nullptr);
    ID3D11Buffer* cb = nullptr;
    ctx->PSGetConstantBuffers(0, 1, &cb);
    ID3D11ShaderResourceView* oldSrv[4]{};
    ctx->PSGetShaderResources(0, 4, oldSrv);

    // 合成
    oOMSet(ctx, 0, nullptr, nullptr);
    ctx->ResolveSubresource(g.after, 0, Res(g_rtv), 0, g.colorView);
    ctx->CopyResource(g.depth, Res(g_dsv));

    struct { float keep, clearZ; UINT reset, mode, samples, pad[3]; } c{
        g_keep, g_clearZ, g_reset ? 1u : 0u, (UINT)g_mode, g.samples, {} };
    g_reset = false;
    ctx->UpdateSubresource(g.cb, 0, nullptr, &c, 0, 0);

    const D3D11_VIEWPORT vp{ 0, 0, (float)g.w, (float)g.h, 0, 1 };
    const UINT prev = g.cur, next = g.cur ^ 1;
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->RSSetState(nullptr);
    ctx->RSSetViewports(1, &vp);
    ctx->VSSetShader(g.vs, nullptr, 0);
    ctx->HSSetShader(nullptr, nullptr, 0);
    ctx->DSSetShader(nullptr, nullptr, 0);
    ctx->GSSetShader(nullptr, nullptr, 0);
    ctx->PSSetConstantBuffers(0, 1, &g.cb);

    ID3D11ShaderResourceView* srv[4]{ g.beforeSrv, g.afterSrv, g.depthSrv, g.histSrv[prev] };
    oOMSet(ctx, 1, &g.histRtv[next], nullptr);
    ctx->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    ctx->PSSetShaderResources(0, 4, srv);
    ctx->PSSetShader(g.psHist, nullptr, 0);
    oDraw(ctx, 3, 0);

    srv[3] = g.histSrv[next];
    oOMSet(ctx, 1, &g_rtv, nullptr);
    ctx->OMSetBlendState(g.blend, nullptr, 0xffffffff);
    ctx->PSSetShaderResources(0, 4, srv);
    ctx->PSSetShader(g.psOut, nullptr, 0);
    oDraw(ctx, 3, 0);
    g.cur = next;

    // 復元
    ID3D11ShaderResourceView* none[4]{};
    ctx->PSSetShaderResources(0, 4, none);
    if (hasUav) {
        const UINT keep[8]{ ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u };
        oOMSetUAV(ctx, n, rt, ds, n, 8 - n, uav, keep);
    }
    else oOMSet(ctx, n, rt, ds);
    ctx->OMSetBlendState(blend, factor, mask);
    ctx->RSSetState(rs);
    ctx->RSSetViewports(nvp, oldVp);
    ctx->IASetPrimitiveTopology(topo);
    ctx->VSSetShader(vs, nullptr, 0);
    ctx->HSSetShader(hs, nullptr, 0);
    ctx->DSSetShader(dms, nullptr, 0);
    ctx->GSSetShader(gs, nullptr, 0);
    ctx->PSSetShader(ps, nullptr, 0);
    ctx->PSSetConstantBuffers(0, 1, &cb);
    ctx->PSSetShaderResources(0, 4, oldSrv);

    for (auto& p : rt) Release(p);
    for (auto& p : uav) Release(p);
    for (auto& p : oldSrv) Release(p);
    Release(ds); Release(blend); Release(rs); Release(cb);
    Release(vs); Release(hs); Release(dms); Release(gs); Release(ps);
    Release(g_rtv);
    Release(g_dsv);
    busy = false;
}

static void BeforeDraw(Ctx* ctx)
{
    if (!g_waiting || ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return;
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11DepthStencilView* dsv = nullptr;
    ctx->OMGetRenderTargets(1, &rtv, &dsv);
    if (rtv && dsv && Res(dsv) == g_armDepth) {
        g_waiting = false;
        Step("[ArmBlur] 1 prepare\n");
        if (Prepare(rtv, dsv)) {
            Step("[ArmBlur] 2 resolve\n");
            ctx->ResolveSubresource(g.before, 0, Res(rtv), 0, g.colorView);
            Step("[ArmBlur] 3 captured\n");
            g_ctx = ctx;
            g_rtv = rtv;
            g_dsv = dsv;
            g_done = true;
            return;
        }
    }
    Release(rtv);
    Release(dsv);
}

static void STDMETHODCALLTYPE hkDrawIdx(Ctx* c, UINT a, UINT b, INT d)
{
    BeforeDraw(c);
    oDrawIdx(c, a, b, d);
}

static void STDMETHODCALLTYPE hkDraw(Ctx* c, UINT a, UINT b)
{
    BeforeDraw(c);
    oDraw(c, a, b);
}

static void STDMETHODCALLTYPE hkDrawIdxInst(Ctx* c, UINT a, UINT b, UINT d, INT e, UINT f)
{
    BeforeDraw(c);
    oDrawIdxInst(c, a, b, d, e, f);
}

static void STDMETHODCALLTYPE hkDrawInst(Ctx* c, UINT a, UINT b, UINT d, UINT e)
{
    BeforeDraw(c);
    oDrawInst(c, a, b, d, e);
}

static void OnTargets(Ctx* ctx, UINT n, ID3D11RenderTargetView* const* rt, ID3D11DepthStencilView* ds)
{
    if (!g_rtv || ctx != g_ctx) return;
    ID3D11RenderTargetView* first = (n && rt) ? rt[0] : nullptr;
    if (Res(first) != Res(g_rtv) || Res(ds) != Res(g_dsv)) Flush();
}

static void STDMETHODCALLTYPE hkOMSet(Ctx* c, UINT n, ID3D11RenderTargetView* const* rt, ID3D11DepthStencilView* ds)
{
    OnTargets(c, n, rt, ds);
    oOMSet(c, n, rt, ds);
}

static void STDMETHODCALLTYPE hkOMSetUAV(Ctx* c, UINT n, ID3D11RenderTargetView* const* rt, ID3D11DepthStencilView* ds,
    UINT start, UINT count, ID3D11UnorderedAccessView* const* uav, const UINT* init)
{
    if (n != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) OnTargets(c, n, rt, ds);
    oOMSetUAV(c, n, rt, ds, start, count, uav, init);
}

static void STDMETHODCALLTYPE hkClearDSV(Ctx* c, ID3D11DepthStencilView* dsv, UINT flags, FLOAT depth, UINT8 stencil)
{
    if (dsv && (flags & D3D11_CLEAR_DEPTH) && c->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE) {
        ID3D11Resource* res = Res(dsv);
        if (g_dsv && res == Res(g_dsv)) Flush();
        D3D11_DEPTH_STENCIL_VIEW_DESC d{};
        dsv->GetDesc(&d);
        if (d.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DMS && ++g_layer == g_target && !g_done) {
            g_armDepth = res;
            g_clearZ = depth;
            g_waiting = true;
        }
    }
    oClearDSV(c, dsv, flags, depth, stencil);
}

static bool Edge(int vk, bool& prev)
{
    const bool now = (GetAsyncKeyState(vk) & 0x8000) != 0;
    const bool hit = now && !prev;
    prev = now;
    return hit;
}

static void OnFrame()
{
    Flush();

    static bool pUp = false, pDown = false, pLeft = false, pRight = false;
    static bool p0 = false, p1 = false, p2 = false, p3 = false;
    static LARGE_INTEGER last{}, freq{};
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    else g_keep = std::exp(-(float(now.QuadPart - last.QuadPart) / float(freq.QuadPart)) / g_tau);
    last = now;

    const bool up = Edge(VK_UP, pUp), down = Edge(VK_DOWN, pDown);
    const bool left = Edge(VK_LEFT, pLeft), right = Edge(VK_RIGHT, pRight);
    const bool k0 = Edge('0', p0), k1 = Edge('1', p1), k2 = Edge('2', p2), k3 = Edge('3', p3);

    if ((GetAsyncKeyState(VK_RSHIFT) & 0x8000) && (up || down || left || right || k0 || k1 || k2 || k3)) {
        if (up) ++g_target;
        if (down && g_target > -1) --g_target;
        if (left && g_tau > 0.006f) g_tau -= 0.005f;
        if (right && g_tau < 0.300f) g_tau += 0.005f;
        if (k0) g_target = -1;
        if (k1) g_mode = 0;
        if (k2) g_mode = 1;
        if (k3) g_mode = 2;
        if ((k1 || k2 || k3) && g_target < 0) g_target = 2;
        g_reset = true;
    }

    static ULONGLONG lastSeen = 0;
    const ULONGLONG ms = GetTickCount64();
    if (g_done) lastSeen = ms;
    else if (ms - lastSeen > 50) g_reset = true;
    g_done = false;
    g_waiting = false;
    g_layer = 0;
}

static thread_local bool t_inPresent = false;

static HRESULT STDMETHODCALLTYPE hkPresent(IDXGISwapChain* sc, UINT sync, UINT flags)
{
    if (t_inPresent || (flags & DXGI_PRESENT_TEST)) return oPresent(sc, sync, flags);
    t_inPresent = true;
    OnFrame();
    const HRESULT hr = oPresent(sc, sync, flags);
    t_inPresent = false;
    return hr;
}

static HRESULT STDMETHODCALLTYPE hkPresent1(IDXGISwapChain1* sc, UINT sync, UINT flags,
    const DXGI_PRESENT_PARAMETERS* p)
{
    if (t_inPresent || (flags & DXGI_PRESENT_TEST)) return oPresent1(sc, sync, flags, p);
    t_inPresent = true;
    OnFrame();
    const HRESULT hr = oPresent1(sc, sync, flags, p);
    t_inPresent = false;
    return hr;
}

template <class T>
static bool Hook(void* obj, int index, void* detour, T& original)
{
    void* target = (*reinterpret_cast<void***>(obj))[index];
    return MH_CreateHook(target, detour, reinterpret_cast<void**>(&original)) == MH_OK;
}

static bool InstallHooks()
{
    HWND wnd = CreateWindowExA(0, "STATIC", "ab", WS_OVERLAPPED, 0, 0, 64, 64,
        nullptr, nullptr, nullptr, nullptr);
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 1;
    sd.OutputWindow = wnd;
    sd.Windowed = TRUE;

    IDXGISwapChain* sc = nullptr;
    IDXGISwapChain1* sc1 = nullptr;
    ID3D11Device* dev = nullptr;
    Ctx* ctx = nullptr;

    bool ok = wnd
        && SUCCEEDED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
            nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &dev, nullptr, &ctx))
        && SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc1)))
        && MH_Initialize() == MH_OK;

    if (ok)
        ok = Hook(sc, 8, (void*)&hkPresent, oPresent)
        && Hook(sc1, 22, (void*)&hkPresent1, oPresent1)
        && Hook(ctx, 12, (void*)&hkDrawIdx, oDrawIdx)
        && Hook(ctx, 13, (void*)&hkDraw, oDraw)
        && Hook(ctx, 20, (void*)&hkDrawIdxInst, oDrawIdxInst)
        && Hook(ctx, 21, (void*)&hkDrawInst, oDrawInst)
        && Hook(ctx, 33, (void*)&hkOMSet, oOMSet)
        && Hook(ctx, 34, (void*)&hkOMSetUAV, oOMSetUAV)
        && Hook(ctx, 53, (void*)&hkClearDSV, oClearDSV)
        && MH_EnableHook(MH_ALL_HOOKS) == MH_OK;

    Release(sc1); Release(sc); Release(ctx); Release(dev);
    if (wnd) DestroyWindow(wnd);
    return ok;
}

static DWORD WINAPI InitThread(LPVOID)
{
    while (!GetModuleHandleA("d3d11.dll")) Sleep(100);
    if (!InstallHooks()) OutputDebugStringA("[ArmBlur] init failed\n");
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        if (HANDLE h = CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr)) CloseHandle(h);
    }
    return TRUE;
}