#include "shell/video.h"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>

#include <algorithm>
#include <cmath>
#include <mutex>
#include <vector>

#include "core/gpu/d3d11.h"
#include "shell/settings.h"

namespace video {

namespace {

template <typename T> void release(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

const char* const kShader = R"(
cbuffer C : register(b0) {
    float4 dst;      // left, top, right, bottom in clip space
    float4 srcSize;  // width, height, 1/width, 1/height of the picture
    float4 scale;    // window pixels per picture pixel, x and y
    float4 color;    // for solid rectangles
    int mode;        // 0 sharp, 1 light, 2 middle, 3 strong smoothing, 4 solid
    int3 pad;
};
Texture2D tex : register(t0);
SamplerState sPoint : register(s0);
SamplerState sLinear : register(s1);
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V vs(uint id : SV_VertexID) {
    float2 t = float2(id & 1, id >> 1);
    V o;
    o.pos = float4(lerp(dst.x, dst.z, t.x), lerp(dst.y, dst.w, t.y), 0, 1);
    o.uv = t;
    return o;
}
// Light: pixels stay sharp, only the seams between them are blended over about one window pixel.
float4 sharpBilinear(float2 uv) {
    float2 texel = uv * srcSize.xy;
    float2 s = max(scale.xy, 1.0);
    float2 base = floor(texel);
    float2 d = frac(texel) - 0.5;
    float2 range = 0.5 - 0.5 / s;
    float2 f = (d - clamp(d, -range, range)) * s + 0.5;
    return tex.Sample(sLinear, (base + f) * srcSize.zw);
}
// Strong: a cubic B-spline over 4 x 4 pixels, from four filtered reads.
float4 bspline(float2 uv) {
    float2 p = uv * srcSize.xy - 0.5;
    float2 i = floor(p), f = p - i;
    float2 f2 = f * f, f3 = f2 * f;
    float2 w0 = (1 - 3 * f + 3 * f2 - f3) / 6, w1 = (4 - 6 * f2 + 3 * f3) / 6;
    float2 w2 = (1 + 3 * f + 3 * f2 - 3 * f3) / 6, w3 = f3 / 6;
    float2 g0 = w0 + w1, g1 = w2 + w3;
    float2 o0 = (i - 1 + w1 / g0 + 0.5) * srcSize.zw, o1 = (i + 1 + w3 / g1 + 0.5) * srcSize.zw;
    return g0.y * (g0.x * tex.Sample(sLinear, float2(o0.x, o0.y)) + g1.x * tex.Sample(sLinear, float2(o1.x, o0.y))) +
           g1.y * (g0.x * tex.Sample(sLinear, float2(o0.x, o1.y)) + g1.x * tex.Sample(sLinear, float2(o1.x, o1.y)));
}
float4 ps(V v) : SV_Target {
    float4 c;
    if (mode == 4) return color;
    // Drawn finer than the window shows it: averaged down through the smaller copies, so nothing shimmers.
    if (scale.x < 0.999 || scale.y < 0.999) return float4(tex.Sample(sLinear, v.uv).rgb, 1);
    if (mode == 0) c = tex.Sample(sPoint, v.uv);
    else if (mode == 1) c = sharpBilinear(v.uv);
    else if (mode == 2) c = tex.Sample(sLinear, v.uv);
    else c = bspline(v.uv);
    return float4(c.rgb, 1);
}
)";

struct Constants {
    float dst[4];
    float srcSize[4];
    float scale[4];
    float color[4];
    int mode;
    int pad[3];
};

struct Target {
    HWND hwnd = nullptr;
    IDXGISwapChain1* chain = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    int w = 0, h = 0;
};

struct Screen {
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    int w = 0, h = 0;
    bool mipsMade = false;  // the smaller copies show the current picture
};

ID3D11Device* g_device;
ID3D11DeviceContext* g_ctx;
IDXGIFactory2* g_factory;
ID3D11VertexShader* g_vs;
ID3D11PixelShader* g_ps;
ID3D11Buffer* g_cb;
ID3D11SamplerState* g_point;
ID3D11SamplerState* g_linear;
ID3D11RasterizerState* g_raster;
ID3D11BlendState* g_blend;
bool g_software;
bool g_rgba;  // a device without BGRA support: RGBA swap chains
std::wstring g_adapter;
Target g_main, g_second;
Screen g_screens[2];
std::recursive_mutex g_lock;
layout::Placement g_lastMain;
layout::Rect g_lastSecond;

bool createTargetView(Target& t) {
    release(t.rtv);
    ID3D11Texture2D* back = nullptr;
    if (FAILED(t.chain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&back))) return false;
    const HRESULT hr = g_device->CreateRenderTargetView(back, nullptr, &t.rtv);
    back->Release();
    return SUCCEEDED(hr);
}

bool createTarget(Target& t, HWND hwnd) {
    t.hwnd = hwnd;
    RECT rc;
    GetClientRect(hwnd, &rc);
    t.w = std::max<int>(1, rc.right), t.h = std::max<int>(1, rc.bottom);
    DXGI_SWAP_CHAIN_DESC1 d{};
    d.Width = t.w;
    d.Height = t.h;
    d.Format = g_rgba ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.BufferCount = 2;
    d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    HRESULT hr = g_factory->CreateSwapChainForHwnd(g_device, hwnd, &d, nullptr, nullptr, &t.chain);
    if (FAILED(hr)) {
        // Windows before 10, or drivers without flip presentation.
        d.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        d.BufferCount = 1;
        hr = g_factory->CreateSwapChainForHwnd(g_device, hwnd, &d, nullptr, nullptr, &t.chain);
    }
    if (FAILED(hr)) return false;
    g_factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
    return createTargetView(t);
}

void destroyTarget(Target& t) {
    release(t.rtv);
    release(t.chain);
    t.hwnd = nullptr;
}

void resizeTarget(Target& t, int w, int h) {
    if (!t.chain || w <= 0 || h <= 0 || (w == t.w && h == t.h)) return;
    g_ctx->OMSetRenderTargets(0, nullptr, nullptr);
    release(t.rtv);
    t.chain->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0);
    t.w = w, t.h = h;
    createTargetView(t);
}

ID3DBlob* compile(const char* entry, const char* target) {
    ID3DBlob *code = nullptr, *errors = nullptr;
    const HRESULT hr = D3DCompile(kShader, strlen(kShader), "screens", nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
    if (FAILED(hr)) {
        if (errors) logf("shader %s: %s", entry, (const char*)errors->GetBufferPointer());
        release(errors);
        return nullptr;
    }
    release(errors);
    return code;
}

// Draws one rectangle in client pixels of a target of size tw x th.
void drawRect(const layout::Rect& r, int tw, int th, const Screen* screen, int mode, const float* color = nullptr) {
    if (!r.visible) return;
    Constants c{};
    c.dst[0] = r.x / tw * 2 - 1;
    c.dst[1] = 1 - r.y / th * 2;
    c.dst[2] = (r.x + r.w) / tw * 2 - 1;
    c.dst[3] = 1 - (r.y + r.h) / th * 2;
    if (screen) {
        c.srcSize[0] = (float)screen->w, c.srcSize[1] = (float)screen->h;
        c.srcSize[2] = 1.0f / screen->w, c.srcSize[3] = 1.0f / screen->h;
        c.scale[0] = r.w / screen->w, c.scale[1] = r.h / screen->h;
    }
    if (color) memcpy(c.color, color, sizeof c.color);
    c.mode = mode;
    g_ctx->UpdateSubresource(g_cb, 0, nullptr, &c, 0, 0);
    ID3D11ShaderResourceView* srv = screen ? screen->srv : nullptr;
    g_ctx->PSSetShaderResources(0, 1, &srv);
    g_ctx->Draw(4, 0);
}

void drawScreen(const layout::Rect& r, int index, int tw, int th) {
    Screen& s = g_screens[index];
    if (!s.srv) return;
    // The shader reads the smaller copies for a picture shown smaller than it is, and with strong smoothing (its
    // filtered reads jump from pixel to pixel, so the card can pick a smaller copy at full size too): made then, once
    // per picture.
    const int mode = std::clamp(g_settings.smoothing, 0, 3);
    if (!s.mipsMade && r.visible && (r.w < s.w || r.h < s.h || mode == 3)) g_ctx->GenerateMips(s.srv), s.mipsMade = true;
    drawRect(r, tw, th, &s, mode);
}

void beginTarget(ID3D11RenderTargetView* rtv, int w, int h) {
    const float black[4] = {0, 0, 0, 1};
    g_ctx->OMSetRenderTargets(1, &rtv, nullptr);
    g_ctx->ClearRenderTargetView(rtv, black);
    D3D11_VIEWPORT vp{0, 0, (float)w, (float)h, 0, 1};
    g_ctx->RSSetViewports(1, &vp);
    g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    g_ctx->IASetInputLayout(nullptr);
    g_ctx->VSSetShader(g_vs, nullptr, 0);
    g_ctx->PSSetShader(g_ps, nullptr, 0);
    g_ctx->VSSetConstantBuffers(0, 1, &g_cb);
    g_ctx->PSSetConstantBuffers(0, 1, &g_cb);
    ID3D11SamplerState* samplers[2] = {g_point, g_linear};
    g_ctx->PSSetSamplers(0, 2, samplers);
    g_ctx->RSSetState(g_raster);
    g_ctx->OMSetBlendState(g_blend, nullptr, 0xFFFFFFFF);
}

// The main window's picture.
void drawMain(ID3D11RenderTargetView* rtv, int w, int h) {
    beginTarget(rtv, w, h);
    const layout::Placement p = layout::place(g_settings.layout, (float)w, (float)h);
    g_lastMain = p;
    const bool large = g_settings.layout.mode == layout::kLargeSmall;
    auto small = [&](const layout::Rect& r, int index) {
        if (large && g_settings.smallScreenBorder) {
            const float frame = std::max(1.0f, std::round(std::min(w, h) / 400.0f));
            const float grey[4] = {0.82f, 0.82f, 0.86f, 1};
            layout::Rect b = r;
            b.x -= frame, b.y -= frame, b.w += 2 * frame, b.h += 2 * frame;
            drawRect(b, w, h, nullptr, 4, grey);
        }
        drawScreen(r, index, w, h);
    };
    if (p.bottomOnTop) {
        drawScreen(p.top, 0, w, h);
        small(p.bottom, 1);
    } else if (large) {
        drawScreen(p.bottom, 1, w, h);
        small(p.top, 0);
    } else {
        drawScreen(p.top, 0, w, h);
        drawScreen(p.bottom, 1, w, h);
    }
}

}  // namespace

bool init(HWND main) {
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    const int skip = pica::d3dLevelsSkipped();
    const UINT count = UINT(3 - skip), flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    HRESULT hr = E_FAIL;
    if (!pica::d3dOnWarp()) {
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels + skip, count, D3D11_SDK_VERSION, &g_device, nullptr, &g_ctx);
        // Some older drivers have no BGRA support: their swap chains are RGBA.
        if (FAILED(hr)) {
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels + skip, count, D3D11_SDK_VERSION, &g_device, nullptr, &g_ctx);
            g_rgba = SUCCEEDED(hr);
        }
    }
    if (FAILED(hr)) {
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, levels + skip, count, D3D11_SDK_VERSION, &g_device, nullptr, &g_ctx);
        g_software = SUCCEEDED(hr);
    }
    if (FAILED(hr)) return false;
    IDXGIDevice* dxgi = nullptr;
    IDXGIAdapter* adapter = nullptr;
    g_device->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgi);
    dxgi->GetAdapter(&adapter);
    DXGI_ADAPTER_DESC desc{};
    adapter->GetDesc(&desc);
    g_adapter = desc.Description;
    // The Basic Render Driver is Direct3D on the CPU.
    if (desc.VendorId == 0x1414 && desc.DeviceId == 0x8C) g_software = true;
    adapter->GetParent(__uuidof(IDXGIFactory2), (void**)&g_factory);
    adapter->Release();
    dxgi->Release();
    if (!g_factory) return false;

    ID3DBlob *vsCode = compile("vs", "vs_4_0"), *psCode = compile("ps", "ps_4_0");
    if (!vsCode || !psCode) return false;
    g_device->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &g_vs);
    g_device->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &g_ps);
    vsCode->Release();
    psCode->Release();
    D3D11_BUFFER_DESC bd{sizeof(Constants), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    g_device->CreateBuffer(&bd, nullptr, &g_cb);
    D3D11_SAMPLER_DESC sd{};
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    g_device->CreateSamplerState(&sd, &g_point);
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    g_device->CreateSamplerState(&sd, &g_linear);
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    g_device->CreateRasterizerState(&rd, &g_raster);
    D3D11_BLEND_DESC bl{};
    bl.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    g_device->CreateBlendState(&bl, &g_blend);
    if (!g_vs || !g_ps || !g_cb || !g_point || !g_linear) return false;
    pica::logD3dDevice(g_software ? "video (Direct3D on the processor)" : "video", g_device);
    return createTarget(g_main, main);
}

void shutdown() {
    std::lock_guard l(g_lock);
    destroyTarget(g_second);
    destroyTarget(g_main);
    for (Screen& s : g_screens) release(s.srv), release(s.tex);
    release(g_blend);
    release(g_raster);
    release(g_linear);
    release(g_point);
    release(g_cb);
    release(g_ps);
    release(g_vs);
    release(g_factory);
    release(g_ctx);
    release(g_device);
}

bool isSoftwareDevice() { return g_software; }
const std::wstring& adapterName() { return g_adapter; }

bool attachSecondary(HWND window) {
    std::lock_guard l(g_lock);
    if (g_second.hwnd == window) return true;
    destroyTarget(g_second);
    return createTarget(g_second, window);
}

void detachSecondary() {
    std::lock_guard l(g_lock);
    destroyTarget(g_second);
    g_lastSecond = {};
}

void onResize(HWND window, int w, int h) {
    std::lock_guard l(g_lock);
    if (window == g_main.hwnd) resizeTarget(g_main, w, h);
    else if (window == g_second.hwnd) resizeTarget(g_second, w, h);
}

void setScreen(int index, const u32* rgba, int w, int h) {
    std::lock_guard l(g_lock);
    if (!g_device || index < 0 || index > 1 || w <= 0 || h <= 0) return;
    Screen& s = g_screens[index];
    if (s.w != w || s.h != h || !s.tex) {
        release(s.srv);
        release(s.tex);
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 0;  // with smaller copies, for windows smaller than the picture
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        td.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
        if (FAILED(g_device->CreateTexture2D(&td, nullptr, &s.tex))) return;
        g_device->CreateShaderResourceView(s.tex, nullptr, &s.srv);
        s.w = w, s.h = h;
    }
    g_ctx->UpdateSubresource(s.tex, 0, nullptr, rgba, w * 4, 0);
    s.mipsMade = false;
}

void present() {
    std::lock_guard l(g_lock);
    if (!g_device || !g_main.rtv) return;
    drawMain(g_main.rtv, g_main.w, g_main.h);
    if (g_second.rtv) {
        beginTarget(g_second.rtv, g_second.w, g_second.h);
        const layout::Rect r = layout::placeSecondary(g_settings.layout, (float)g_second.w, (float)g_second.h);
        g_lastSecond = r;
        drawScreen(r, layout::mainShowsTop(g_settings.layout) ? 1 : 0, g_second.w, g_second.h);
        g_second.chain->Present(0, 0);
    }
    g_main.chain->Present(1, 0);
}

layout::Placement mainPlacement() {
    std::lock_guard l(g_lock);
    return g_lastMain;
}

layout::Rect secondaryRect() {
    std::lock_guard l(g_lock);
    return g_lastSecond;
}

bool saveScreenshot(const std::wstring& path) {
    std::lock_guard l(g_lock);
    if (!g_device) return false;
    const int w = g_main.w, h = g_main.h;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D *target = nullptr, *staging = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    bool ok = false;
    if (SUCCEEDED(g_device->CreateTexture2D(&td, nullptr, &target)) && SUCCEEDED(g_device->CreateRenderTargetView(target, nullptr, &rtv))) {
        drawMain(rtv, w, h);
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (SUCCEEDED(g_device->CreateTexture2D(&td, nullptr, &staging))) {
            g_ctx->CopyResource(staging, target);
            D3D11_MAPPED_SUBRESOURCE m;
            if (SUCCEEDED(g_ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) {
                std::vector<u32> pixels(size_t(w) * h);
                for (int y = 0; y < h; y++) memcpy(&pixels[size_t(y) * w], (const u8*)m.pData + size_t(y) * m.RowPitch, size_t(w) * 4);
                g_ctx->Unmap(staging, 0);
                ok = writePng(path, pixels.data(), w, h);
            }
        }
    }
    release(staging);
    release(rtv);
    release(target);
    if (g_main.rtv) g_ctx->OMSetRenderTargets(1, &g_main.rtv, nullptr);
    return ok;
}

}  // namespace video
