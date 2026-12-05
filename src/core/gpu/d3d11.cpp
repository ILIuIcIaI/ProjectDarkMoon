#include <atomic>
#include <chrono>
// The Direct3D 11 renderer for the PICA200. The vertices stay on the CPU (shader, clipping, viewport); the graphics
// card rasterizes, runs the fragment stage (d3d11_shaders.h) and does the depth, stencil and blending. Render targets
// live on the card as textures named by their address in the game's memory. They are written back to memory only
// when something on the CPU side reads it (a display transfer, a texture, the screens), and loaded again when the
// CPU side changed it. Runs on the game's thread with a Direct3D device of its own; only the translated vertex shaders
// are compiled on a thread of their own (ShaderCompiler).
#ifdef _WIN32
#include "core/gpu/d3d11.h"

#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <psapi.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <functional>
#include <string>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include "core/gpu/d3d11_shaders.h"
#include "core/gpu/pixel.h"
#include "core/gpu/pool.h"
#include "core/gpu/raster.h"
#include "core/gpu/shader_hlsl.h"
#include "core/gpu/texture.h"
#include "core/kernel/kernel.h"
#include "core/memory.h"

namespace pica {

namespace {

template <typename T> struct Com {
    T* p = nullptr;
    Com() = default;
    Com(const Com&) = delete;
    Com& operator=(const Com&) = delete;
    Com(Com&& o) noexcept : p(o.p) { o.p = nullptr; }
    Com& operator=(Com&& o) noexcept {
        if (this != &o) reset(), p = o.p, o.p = nullptr;
        return *this;
    }
    ~Com() { reset(); }
    void reset() {
        if (p) p->Release();
        p = nullptr;
    }
    T** put() {
        reset();
        return &p;
    }
    T* operator->() const { return p; }
    T* get() const { return p; }
    explicit operator bool() const { return p != nullptr; }
};

struct alignas(16) Consts {
    u32 stage[6][4];
    float constColor[6][4];
    float bufferInit[4];
    u32 misc[4];
    float fogColor[4];
    u32 lightMisc[4];
    u32 lutSel[4];
    float ambient[4];
    float lights[48][4];
    float lightParams[8][4];
    u32 shadowCfg[4];   // x: shadow texture depth bias, y: bit 0 no perspective divide, bit 1 W-buffer depth
    float shadowAtt[4]; // shadow pass penumbra attenuation: constant, linear
};

// A lighting table entry's step to the next entry: bits 12-23, sign and magnitude (1.0.11), not two's complement.
static float lutDifference(u32 e) {
    const float m = float(e >> 12 & 0x7FF) / 2047.0f;
    return (e >> 23 & 1) ? -m : m;
}

// IEEE half precision (the PICA's float16 registers).
static float halfToFloat(u32 h) {
    const u32 sign = h >> 15 & 1, e = h >> 10 & 31, m = h & 1023;
    float v;
    if (e == 0) v = std::ldexp(float(m), -24);
    else if (e == 31) v = m ? NAN : INFINITY;
    else v = std::ldexp(float(m | 1024), int(e) - 25);
    return sign ? -v : v;
}

struct alignas(16) VsConsts {
    float c[96][4];
    s32 iu[4][4];
    u32 bools[4];
    u32 inRegs[12][4];
    u32 outRegs[7][4];
    u32 outSem[7][4];
    u32 misc[4];
    float vp[4];
};

// ---- The shader cache: compiled shaders as files in <data folder>\shadercache, named after the shader and a hash of
// its source, target and flags, so a changed source or setting never reuses an old file. (The translated vertex
// shaders are made from the game: they stay on the player's PC.)

u64 fnv(u64 h, const char* p, size_t n) {
    for (size_t i = 0; i < n; i++) h = (h ^ u8(p[i])) * 1099511628211ull;
    return h;
}

u64 shaderHash(const std::string& src, const char* target, UINT flags) {
    const u64 h = fnv(fnv(1469598103934665603ull, src.data(), src.size()), target, strlen(target));
    return (h ^ flags) * 1099511628211ull;
}

fs::path shaderCacheDir() { return kernel::dataFolder() / "shadercache"; }

unsigned long long msSince(std::chrono::steady_clock::time_point t) {
    return (unsigned long long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t).count();
}

// A cached shader's code; empty when the file is missing or not a whole compiled shader (which starts with "DXBC" and
// has its own size at byte 24).
std::vector<u8> readShaderFile(const fs::path& path) {
    std::vector<u8> code;
    if (FILE* f = _wfopen(path.c_str(), L"rb")) {
        fseek(f, 0, SEEK_END);
        const long size = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (size > 32 && size < (64 << 20)) {
            code.resize(size_t(size));
            if (fread(code.data(), 1, code.size(), f) != code.size()) code.clear();
        }
        fclose(f);
    }
    if (!code.empty() && (memcmp(code.data(), "DXBC", 4) || rd32(code.data() + 24) != code.size())) code.clear();
    return code;
}

// Written to a temporary name first (with the process id: two programs may write the same file), so a killed program
// never leaves a cut-off file under the real name. Older files of the same shader (their names start with `shader`, a
// different hash follows) are replaced by this one.
void writeShaderFile(const fs::path& dir, const std::string& name, const std::vector<u8>& code, const std::string& shader) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path tmp = dir / (name + "." + std::to_string(GetCurrentProcessId()) + ".tmp");
    if (FILE* f = _wfopen(tmp.c_str(), L"wb")) {
        bool ok = fwrite(code.data(), 1, code.size(), f) == code.size();
        ok = fclose(f) == 0 && ok;
        if (ok) fs::rename(tmp, dir / name, ec);
        if (!ok || ec) fs::remove(tmp, ec);
    }
    const std::wstring keep = widen(name), start = widen(shader);
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::wstring n = it->path().filename().wstring();
        if (n != keep && n.size() >= start.size() + 4 && !n.compare(0, start.size(), start) && !n.compare(n.size() - 4, 4, L".cso")) {
            std::error_code rec;
            fs::remove(it->path(), rec);
        }
    }
}

// A translated vertex shader on its way to the card: taken from the shader cache or compiled (and put there), then
// made a shader. Runs on the compile thread, or at once with GM_SHADER_SYNC=1. It holds its own reference to the
// device, so the renderer may go (the game stopped) while it runs.
struct VsJob {
    static constexpr const char* kTarget = "vs_4_0";
    static constexpr UINT kFlags = D3DCOMPILE_OPTIMIZATION_LEVEL1;
    std::string src, name, shader;  // the HLSL; its file in the shader cache; the start of that name (the program key)
    fs::path dir;
    Com<ID3D11Device> dev;
    std::atomic<bool> cancelled{false}, done{false};
    const std::chrono::steady_clock::time_point queued = std::chrono::steady_clock::now();
    // The result, read once done is set:
    std::vector<u8> code;
    Com<ID3D11VertexShader> vs;
    bool fromCache = false, failed = false;
    std::string errors;  // the compiler's errors (not its warnings)
    unsigned long long compileMs = 0;

    void run() {
        code = readShaderFile(dir / name);
        if (!code.empty()) {
            fromCache = true;
            if (!cancelled && FAILED(dev->CreateVertexShader(code.data(), code.size(), nullptr, vs.put()))) {
                code.clear(), fromCache = false;  // a damaged file: compiled anew below
                std::error_code ec;
                fs::remove(dir / name, ec);
            }
        }
        if (code.empty()) compile();
        done.store(true, std::memory_order_release);
    }

    void compile() {
        Com<ID3DBlob> b, err;
        const auto t0 = std::chrono::steady_clock::now();
        if (FAILED(D3DCompile(src.data(), src.size(), "picavs", nullptr, nullptr, "vsPica", kTarget, kFlags, 0, b.put(), err.put()))) {
            failed = true;
            const std::string msg = err ? (const char*)err->GetBufferPointer() : "?";
            for (size_t a = 0; a < msg.size();) {
                size_t e = msg.find('\n', a);
                if (e == std::string::npos) e = msg.size();
                const std::string l = msg.substr(a, e - a);
                if (l.find("error") != std::string::npos) errors += l + " | ";
                a = e + 1;
            }
            return;
        }
        compileMs = msSince(t0);
        code.assign((const u8*)b->GetBufferPointer(), (const u8*)b->GetBufferPointer() + b->GetBufferSize());
        writeShaderFile(dir, name, code, shader);
        if (!cancelled) dev->CreateVertexShader(code.data(), code.size(), nullptr, vs.put());
    }
};

// The compile thread: vertex shader jobs one after the other, below normal priority, so the game keeps its pace while
// the compiler works (seconds; more on a slow PC). It never touches the renderer, only its jobs, and it is left running
// when the program ends: a compile cannot be interrupted, and waiting for one would hold up the exit.
class ShaderCompiler {
  public:
    static void add(std::shared_ptr<VsJob> job) {
        static ShaderCompiler* const c = new ShaderCompiler;  // (never deleted: its thread may outlive everything else)
        std::lock_guard l(c->m);
        c->jobs.push_back(std::move(job));
        if (!c->started) {
            c->started = true;
            std::thread(&ShaderCompiler::loop, c).detach();
        }
        c->cv.notify_one();
    }

  private:
    std::mutex m;
    std::condition_variable cv;
    std::deque<std::shared_ptr<VsJob>> jobs;
    bool started = false;

    void loop() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        for (;;) {
            std::shared_ptr<VsJob> job;
            {
                std::unique_lock l(m);
                cv.wait(l, [this] { return !jobs.empty(); });
                job = std::move(jobs.front());
                jobs.pop_front();
            }
            if (job->cancelled) job->done = true;  // its renderer went before it started
            else job->run();
        }
    }
};

struct VsEntry {
    bool ok = false;
    Com<ID3D11VertexShader> vs;
    std::vector<u8> code;
    Com<ID3D11GeometryShader> so;  // GM_VS_CHECK: the shader's outputs into a buffer
    std::shared_ptr<VsJob> job;    // not ready yet: its draws use the CPU path
    u64 cpuDraws = 0;              // draws that went through the CPU path while it was not ready
};

struct GpuVertex {
    float pos[4], color[4], tc01[4], tc2w[4], quat[4], view[4];
};

struct Surface {
    u32 addr = 0, width = 0, height = 0, format = 0, bytes = 0;
    bool depth = false;
    bool linear = false;  // rows one after the other in memory (display transfer outputs) instead of tiled
    u32 bpp() const { return depth ? (format == 0 ? 2 : format == 3 ? 4 : 3) : colorBytes(format); }
    Com<ID3D11Texture2D> tex, staging, upload;
    Com<ID3D11RenderTargetView> rtv;
    Com<ID3D11DepthStencilView> dsv;
    Com<ID3D11ShaderResourceView> srv;
    Com<ID3D11UnorderedAccessView> uav;  // colour as 32-bit words, for the shadow pass (made when first needed)
    // A shadow map without atomic writes: its depth and penumbra planes (made with the first shadow draw into it),
    // and the colour texture as R8G8B8A8_UINT to pack them into and unpack them from.
    Com<ID3D11Texture2D> zPlane, sPlane;
    Com<ID3D11RenderTargetView> zRtv, sRtv, uintRtv;
    Com<ID3D11ShaderResourceView> zSrv, sSrv, uintSrv;
    bool planesValid = false;  // the planes hold the map (at least as new as the colour texture)
    bool planesNewer = false;  // shadow draws went into the planes since they were last packed into the colour texture
    bool gpuNewer = false, memNewer = true;
    // Byte ranges (addresses) where this picture is out of date because something newer was written there: another
    // picture on the card, or the CPU side. The 3DS reuses its video memory for several pictures each frame.
    std::vector<std::pair<u32, u32>> stale;
    // While copies fill a stale linear picture piece by piece: which pixels they wrote (those are right even where stale).
    std::vector<bool> covered;
    bool staleFromCpu = false;  // part of the stale ranges was written by the CPU side (not only by other pictures)
    u32 sc = 1;                 // drawn at this multiple of the 3DS resolution (the texture is width * sc by height * sc)
    u64 used = 0;
};

static void addRange(std::vector<std::pair<u32, u32>>& v, u32 a, u32 b) {
    if (a >= b) return;
    std::vector<std::pair<u32, u32>> out;
    for (auto& r : v) {
        if (r.second < a || r.first > b) out.push_back(r);
        else a = std::min(a, r.first), b = std::max(b, r.second);
    }
    out.push_back({a, b});
    std::sort(out.begin(), out.end());
    v.swap(out);
}
// Whether [a, b) lies wholly inside the ranges.
static bool rangeCovered(const std::vector<std::pair<u32, u32>>& v, u32 a, u32 b) {
    for (auto& r : v)
        if (r.first <= a && r.second >= b) return true;
    return a >= b;
}

struct TexEntry {
    u64 version = 0;
    u32 width = 0, height = 0;
    u64 bytes = 0;  // on the card, the smaller copies included
    Com<ID3D11Texture2D> tex;
    Com<ID3D11ShaderResourceView> srv;
};

constexpr int kFitWindow = 0x100;  // the scale only fits the window (the tier may lower it)
std::atomic<int> g_wantedScale{1};
// (The tier, below.) Decided once on the game's thread; dev is null when the software rasterizer draws.
Tier decideTier(ID3D11Device* dev);
u32 fitCap(Tier t);
u64 vertexBudget(Tier t);

class D3D11Renderer : public HwRenderer {
  public:
    bool onProcessor = false;  // init() found only the Basic Render Driver
    bool init() {
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
        const int skip = d3dLevelsSkipped();
        if (FAILED(D3D11CreateDevice(nullptr, d3dOnWarp() ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels + skip, UINT(3 - skip),
                                     D3D11_SDK_VERSION, dev.put(), nullptr, ctx.put())))
            return false;
        // Without a graphics driver (some virtual machines, for example) the hardware device is Microsoft's Basic Render
        // Driver, Direct3D on the processor: there the software rasterizer draws the game three to four times faster.
        if (!d3dOnWarp()) {
            Com<IDXGIDevice> dxgi;
            Com<IDXGIAdapter> adapter;
            DXGI_ADAPTER_DESC desc{};
            if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), (void**)dxgi.put())) && SUCCEEDED(dxgi->GetAdapter(adapter.put())) &&
                SUCCEEDED(adapter->GetDesc(&desc)) && desc.VendorId == 0x1414) {
                onProcessor = true;
                return false;
            }
        }
        const std::vector<u8> vsb = fixedShader(kHlsl, "pica", nullptr, "vsMain", "vs_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, [&](const std::vector<u8>& c) {
            return SUCCEEDED(dev->CreateVertexShader(c.data(), c.size(), nullptr, vs.put()));
        });
        const std::vector<u8> psb = fixedShader(kHlsl, "pica", nullptr, "psMain", "ps_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, [&](const std::vector<u8>& c) {
            return SUCCEEDED(dev->CreatePixelShader(c.data(), c.size(), nullptr, ps.put()));
        });
        if (vsb.empty() || psb.empty()) return false;
        const D3D11_INPUT_ELEMENT_DESC layout[] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 32, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 48, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 2, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 64, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 3, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 80, D3D11_INPUT_PER_VERTEX_DATA, 0},
        };
        if (FAILED(dev->CreateInputLayout(layout, 6, vsb.data(), vsb.size(), inputLayout.put()))) return false;
        D3D11_BUFFER_DESC cb{};
        cb.ByteWidth = sizeof(Consts);
        cb.Usage = D3D11_USAGE_DYNAMIC;
        cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(dev->CreateBuffer(&cb, nullptr, constants.put()))) return false;
        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = FALSE;
        rd.ScissorEnable = TRUE;
        dev->CreateRasterizerState(&rd, raster.put());
        // For vertex shaders on the card: PICA cull mode 1 drops the triangles that are counter-clockwise on the
        // render target as the card sees it, mode 2 the clockwise ones (checked against the CPU path's pictures).
        rasterCull[0] = raster.get(), raster.get()->AddRef();
        rd.CullMode = D3D11_CULL_BACK;
        rd.FrontCounterClockwise = FALSE;
        dev->CreateRasterizerState(&rd, &rasterCull[1]);
        rd.FrontCounterClockwise = TRUE;
        dev->CreateRasterizerState(&rd, &rasterCull[2]);
        cb.ByteWidth = sizeof(VsConsts);
        if (FAILED(dev->CreateBuffer(&cb, nullptr, vsConstants.put()))) return false;
        // Attributes the draw does not have read (0, 0, 0, 1) from this buffer with stride 0.
        const float one[4] = {0, 0, 0, 1};
        D3D11_BUFFER_DESC zb{};
        zb.ByteWidth = 16;
        zb.Usage = D3D11_USAGE_IMMUTABLE;
        zb.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        D3D11_SUBRESOURCE_DATA zd{one, 0, 0};
        dev->CreateBuffer(&zb, &zd, defaultAttr.put());
        // An input layout for each attribute count; one dummy compile gives the signature.
        const std::string sig = std::string(kVsPrefix) + "    return;\n" + kVsSuffix;
        const std::vector<u8> sb = fixedShader(sig, "picavs", nullptr, "vsPica", "vs_4_0", 0, [&](const std::vector<u8>& c) {
            bool ok = true;
            for (u32 n = 0; n <= 12; n++) {
                D3D11_INPUT_ELEMENT_DESC el[12];
                for (u32 k = 0; k < 12; k++) {
                    el[k] = {"ATTR", k, DXGI_FORMAT_R32G32B32A32_FLOAT, k < n ? 0u : 1u, k < n ? k * 16 : 0u, D3D11_INPUT_PER_VERTEX_DATA, 0};
                }
                ok = SUCCEEDED(dev->CreateInputLayout(el, 12, c.data(), c.size(), attrLayouts[n].put())) && ok;
            }
            return ok;
        });
        if (sb.empty()) return false;
        // Lookup tables: lighting 256 x 24 and fog 128 x 1, value and difference.
        D3D11_TEXTURE2D_DESC td{};
        td.Width = 256, td.Height = 24, td.MipLevels = 1, td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R32G32_FLOAT;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        dev->CreateTexture2D(&td, nullptr, lutTex.put());
        dev->CreateShaderResourceView(lutTex.get(), nullptr, lutSrv.put());
        td.Width = 128, td.Height = 1;
        dev->CreateTexture2D(&td, nullptr, fogTex.put());
        dev->CreateShaderResourceView(fogTex.get(), nullptr, fogSrv.put());
        // An empty texture for units the draw does not use.
        td.Width = td.Height = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        const u32 zero = 0;
        D3D11_SUBRESOURCE_DATA init{&zero, 4, 4};
        dev->CreateTexture2D(&td, &init, blankTex.put());
        dev->CreateShaderResourceView(blankTex.get(), nullptr, blankSrv.put());
        const D3D_FEATURE_LEVEL fl = dev->GetFeatureLevel();
        logD3dDevice("gpu: Direct3D 11 renderer", dev.get());
        depthCopies = fl >= D3D_FEATURE_LEVEL_10_1;  // (copies of depth buffers need feature level 10_1)
        initShadowPass(fl);
        return true;
    }

    // The shadow pass writes the map with atomic operations (feature level 11, shader model 5) or, below that, into two
    // float planes per map with MIN blending. GM_SHADOW_MODE=uav|planes|off chooses for tests.
    void initShadowPass(D3D_FEATURE_LEVEL fl) {
        shadowMode = fl >= D3D_FEATURE_LEVEL_11_0 ? kShadowUav : kShadowPlanes;
        if (const char* m = getenv("GM_SHADOW_MODE")) {
            if (!strcmp(m, "uav")) shadowMode = kShadowUav;
            else if (!strcmp(m, "planes")) shadowMode = kShadowPlanes;
            else if (!strcmp(m, "off")) shadowMode = kShadowOff;
            else if (*m) logf("gpu: GM_SHADOW_MODE=%s is not uav, planes or off (ignored)", m);
        }
        if (shadowMode == kShadowUav && fl < D3D_FEATURE_LEVEL_11_0) shadowMode = kShadowPlanes;
        if (shadowMode == kShadowUav) {
            const D3D_SHADER_MACRO defs[] = {{"SHADOW_PASS", "1"}, {nullptr, nullptr}};
            fixedShader(kHlsl, "pica", defs, "psShadow", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, [&](const std::vector<u8>& c) {
                return SUCCEEDED(dev->CreatePixelShader(c.data(), c.size(), nullptr, psShadow.put()));
            });
            if (!psShadow) shadowMode = kShadowPlanes;  // (it does not compile, or the card does not take it)
        }
        if (shadowMode == kShadowPlanes && !makePlaneShaders()) shadowMode = kShadowOff;
        static const char* const kName[3] = {"no shadow pass (shadows stay off)", "shadow pass with atomic writes",
                                             "shadow pass into two float planes per map"};
        logf("gpu: %s", kName[shadowMode]);
    }

    bool makePlaneShaders() {
        UINT support = 0;
        if (FAILED(dev->CheckFormatSupport(DXGI_FORMAT_R32_FLOAT, &support)) || !(support & D3D11_FORMAT_SUPPORT_BLENDABLE)) {
            logf("gpu: no blending on float render targets");
            return false;
        }
        const D3D_SHADER_MACRO defs[] = {{"SHADOW_PLANES", "1"}, {nullptr, nullptr}};
        static const char* const kEntry[4] = {"psShadowHard", "psShadowSoft", "psUnpackPlanes", "psPackPlanes"};
        Com<ID3D11PixelShader>* const out[4] = {&psHard, &psSoft, &psUnpack, &psPack};
        for (int k = 0; k < 4; k++) {
            fixedShader(kHlsl, "pica", defs, kEntry[k], "ps_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, [&](const std::vector<u8>& c) {
                return SUCCEEDED(dev->CreatePixelShader(c.data(), c.size(), nullptr, out[k]->put()));
            });
            if (!*out[k]) {
                logf("gpu: shadow planes shader %s cannot be used", kEntry[k]);
                return false;
            }
        }
        D3D11_BLEND_DESC bd{};
        auto& rt = bd.RenderTarget[0];
        rt.BlendEnable = TRUE;
        rt.SrcBlend = rt.DestBlend = rt.SrcBlendAlpha = rt.DestBlendAlpha = D3D11_BLEND_ONE;  // (MIN ignores the factors)
        rt.BlendOp = rt.BlendOpAlpha = D3D11_BLEND_OP_MIN;
        rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        return SUCCEEDED(dev->CreateBlendState(&bd, minBlend.put()));
    }

    // One of the program's own shaders: from the shader cache after the first start, else compiled and put there. The
    // file's name holds a hash of everything that goes into the compile, and a cached file that `make` (which creates
    // the shader from the code) cannot use is compiled anew and replaced. Empty when it does not compile.
    std::vector<u8> fixedShader(const std::string& src, const char* file, const D3D_SHADER_MACRO* defs, const char* entry, const char* target, UINT flags,
                                const std::function<bool(const std::vector<u8>&)>& make) {
        u64 h = fnv(shaderHash(src, target, flags), entry, strlen(entry) + 1);
        for (const D3D_SHADER_MACRO* d = defs; d && d->Name; d++) h = fnv(fnv(h, d->Name, strlen(d->Name) + 1), d->Definition, strlen(d->Definition) + 1);
        char name[96];
        snprintf(name, sizeof name, "%s-%016llX.cso", entry, (unsigned long long)h);
        const fs::path dir = shaderCacheDir();
        const auto t0 = std::chrono::steady_clock::now();
        std::vector<u8> code = readShaderFile(dir / name);
        if (!code.empty() && make(code)) {
            logf("gpu: shader %s from the shader cache (%llu ms)", entry, msSince(t0));
            return code;
        }
        Com<ID3DBlob> b, err;
        if (FAILED(D3DCompile(src.data(), src.size(), file, defs, nullptr, entry, target, flags, 0, b.put(), err.put()))) {
            logf("gpu: shader %s does not compile: %s", entry, err ? (const char*)err->GetBufferPointer() : "?");
            return {};
        }
        code.assign((const u8*)b->GetBufferPointer(), (const u8*)b->GetBufferPointer() + b->GetBufferSize());
        logf("gpu: shader %s compiled in %llu ms", entry, msSince(t0));
        make(code);
        writeShaderFile(dir, name, code, std::string(entry) + "-");
        return code;
    }

    // Compiles still running carry on without the renderer; their files still go into the shader cache.
    ~D3D11Renderer() override {
        for (auto& [key, e] : shaders)
            if (e.job && !e.job->done) {
                e.job->cancelled = true;
                logf("gpu: vertex shader %016llX was not ready yet when the game stopped", (unsigned long long)key);
            }
    }

    // ---- Surfaces ----

    static bool overlaps(u32 a, u32 an, u32 b, u32 bn) { return a < b + bn && b < a + an; }

    void readback(Surface& s) {
        if (!s.gpuNewer) return;
        s.gpuNewer = false;
        if (!memory::isMapped(s.addr) || !memory::isMapped(s.addr + s.bytes - 1)) return;
        if (s.depth && !depthCopies) {  // memory keeps its old depth rather than what an illegal copy would give
            static bool logged = false;
            if (!logged) logged = true, logf("gpu: depth buffers are not read back at feature level 10_0");
            return;
        }
        packPlanes(s);
        reason(why, s.addr, s.width << 16 | s.height, u32(s.depth) << 8 | u32(s.linear));
        const auto t0 = std::chrono::steady_clock::now();
        struct T { std::chrono::steady_clock::time_point t; double& sum; ~T() { sum += std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count(); } } tm{t0, readbackSeconds};
        ctx->CopyResource(s.staging.get(), s.tex.get());
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(ctx->Map(s.staging.get(), 0, D3D11_MAP_READ, 0, &m))) return;
        std::vector<u8> partial;
        if (!s.stale.empty()) partial.resize(s.bytes);
        u8* dst = s.stale.empty() ? memory::ptr(s.addr) : partial.data();
        const u8* src = (const u8*)m.pData;
        const u32 w = s.width, h = s.height, sc = s.sc;
        if (s.depth) {
            const u32 bpp = s.format == 0 ? 2 : s.format == 3 ? 4 : 3;
            parallelFor(int((h + 15) / 16), [&](int c) {
                for (u32 y = u32(c) * 16; y < h && y < u32(c + 1) * 16; y++) {
                    const u32* row = (const u32*)(src + size_t(y * sc) * m.RowPitch);
                    for (u32 x = 0; x < w; x++) {
                        const u32 v = row[x * sc];
                        u8* p = dst + (s.linear ? (y * w + x) * bpp : tiledOffset(x, y, w, bpp));
                        if (bpp == 2) {
                            const u32 d = (v & 0xFFFFFF) >> 8;
                            p[0] = u8(d), p[1] = u8(d >> 8);
                        } else {
                            p[0] = u8(v), p[1] = u8(v >> 8), p[2] = u8(v >> 16);
                            if (bpp == 4) p[3] = u8(v >> 24);
                        }
                    }
                }
            });
        } else {
            const u32 xf = colorToTransfer(s.format), bpp = colorBytes(s.format);
            parallelFor(int((h + 15) / 16), [&](int c) {
                for (u32 y = u32(c) * 16; y < h && y < u32(c + 1) * 16; y++) {
                    const u8* row = src + size_t(y * sc) * m.RowPitch;
                    for (u32 x = 0; x < w; x++) {
                        const u8* q = row + size_t(x) * sc * 4;
                        encodeTransfer(dst + (s.linear ? (y * w + x) * bpp : tiledOffset(x, y, w, bpp)), xf, Color{q[0], q[1], q[2], q[3]});
                    }
                }
            });
        }
        ctx->Unmap(s.staging.get(), 0);
        if (!s.stale.empty()) {  // only where this picture is still the newest
            u32 at = s.addr;
            const u32 end = s.addr + s.bytes;
            for (auto& r : s.stale) {
                const u32 a = std::max(r.first, s.addr), b = std::min(r.second, end);
                if (a >= b) continue;
                if (a > at) memcpy(memory::ptr(at), partial.data() + (at - s.addr), a - at);
                at = std::max(at, b);
            }
            if (at < end) memcpy(memory::ptr(at), partial.data() + (at - s.addr), end - at);
            if (!s.covered.empty()) {  // pixels that copies wrote after the picture went stale
                const u32 bpp = s.bpp();
                for (auto& r : s.stale) {
                    const u32 a = std::max(r.first, s.addr), b = std::min(r.second, end);
                    for (u32 p = (a - s.addr) / bpp; p < (b - s.addr + bpp - 1) / bpp && p < s.covered.size(); p++)
                        if (s.covered[p]) memcpy(memory::ptr(s.addr + p * bpp), partial.data() + p * bpp, bpp);
                }
            }
        }
        if (s.stale.empty()) s.memNewer = false;
        textureMemoryChanged(s.addr, s.bytes);
    }

    static void markStale(Surface& s, u32 a, u32 b) {
        if (s.stale.empty()) s.staleFromCpu = false;
        addRange(s.stale, a, b);
        if (!s.covered.empty()) {
            const u32 bpp = s.bpp();
            for (u32 p = (a - s.addr) / bpp; p < (b - s.addr + bpp - 1) / bpp && p < s.covered.size(); p++) s.covered[p] = false;
        }
    }

    // Makes the card's picture right before it is drawn into or read: what others wrote over it comes through memory.
    // A render target about to be drawn into: where only other pictures wrote over it, what is there is the leftover
    // of other passes that games draw over anyway; reading it back would stall the card for nothing.
    void prepareTarget(Surface& s) {
        if (!s.stale.empty() && !s.staleFromCpu && !s.memNewer) s.stale.clear(), s.covered.clear();
        prepare(s);
    }

    void prepare(Surface& s) {
        s.used = ++useClock;
        if (!s.stale.empty()) {
            why = "readback of what is over a stale picture";
            for (auto r : std::vector<std::pair<u32, u32>>(s.stale)) syncOthers(r.first, r.second - r.first, &s);
            why = "readback of a stale picture's rest";
            if (s.gpuNewer) readback(s);
            why = "readback";
            s.stale.clear();
            s.covered.clear();
            s.staleFromCpu = false;
            s.gpuNewer = false, s.memNewer = true;
        }
        if (s.memNewer) {
            why = "readback before an upload";
            syncOthers(s.addr, s.bytes, &s);
            why = "readback";
            upload(s);
        }
    }

    void syncOthers(u32 addr, u32 size, const Surface* except) {
        for (auto& o : surfaces) {
            if (o.get() == except || !o->gpuNewer || !overlaps(addr, size, o->addr, o->bytes)) continue;
            if (rangeCovered(o->stale, std::max(addr, o->addr), std::min(addr + size, o->addr + o->bytes))) continue;
            readback(*o);
        }
    }

    // After the card wrote [a, b) of one or more pictures: every other picture there is out of date in that range.
    void wrote(std::initializer_list<Surface*> written, u32 a, u32 b) {
        for (auto& o : surfaces) {
            bool self = false;
            for (Surface* w : written) self |= w == o.get();
            if (self || !overlaps(a, b - a, o->addr, o->bytes)) continue;
            markStale(*o, std::max(a, o->addr), std::min(b, o->addr + o->bytes));
            if (rangeCovered(o->stale, o->addr, o->addr + o->bytes)) o->gpuNewer = false;  // nothing of it is left
        }
        for (Surface* w : written)
            if (w) w->gpuNewer = true, w->used = ++useClock;
    }
    u64 useClock = 0;
    const char* why = "readback";
    u32 scale = 1;  // the multiple of the 3DS resolution new pictures are drawn at
    bool scaleLogged = false;  // (the first scale is logged too, also when it is 1x)

    // A new resolution: the pictures go back into memory and are made again at the new size when next used.
    void applyScale() {
        const int wanted = g_wantedScale.load();
        const u32 asked = std::clamp<u32>(u32(wanted & 0xFF), 1, 8);
        const u32 want = wanted & kFitWindow ? std::min(asked, fitCap(decideTier(dev.get()))) : asked;
        if (want == scale && scaleLogged) return;
        if (want != scale) {
            for (auto& sp : surfaces) readback(*sp);
            surfaces.clear();
            scale = want;
        }
        scaleLogged = true;
        if (want < asked) logf("gpu: drawing at %u x the 3DS resolution (the window would take %u x, more than this PC's tier draws)", scale, asked);
        else logf("gpu: drawing at %u x the 3DS resolution", scale);
    }

    // Each pixel as sc x sc pixels (memory holds the pictures at the 3DS resolution).
    static void expand(std::vector<u32>& px, u32 w, u32 h, u32 sc) {
        if (sc <= 1) return;
        std::vector<u32> big(size_t(w) * sc * h * sc);
        for (u32 y = 0; y < h * sc; y++)
            for (u32 x = 0; x < w * sc; x++) big[size_t(y) * w * sc + x] = px[size_t(y / sc) * w + x / sc];
        px.swap(big);
    }

    void upload(Surface& s) {
        if (!s.memNewer) return;
        s.memNewer = false;
        if (!memory::isMapped(s.addr) || !memory::isMapped(s.addr + s.bytes - 1)) return;
        reason("upload", s.addr, s.width << 16 | s.height, u32(s.depth) << 8 | u32(s.linear));
        struct T { std::chrono::steady_clock::time_point t; double& sum; ~T() { sum += std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count(); } } tm{std::chrono::steady_clock::now(), uploadSeconds};
        const u8* src = memory::ptr(s.addr);
        const u32 w = s.width, h = s.height;
        std::vector<u32> pixels(size_t(w) * h);
        if (s.depth) {
            const u32 bpp = s.format == 0 ? 2 : s.format == 3 ? 4 : 3;
            parallelFor(int((h + 15) / 16), [&](int c) {
                for (u32 y = u32(c) * 16; y < h && y < u32(c + 1) * 16; y++)
                    for (u32 x = 0; x < w; x++) {
                        const u8* p = src + (s.linear ? (y * w + x) * bpp : tiledOffset(x, y, w, bpp));
                        u32 v;
                        if (bpp == 2) v = u32(p[0] | p[1] << 8) << 8 | (u32(p[1]) & 0);
                        else v = u32(p[0] | p[1] << 8 | p[2] << 16) | (bpp == 4 ? u32(p[3]) << 24 : 0);
                        pixels[size_t(y) * w + x] = v;
                    }
            });
            if (!depthCopies) {  // feature level 10_0 can only clear a depth buffer, not copy into it
                if (std::all_of(pixels.begin(), pixels.end(), [&](u32 v) { return v == pixels[0]; })) {
                    ctx->ClearDepthStencilView(s.dsv.get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, float(pixels[0] & 0xFFFFFF) / 16777215.0f,
                                               u8(pixels[0] >> 24));
                } else {
                    static bool logged = false;
                    if (!logged) logged = true, logf("gpu: a depth buffer from memory is not loaded at feature level 10_0 (only uniform ones are)");
                }
                return;
            }
            expand(pixels, w, h, s.sc);
            ctx->UpdateSubresource(s.upload.get(), 0, nullptr, pixels.data(), w * s.sc * 4, 0);
            ctx->CopyResource(s.tex.get(), s.upload.get());
        } else {
            s.planesValid = s.planesNewer = false;
            const u32 xf = colorToTransfer(s.format), bpp = colorBytes(s.format);
            parallelFor(int((h + 15) / 16), [&](int c) {
                for (u32 y = u32(c) * 16; y < h && y < u32(c + 1) * 16; y++)
                    for (u32 x = 0; x < w; x++) {
                        const Color cl = decodeTransfer(src + (s.linear ? (y * w + x) * bpp : tiledOffset(x, y, w, bpp)), xf);
                        pixels[size_t(y) * w + x] = u32(cl.r) | u32(cl.g) << 8 | u32(cl.b) << 16 | u32(cl.a) << 24;
                    }
            });
            expand(pixels, w, h, s.sc);
            ctx->UpdateSubresource(s.tex.get(), 0, nullptr, pixels.data(), w * s.sc * 4, 0);
        }
    }

    Surface* surface(u32 addr, u32 w, u32 h, u32 format, bool depth, bool linear = false, bool overwrite = false) {
        const u32 bpp = depth ? (format == 0 ? 2 : format == 3 ? 4 : 3) : colorBytes(format);
        const u32 bytes = w * h * bpp;
        for (auto& s : surfaces)
            if (s->addr == addr && s->width == w && s->height == h && s->format == format && s->depth == depth && s->linear == linear) {
                s->used = ++useClock;
                return s.get();
            }
        // Pictures at the same addresses stay (the newer one wins where they overlap); only the least recently used
        // go when there are too many.
        (void)overwrite;
        while (surfaces.size() >= 40) {
            size_t old = 0;
            for (size_t k = 1; k < surfaces.size(); k++)
                if (surfaces[k]->used < surfaces[old]->used) old = k;
            readback(*surfaces[old]);
            surfaces.erase(surfaces.begin() + long(old));
        }
        auto s = std::make_unique<Surface>();
        s->used = ++useClock;
        s->addr = addr, s->width = w, s->height = h, s->format = format, s->depth = depth, s->bytes = bytes, s->linear = linear;
        s->sc = scale;
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w * scale, td.Height = h * scale, td.MipLevels = 1, td.ArraySize = 1;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        if (depth) {
            td.Format = DXGI_FORMAT_R24G8_TYPELESS;
            td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
            if (FAILED(dev->CreateTexture2D(&td, nullptr, s->tex.put()))) return nullptr;
            D3D11_DEPTH_STENCIL_VIEW_DESC dd{};
            dd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
            dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
            dev->CreateDepthStencilView(s->tex.get(), &dd, s->dsv.put());
            td.BindFlags = 0;
            dev->CreateTexture2D(&td, nullptr, s->upload.put());
        } else {
            // Typeless, so the shadow pass can also see it as 32-bit words (an R32_UINT view of RGBA8 is allowed), or
            // pack its planes into it as R8G8B8A8_UINT.
            td.Format = shadowMode != kShadowOff ? DXGI_FORMAT_R8G8B8A8_TYPELESS : DXGI_FORMAT_R8G8B8A8_UNORM;
            td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | (shadowMode == kShadowUav ? D3D11_BIND_UNORDERED_ACCESS : 0);
            if (FAILED(dev->CreateTexture2D(&td, nullptr, s->tex.put()))) return nullptr;
            D3D11_RENDER_TARGET_VIEW_DESC rd{};
            rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            dev->CreateRenderTargetView(s->tex.get(), &rd, s->rtv.put());
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sd.Texture2D.MipLevels = 1;
            dev->CreateShaderResourceView(s->tex.get(), &sd, s->srv.put());
        }
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        dev->CreateTexture2D(&td, nullptr, s->staging.put());
        surfaces.push_back(std::move(s));
        return surfaces.back().get();
    }

    Surface* colorSurfaceAt(u32 addr, u32 w, u32 h) {
        for (auto& s : surfaces)
            if (!s->depth && !s->linear && s->addr == addr && s->width == w && s->height == h) return s.get();
        return nullptr;
    }
    bool hasSurface(u32 addr, u32 w, u32 h) override {
        Surface* s = colorSurfaceAt(addr, w, h);
        return s && (s->gpuNewer || !s->memNewer);
    }

    void syncToMemory(u32 addr, u32 size) override {
        why = "readback for the CPU";
        syncOthers(addr, size, nullptr);
        why = "readback";
    }
    void discard(u32 addr, u32 size) override {
        for (auto& s : surfaces)
            if (s->addr >= addr && s->addr + s->bytes <= addr + size) s->gpuNewer = false, s->memNewer = true, s->stale.clear(), s->covered.clear();
            else if (overlaps(addr, size, s->addr, s->bytes)) {
                if (s->gpuNewer) markStale(*s, std::max(addr, s->addr), std::min(addr + size, s->addr + s->bytes)), s->staleFromCpu = true;
                else s->memNewer = true;
            }
    }

    // A picture for memory the CPU side holds: made on the card from memory (cheap), unless the card has a
    // different picture of it that must be written back first.
    Surface* fromMemory(u32 addr, u32 w, u32 h, u32 format, bool linear) {
        Surface* s = surface(addr, w, h, format, false, linear);
        if (s) prepare(*s);
        return s;
    }

    void memoryChanged(u32 addr, u32 size) override {
        for (auto& s : surfaces)
            if (overlaps(addr, size, s->addr, s->bytes)) {
                if (s->gpuNewer) markStale(*s, std::max(addr, s->addr), std::min(addr + size, s->addr + s->bytes)), s->staleFromCpu = true;
                else s->memNewer = true;
            }
    }

    bool useVertexShader(u64 key) override {
        static const bool cpuVertices = getenv("GM_CPU_VERTICES") != nullptr;
        if (cpuVertices) return false;
        auto it = shaders.find(key);
        if (it != shaders.end()) return it->second.job ? vertexShaderReady(key, it->second) : it->second.ok;
        VsEntry& e = shaders[key];
        // Translated first (cheap): the cache file is named after the whole HLSL source and how it is compiled, so a
        // changed translator or template never reuses old code. Kept beside the saves (made from the game: local only).
        std::string body;
        if (!translateVertexShader(body)) {
            logf("gpu: a vertex shader program stays on the CPU (it cannot be translated)");
            return false;
        }
        auto job = std::make_shared<VsJob>();
        job->src = std::string(kVsPrefix) + body + kVsSuffix;
        char name[64];
        snprintf(name, sizeof name, "%016llX-%016llX.cso", (unsigned long long)key, (unsigned long long)shaderHash(job->src, VsJob::kTarget, VsJob::kFlags));
        job->name = name;
        job->shader = job->name.substr(0, 16);
        job->dir = shaderCacheDir();
        dev->AddRef();
        job->dev.p = dev.get();
        e.job = job;
        // The compile takes seconds, so the game does not wait for it: the CPU draws until it is done. GM_SHADER_SYNC=1
        // waits as before (the same pictures in every run, for tests).
        static const bool sync = getenv("GM_SHADER_SYNC") && atoi(getenv("GM_SHADER_SYNC")) != 0;
        if (sync) {
            job->run();
            return vertexShaderReady(key, e);
        }
        ShaderCompiler::add(std::move(job));
        e.cpuDraws = 1;
        logf("gpu: vertex shader %016llX is made ready in the background; its draws use the CPU until then", (unsigned long long)key);
        return false;
    }

    // Whether a vertex shader's job is done, and then its result: on the card from now on, or on the CPU for good.
    bool vertexShaderReady(u64 key, VsEntry& e) {
        VsJob& j = *e.job;
        if (!j.done.load(std::memory_order_acquire)) {
            e.cpuDraws++;
            return false;
        }
        char waited[96] = "";
        if (e.cpuDraws)
            snprintf(waited, sizeof waited, "; on the card after %llu ms, %llu draws on the CPU until then", msSince(j.queued), (unsigned long long)e.cpuDraws);
        if (j.failed) {
            logf("gpu: vertex shader translation does not compile: %.600s", j.errors.c_str());
            if (getenv("GM_SHADER_DUMP"))
                if (FILE* f = _wfopen((kernel::dataFolder() / "failed_vs.hlsl").c_str(), L"wb")) fwrite(j.src.data(), 1, j.src.size(), f), fclose(f);
        } else if (j.fromCache) {
            logf("gpu: vertex shader %016llX from the shader cache%s", (unsigned long long)key, waited);
        } else {
            logf("gpu: vertex shader %016llX translated for the graphics card (%zu bytes of HLSL, compiled in %llu ms%s)", (unsigned long long)key,
                 j.src.size(), j.compileMs, waited);
        }
        e.ok = bool(j.vs);
        e.vs = std::move(j.vs);
        e.code = std::move(j.code);
        e.job.reset();
        return e.ok;
    }

    // ---- GSP operations on the card ----

    static bool current(const Surface& s) { return s.gpuNewer || !s.memNewer; }

    bool memoryFill(u32 start, u32 end, u32 value, u32 width) override {
        struct Log {
            D3D11Renderer* r;
            u32 s, e, w;
            bool done = false;
            ~Log() {
                if (!done) {
                u32 info = 0xFFFFFFFF;
                for (auto& sp : r->surfaces)
                    if (sp->addr == s) info = sp->bytes ^ (u32(sp->linear) << 31) ^ (u32(sp->depth) << 30) ^ (sp->bpp() << 24);
                r->reason("fill", s, e, info);
            }
            }
        } lg{this, start, end, width};
        // A fill of a whole render target is a clear.
        Surface* hit = nullptr;
        for (auto& sp : surfaces) {
            Surface& s = *sp;
            if (s.addr != start || s.addr + s.bytes != end || s.linear) continue;
            if (!hit || s.used > hit->used) hit = &s;
        }
        if (!hit || !clear(*hit, value, width)) return false;
        hit->stale.clear();
        hit->covered.clear();
        hit->memNewer = false;
        wrote({hit}, start, end);
        textureMemoryChanged(start, end - start);
        lg.done = true;
        return true;
    }

    void filled(u32 start, u32 end, u32 value, u32 width) override {
        for (auto& sp : surfaces) {
            Surface& s = *sp;
            if (s.addr < start || s.addr + s.bytes > end || !s.memNewer || s.gpuNewer) continue;
            if ((s.addr - start) % (width == 0 ? 2 : width == 1 ? 3 : 4)) continue;
            if (clear(s, value, width)) s.memNewer = false, s.stale.clear(), s.covered.clear();
        }
    }

    bool clear(Surface& s, u32 value, u32 width) {
        {
            const u32 bpp = s.bpp();
            if (!((width == 0 && bpp == 2) || (width == 1 && bpp == 3) || (width >= 2 && bpp == 4))) return false;
            if (s.depth) {
                float depth;
                u8 stencil = 0;
                if (bpp == 2) depth = float(value & 0xFFFF) / 65535.0f;
                else depth = float(value & 0xFFFFFF) / 16777215.0f, stencil = u8(value >> 24);
                ctx->ClearDepthStencilView(s.dsv.get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, depth, stencil);
            } else {
                u8 bytes[4] = {u8(value), u8(value >> 8), u8(value >> 16), u8(value >> 24)};
                const Color c = decodeTransfer(bytes, colorToTransfer(s.format));
                const float rgba[4] = {c.r / 255.0f, c.g / 255.0f, c.b / 255.0f, c.a / 255.0f};
                ctx->ClearRenderTargetView(s.rtv.get(), rgba);
                if (s.zPlane) {  // a shadow map's planes take the same value (depth from G/B/A, penumbra from R)
                    const float z[4] = {float(u32(c.g) | u32(c.b) << 8 | u32(c.a) << 16)}, pen[4] = {float(c.r)};
                    ctx->ClearRenderTargetView(s.zRtv.get(), z);
                    ctx->ClearRenderTargetView(s.sRtv.get(), pen);
                    s.planesValid = true, s.planesNewer = false;
                }
            }
            return true;
        }
    }

    int logReasons = 0;
    double readbackSeconds = 0, uploadSeconds = 0;
    std::map<std::string, u64> reasons;
    void reason(const char* what, u32 a, u32 b, u32 c) {
        char k[160];
        snprintf(k, sizeof k, "%s %08X %08X %08X", what, a, b, c);
        reasons[k]++;
    }
    std::string report() override {
        std::vector<std::pair<u64, std::string>> v;
        for (auto& [k, n] : reasons) v.push_back({n, k});
        std::sort(v.rbegin(), v.rend());
        char head[96];
        snprintf(head, sizeof head, "GPU work done on the CPU (readbacks %.1f s, uploads %.1f s):\n", readbackSeconds, uploadSeconds);
        std::string r = head;
        for (size_t i = 0; i < v.size() && i < 20; i++) r += "  " + std::to_string(v[i].first) + "x " + v[i].second + "\n";
        return r;
    }

    bool displayTransfer(u32 in, u32 out, u32 inDims, u32 outDims, u32 flags) override {
        const u32 inW = inDims & 0xFFFF, inH = inDims >> 16;
        u32 outW = outDims & 0xFFFF, outH = outDims >> 16;
        const bool flip = flags & 1, inputLinear = flags & 2, noSwizzle = flags & 0x20;
        const u32 inFmt = flags >> 8 & 7, outFmt = flags >> 12 & 7, scaling = flags >> 24 & 3;
        if (flags & 8 || inFmt > 4 || outFmt > 4) return false;
        static const u32 kToColor[5] = {kCfRGBA8, kCfRGB8, kCfRGB565, kCfRGB5A1, kCfRGBA4};
        Surface* src = nullptr;
        for (auto& sp : surfaces)
            if (!sp->depth && sp->addr == in && sp->width == inW && sp->height == inH && sp->linear == inputLinear && colorToTransfer(sp->format) == inFmt)
                src = sp.get();
        if (src) prepare(*src);
        else if (memory::isMapped(in) && memory::isMapped(in + inW * inH * transferBytes(inFmt) - 1))
            src = fromMemory(in, inW, inH, kToColor[inFmt], inputLinear);
        if (!src) {
            for (auto& sp : surfaces)
                if (sp->addr == in) reason("transfer: surface at source differs", in, sp->width << 16 | sp->height, u32(sp->linear) << 8 | sp->format << 4 | current(*sp));
            reason("transfer: no source surface", in, inDims, flags);
            static int listed = 0;
            if (listed > 0) {
                listed--;
                for (auto& sp : surfaces) logf("    surface %08X %ux%u fmt %u %s %s gpuNewer %d memNewer %d", sp->addr, sp->width, sp->height, sp->format, sp->depth ? "depth" : "color", sp->linear ? "linear" : "tiled", sp->gpuNewer, sp->memNewer);
            }
            return false;
        }
        const u32 sx = scaling >= 1 ? 1 : 0, sy = scaling == 2 ? 1 : 0;
        outW >>= sx, outH >>= sy;
        const bool outTiled = (inputLinear && !noSwizzle) || (!inputLinear && noSwizzle);
        Surface* dst = surface(out, outW, outH, kToColor[outFmt], false, !outTiled, true);
        if (!dst || dst == src || dst->sc != src->sc) return false;
        packPlanes(*src);
        dst->planesValid = dst->planesNewer = false;  // (drawn over whole)
        ensureTransferShader();
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(ctx->Map(transferCb.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            const s32 p[4] = {s32(sx), s32(sy), s32(flip ? outH * dst->sc : 0), (outFmt == 1 || outFmt == 2) ? 1 : 0};
            memcpy(m.pData, p, 16);
            ctx->Unmap(transferCb.get(), 0);
        }
        ID3D11RenderTargetView* rtv[] = {dst->rtv.get()};
        ctx->OMSetRenderTargets(1, rtv, nullptr);
        D3D11_VIEWPORT vp{0, 0, float(outW * dst->sc), float(outH * dst->sc), 0, 1};
        ctx->RSSetViewports(1, &vp);
        D3D11_RECT sc{0, 0, LONG(outW * dst->sc), LONG(outH * dst->sc)};
        ctx->RSSetScissorRects(1, &sc);
        ctx->RSSetState(raster.get());
        ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
        ctx->OMSetDepthStencilState(noDepth.get(), 0);
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(fullVs.get(), nullptr, 0);
        ctx->PSSetShader(transferPs.get(), nullptr, 0);
        ID3D11Buffer* cb[] = {transferCb.get()};
        ctx->PSSetConstantBuffers(0, 1, cb);
        ID3D11ShaderResourceView* srv[] = {src->srv.get()};
        ctx->PSSetShaderResources(0, 1, srv);
        ctx->Draw(3, 0);
        ID3D11ShaderResourceView* none[] = {nullptr};
        ctx->PSSetShaderResources(0, 1, none);
        ID3D11RenderTargetView* nrtv[] = {nullptr};
        ctx->OMSetRenderTargets(1, nrtv, nullptr);
        dst->memNewer = false;
        dst->stale.clear();
        dst->covered.clear();
        wrote({dst}, dst->addr, dst->addr + dst->bytes);
        textureMemoryChanged(out, dst->bytes);
        return true;
    }

    bool textureCopy(u32 in, u32 out, u32 size, u32 inDims, u32 outDims) override {
        const u32 inW = (inDims & 0xFFFF) * 16, inGap = (inDims >> 16) * 16, outW = (outDims & 0xFFFF) * 16, outGap = (outDims >> 16) * 16;
        if (!inW || !outW || inW != outW || !size || size % inW) return false;
        const u32 inStride = inW + inGap, outStride = outW + outGap, rows = size / inW;
        // A copy of a whole drawn (tiled) picture without gaps, as the game makes of the lower screen in the front
        // garden to draw with it as a texture: the same picture at `out`, copied on the card. (Through memory it
        // meant a readback and an upload at the drawing scale every frame, most of a frame's time at 5x.)
        if (!inGap && !outGap && !overlaps(in, size, out, size)) {
            Surface* whole = nullptr;
            for (auto& sp : surfaces)
                if (!sp->depth && !sp->linear && sp->addr == in && sp->bytes == size && current(*sp) && (!whole || sp->used > whole->used)) whole = sp.get();
            if (whole) {
                prepare(*whole);
                Surface* dst = surface(out, whole->width, whole->height, whole->format, false, false);
                if (dst && dst != whole && dst->sc == whole->sc && whole->tex && dst->tex) {
                    packPlanes(*whole);
                    ctx->CopyResource(dst->tex.get(), whole->tex.get());
                    dst->planesValid = dst->planesNewer = false;
                    dst->memNewer = false;
                    dst->stale.clear();
                    dst->covered.clear();
                    dst->staleFromCpu = false;
                    wrote({dst}, out, out + size);
                    textureMemoryChanged(out, size);
                    return true;
                }
            }
        }
        Surface* src = nullptr;
        for (auto& sp : surfaces)
            if (!sp->depth && sp->linear && in >= sp->addr && in < sp->addr + sp->bytes && sp->width * sp->bpp() == inStride) src = sp.get();
        if (src) prepare(*src);
        if (!src) {
            reason("copy: no source surface", in, inDims, size);
            return false;
        }
        const u32 bpp = src->bpp(), offIn = in - src->addr;
        if (inW % bpp || (offIn % inStride) % bpp || outStride % bpp) return false;
        const u32 srcX = (offIn % inStride) / bpp, srcY = offIn / inStride, w = inW / bpp;
        if (srcX + w > src->width || srcY + rows > src->height) return false;
        Surface* dst = nullptr;
        for (auto& sp : surfaces)
            if (!sp->depth && sp->linear && out >= sp->addr && out < sp->addr + sp->bytes && sp->width * sp->bpp() == outStride && sp->format == src->format)
                dst = sp.get();
        if (!dst) {
            dst = surface(out, outStride / bpp, rows, src->format, false, true);
            if (!dst) return false;
            dst->memNewer = true;
        }
        if (dst == src) return false;
        const u32 offOut = out - dst->addr;
        if ((offOut % outStride) % bpp) return false;
        const u32 dstX = (offOut % outStride) / bpp, dstY = offOut / outStride;
        if (dstX + w > dst->width || dstY + rows > dst->height) return false;
        // A stale picture that copies write piece by piece needs no readback when they end up covering what is stale.
        const bool track = !dst->stale.empty() && !dst->memNewer;
        if (track) {
            if (dst->covered.empty()) dst->covered.assign(size_t(dst->width) * dst->height, false);
            dst->used = ++useClock;
        } else {
            prepare(*dst);
        }
        if (dst->sc != src->sc) return false;
        packPlanes(*src);
        packPlanes(*dst);  // (written only in part)
        dst->planesValid = false;
        const u32 k = src->sc;
        const D3D11_BOX box{srcX * k, srcY * k, 0, (srcX + w) * k, (srcY + rows) * k, 1};
        ctx->CopySubresourceRegion(dst->tex.get(), 0, dstX * k, dstY * k, 0, src->tex.get(), 0, &box);
        if (track) {
            for (u32 y = dstY; y < dstY + rows; y++)
                for (u32 x = dstX; x < dstX + w; x++) dst->covered[size_t(y) * dst->width + x] = true;
            bool all = true;
            for (auto& r : dst->stale) {
                const u32 a = std::max(r.first, dst->addr), b = std::min(r.second, dst->addr + dst->bytes);
                for (u32 p = (a - dst->addr) / bpp; all && p < (b - dst->addr + bpp - 1) / bpp && p < dst->covered.size(); p++) all = dst->covered[p];
            }
            if (all) dst->stale.clear(), dst->covered.clear();
        }
        wrote({dst}, out, out + rows * outStride);
        textureMemoryChanged(out, rows * outStride);
        return true;
    }

    // The screens straight from the card, one frame late so the card is never waited for. The card turns the picture
    // upright first (each framebuffer line is one column of the screen), so the processor only copies whole lines:
    // at 5x that took the picture from about 5 ms a frame down to a copy.
    struct ScreenCopy {
        Com<ID3D11Texture2D> upright;
        Com<ID3D11RenderTargetView> rtv;
        Com<ID3D11Texture2D> staging[2];
        u32 w = 0, h = 0;
        bool onCard = false;
        int next = 0;
        bool filled[2] = {};
    } screenCopies[2];
    Com<ID3D11PixelShader> uprightPs;
    Com<ID3D11Buffer> uprightCb;
    bool uprightTried = false;

    bool ensureUprightShader() {
        if (uprightTried) return uprightPs && uprightCb && fullVs;
        uprightTried = true;
        ensureTransferShader();
        static const char* const kSrc = R"HLSL(
Texture2D src : register(t0);
cbuffer U : register(b0) { int4 u; };   // x: the first framebuffer line, y: the line's length (both at the drawing scale)
float4 psUpright(float4 pos : SV_Position) : SV_Target {
    float4 c = src.Load(int3(u.y - 1 - (int)pos.y, u.x + (int)pos.x, 0));
    c.a = 1;
    return c;
}
)HLSL";
        fixedShader(kSrc, "upright", nullptr, "psUpright", "ps_4_0", 0, [&](const std::vector<u8>& c) {
            return SUCCEEDED(dev->CreatePixelShader(c.data(), c.size(), nullptr, uprightPs.put()));
        });
        D3D11_BUFFER_DESC cb{};
        cb.ByteWidth = 16;
        cb.Usage = D3D11_USAGE_DYNAMIC;
        cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        dev->CreateBuffer(&cb, nullptr, uprightCb.put());
        return uprightPs && uprightCb && fullVs;
    }

    bool screenPicture(int screen, u32 addr, u32 stride, u32 fmt, u32 columns, std::vector<u32>& rgba, int& width, int& height) override {
        if (screen < 0 || screen > 1) return false;
        Surface* s = nullptr;
        for (auto& sp : surfaces)
            if (!sp->depth && sp->linear && sp->width * sp->bpp() == stride && colorToTransfer(sp->format) == fmt && addr >= sp->addr &&
                addr + stride * columns <= sp->addr + sp->bytes && (addr - sp->addr) % stride == 0 && sp->width >= 240)
                s = sp.get();
        if (!s || s->memNewer) return false;
        for (auto& r : s->stale)
            if (overlaps(addr, stride * columns, r.first, r.second - r.first)) return false;
        const u32 sc = s->sc, v0 = (addr - s->addr) / stride, w = 240 * sc, h = columns * sc;
        ScreenCopy& c = screenCopies[screen];
        const bool onCard = s->srv && ensureUprightShader();
        if (c.w != w || c.h != h || c.onCard != onCard) {
            c = ScreenCopy{};
            D3D11_TEXTURE2D_DESC td{};
            td.Width = onCard ? h : w, td.Height = onCard ? w : h, td.MipLevels = 1, td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            td.SampleDesc.Count = 1;
            if (onCard) {
                td.Usage = D3D11_USAGE_DEFAULT;
                td.BindFlags = D3D11_BIND_RENDER_TARGET;
                if (FAILED(dev->CreateTexture2D(&td, nullptr, c.upright.put())) || FAILED(dev->CreateRenderTargetView(c.upright.get(), nullptr, c.rtv.put())))
                    return false;
                td.BindFlags = 0;
            }
            td.Usage = D3D11_USAGE_STAGING;
            td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            for (auto& t : c.staging)
                if (FAILED(dev->CreateTexture2D(&td, nullptr, t.put()))) return false;
            c.w = w, c.h = h, c.onCard = onCard;
        }
        const int cur = c.next;
        packPlanes(*s);
        if (c.onCard) {
            D3D11_MAPPED_SUBRESOURCE cm;
            if (SUCCEEDED(ctx->Map(uprightCb.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &cm))) {
                const s32 p[4] = {s32(v0 * sc), s32(w), 0, 0};
                memcpy(cm.pData, p, 16);
                ctx->Unmap(uprightCb.get(), 0);
            }
            ID3D11RenderTargetView* rtv[] = {c.rtv.get()};
            ctx->OMSetRenderTargets(1, rtv, nullptr);
            D3D11_VIEWPORT vp{0, 0, float(h), float(w), 0, 1};
            ctx->RSSetViewports(1, &vp);
            D3D11_RECT r{0, 0, LONG(h), LONG(w)};
            ctx->RSSetScissorRects(1, &r);
            ctx->RSSetState(raster.get());
            ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
            ctx->OMSetDepthStencilState(noDepth.get(), 0);
            ctx->IASetInputLayout(nullptr);
            ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ctx->VSSetShader(fullVs.get(), nullptr, 0);
            ctx->PSSetShader(uprightPs.get(), nullptr, 0);
            ID3D11Buffer* cb[] = {uprightCb.get()};
            ctx->PSSetConstantBuffers(0, 1, cb);
            ID3D11ShaderResourceView* srv[] = {s->srv.get()};
            ctx->PSSetShaderResources(0, 1, srv);
            ctx->Draw(3, 0);
            ID3D11ShaderResourceView* none[] = {nullptr};
            ctx->PSSetShaderResources(0, 1, none);
            ID3D11RenderTargetView* nrtv[] = {nullptr};
            ctx->OMSetRenderTargets(1, nrtv, nullptr);
            ctx->CopyResource(c.staging[cur].get(), c.upright.get());
        } else {
            const D3D11_BOX box{0, v0 * sc, 0, w, v0 * sc + h, 1};
            ctx->CopySubresourceRegion(c.staging[cur].get(), 0, 0, 0, 0, s->tex.get(), 0, &box);
        }
        c.filled[cur] = true;
        c.next ^= 1;
        const int show = c.filled[cur ^ 1] ? cur ^ 1 : cur;  // last frame's copy, which the card has finished
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(ctx->Map(c.staging[show].get(), 0, D3D11_MAP_READ, 0, &m))) return false;
        // Turned as the LCD is mounted: each line of the framebuffer is one column of the picture, bottom to top.
        width = int(h), height = int(w);
        rgba.resize(size_t(width) * height);
        const u8* src = (const u8*)m.pData;
        if (c.onCard) {  // already upright: whole lines
            parallelFor(int((w + 63) / 64), [&](int part) {
                for (u32 y = u32(part) * 64; y < w && y < u32(part + 1) * 64; y++)
                    memcpy(&rgba[size_t(y) * width], src + size_t(y) * m.RowPitch, size_t(width) * 4);
            });
        } else {
            parallelFor(int((h + 63) / 64), [&](int part) {
                for (u32 v = u32(part) * 64; v < h && v < u32(part + 1) * 64; v++) {
                    const u32* line = (const u32*)(src + size_t(v) * m.RowPitch);
                    for (u32 u = 0; u < w; u++) rgba[size_t(w - 1 - u) * width + v] = line[u] | 0xFF000000u;
                }
            });
        }
        ctx->Unmap(c.staging[show].get(), 0);
        return true;
    }

    // At the end of each frame: the frame goes to the card, and the game waits while the card is more than two frames
    // behind (reading the screens back waits for it anyway). Without it (gmrun without --screens), each update of the
    // constants of the vertex shader from the background compile waited in the driver: drawing took 15-50x as long.
    Com<ID3D11Query> frameQueries[2];
    int frameNext = 0;
    bool waitTrouble = false, queryTrouble = false;  // (each logged once)
    void frameEnd() {
        Com<ID3D11Query>& q = frameQueries[frameNext];
        frameNext ^= 1;
        if (q) {
            HRESULT hr;
            while ((hr = ctx->GetData(q.get(), nullptr, 0, 0)) == S_FALSE) SwitchToThread();
            if (FAILED(hr) && !waitTrouble) {
                waitTrouble = true;
                logf("gpu: the card does not answer any more (%08X, removed because of %08X)", unsigned(hr), unsigned(dev->GetDeviceRemovedReason()));
            }
        } else {
            const D3D11_QUERY_DESC qd{D3D11_QUERY_EVENT, 0};
            if (const HRESULT hr = dev->CreateQuery(&qd, q.put()); FAILED(hr) && !queryTrouble) {
                queryTrouble = true;
                logf("gpu: no event query (%08X, device state %08X): the game does not wait for the card at the end of a frame", unsigned(hr),
                     unsigned(dev->GetDeviceRemovedReason()));
            }
        }
        if (q) ctx->End(q.get());
        ctx->Flush();
    }

    // GM_VS_CHECK: runs the translated vertex shader over the first vertices into a buffer and compares its outputs
    // with the CPU's (the current input assembler and constant state are the draw's).
    Com<ID3D11Buffer> soBuffer, soStaging;
    int checkLogs = 60;
    void checkVertexShader(const GpuDraw& g) {
        VsEntry& e = shaders[g.shader];
        if (!e.so) {
            const D3D11_SO_DECLARATION_ENTRY decl[] = {
                {0, "SV_POSITION", 0, 0, 4, 0}, {0, "COLOR", 0, 0, 4, 0},    {0, "TEXCOORD", 0, 0, 4, 0},
                {0, "TEXCOORD", 1, 0, 4, 0},    {0, "TEXCOORD", 2, 0, 4, 0}, {0, "TEXCOORD", 3, 0, 4, 0},
            };
            const UINT stride = 24 * 4;
            if (FAILED(dev->CreateGeometryShaderWithStreamOutput(e.code.data(), e.code.size(), decl, 6, &stride, 1, D3D11_SO_NO_RASTERIZED_STREAM, nullptr,
                                                                 e.so.put()))) {
                logf("vs check: no stream output shader");
                return;
            }
        }
        const UINT n = UINT(g.check.size()), bytes = n * 24 * 4;
        if (!soBuffer) {
            D3D11_BUFFER_DESC bd{};
            bd.ByteWidth = 64 * 24 * 4;
            bd.Usage = D3D11_USAGE_DEFAULT;
            bd.BindFlags = D3D11_BIND_STREAM_OUTPUT;
            dev->CreateBuffer(&bd, nullptr, soBuffer.put());
            bd.Usage = D3D11_USAGE_STAGING;
            bd.BindFlags = 0;
            bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            dev->CreateBuffer(&bd, nullptr, soStaging.put());
        }
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
        ctx->GSSetShader(e.so.get(), nullptr, 0);
        ID3D11Buffer* sob[] = {soBuffer.get()};
        const UINT off[] = {0};
        ctx->SOSetTargets(1, sob, off);
        ctx->Draw(n, 0);
        ID3D11Buffer* none[] = {nullptr};
        ctx->SOSetTargets(1, none, off);
        ctx->GSSetShader(nullptr, nullptr, 0);
        ctx->IASetPrimitiveTopology(g.strip ? D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP : D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->CopyResource(soStaging.get(), soBuffer.get());
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(ctx->Map(soStaging.get(), 0, D3D11_MAP_READ, 0, &m))) return;
        const float* o = (const float*)m.pData;
        (void)bytes;
        int bad = 0;
        std::string first;
        for (UINT v = 0; v < n; v++) {
            const Vertex& c = g.check[v];
            const float* q = o + v * 24;
            const float want[24] = {c.pos[0], c.pos[1], c.pos[2] * g.depthScale + g.depthOffset * c.pos[3], c.pos[3],
                                    c.color[0], c.color[1], c.color[2], c.color[3],
                                    c.tc0[0], c.tc0[1], c.tc1[0], c.tc1[1],
                                    c.tc2[0], c.tc2[1], c.tc0w, 0,
                                    c.quat[0], c.quat[1], c.quat[2], c.quat[3],
                                    c.view[0], c.view[1], c.view[2], 0};
            static const char* const kName[6] = {"pos", "color", "tc01", "tc2w", "quat", "view"};
            for (int k = 0; k < 24; k++) {
                const float a = want[k], b = q[k];
                if (std::fabs(a - b) > 1e-3f * std::max(1.0f, std::fabs(a)) && !(std::isnan(a) && std::isnan(b))) {
                    if (!bad) {
                        char t[200];
                        snprintf(t, sizeof t, "vertex %u %s.%c cpu %g card %g", v, kName[k / 4], "xyzw"[k % 4], a, b);
                        first = t;
                    }
                    bad++;
                }
            }
        }
        ctx->Unmap(soStaging.get(), 0);
        static int checks = 0, failed = 0;
        checks++;
        failed += bad != 0;
        if (checks % 100 == 0) logf("vs check: %d draws compared, %d differ", checks, failed);
        if (bad && checkLogs > 0) {
            checkLogs--;
            logf("vs check %016llX: %u vertices, %d differences%s%s", (unsigned long long)g.shader, n, bad, bad ? ", first: " : "", first.c_str());
            if (bad && checkLogs > 40) {
                const Vertex& c = g.check[0];
                logf("  cpu  pos %g %g %g %g color %g %g %g %g tc0 %g %g quat %g %g %g %g view %g %g %g", c.pos[0], c.pos[1], c.pos[2], c.pos[3], c.color[0],
                     c.color[1], c.color[2], c.color[3], c.tc0[0], c.tc0[1], c.quat[0], c.quat[1], c.quat[2], c.quat[3], c.view[0], c.view[1], c.view[2]);
                logf("  card pos %g %g %g %g color %g %g %g %g tc0 %g %g quat %g %g %g %g view %g %g %g", o[0], o[1], o[2], o[3], o[4], o[5], o[6], o[7], o[8], o[9],
                     o[16], o[17], o[18], o[19], o[20], o[21], o[22]);
                std::string in;
                for (u32 i = 0; i < g.attrCount; i++) {
                    char t[96];
                    snprintf(t, sizeof t, " a%u->v%u(%g %g %g %g)", i, g.inRegs[i], g.vertices[i * 4], g.vertices[i * 4 + 1], g.vertices[i * 4 + 2], g.vertices[i * 4 + 3]);
                    in += t;
                }
                logf("  inputs%s", in.c_str());
            }
        }
    }

    // Vertices on the card, by the hash of the bytes they were made from.
    struct VertexCacheEntry {
        Com<ID3D11Buffer> buf;
        u32 bytes = 0;
        u64 used = 0;
    };
    std::unordered_map<u64, VertexCacheEntry> vertexCache;
    u64 vertexCacheBytes = 0, flushCount = 0;
    bool hasVertices(u64 key) override {
        auto it = vertexCache.find(key);
        if (it == vertexCache.end() || !it->second.buf) return false;
        it->second.used = flushCount;
        return true;
    }
    // Those not used for a while go, and more of them while the cache is over its budget (see vertexBudget).
    void trimVertexCache() {
        flushCount++;
        if (flushCount % 64) return;
        const u64 keep = vertexCacheBytes > vertexBudget(decideTier(dev.get())) ? 60 : 1200;
        for (auto it = vertexCache.begin(); it != vertexCache.end();) {
            if (it->second.used + keep < flushCount) {
                vertexCacheBytes -= it->second.bytes;
                it = vertexCache.erase(it);
            } else {
                ++it;
            }
        }
    }

    void ensureTransferShader() {
        if (transferPs) return;
        static const char* const kSrc = R"HLSL(
Texture2D src : register(t0);
cbuffer T : register(b0) { int4 p; };   // x, y: halve horizontally, vertically; z: flip (output height); w: alpha 1
float4 vsFull(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 psTransfer(float4 pos : SV_Position) : SV_Target {
    int x = (int)pos.x, y = (int)pos.y;
    int sy = p.z != 0 ? (p.z - 1 - y) : y;
    int2 s0 = int2(x << p.x, sy << p.y);
    float4 c = src.Load(int3(s0, 0));
    float n = 1;
    if (p.x != 0) { c += src.Load(int3(s0 + int2(1, 0), 0)); n += 1; }
    if (p.y != 0) { c += src.Load(int3(s0 + int2(0, 1), 0)); c += src.Load(int3(s0 + int2(1, 1), 0)); n += 2; }
    c /= n;
    if (p.w != 0) c.a = 1;
    return c;
}
)HLSL";
        fixedShader(kSrc, "transfer", nullptr, "vsFull", "vs_4_0", 0, [&](const std::vector<u8>& c) {
            return SUCCEEDED(dev->CreateVertexShader(c.data(), c.size(), nullptr, fullVs.put()));
        });
        fixedShader(kSrc, "transfer", nullptr, "psTransfer", "ps_4_0", 0, [&](const std::vector<u8>& c) {
            return SUCCEEDED(dev->CreatePixelShader(c.data(), c.size(), nullptr, transferPs.put()));
        });
        D3D11_BUFFER_DESC cb{};
        cb.ByteWidth = 16;
        cb.Usage = D3D11_USAGE_DYNAMIC;
        cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        dev->CreateBuffer(&cb, nullptr, transferCb.put());
        D3D11_DEPTH_STENCIL_DESC dd{};
        dev->CreateDepthStencilState(&dd, noDepth.put());
    }

    // ---- State objects ----

    ID3D11BlendState* blendState(const State& st) {
        static const D3D11_BLEND kFactor[15] = {D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_SRC_COLOR, D3D11_BLEND_INV_SRC_COLOR,
                                               D3D11_BLEND_DEST_COLOR, D3D11_BLEND_INV_DEST_COLOR, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA,
                                               D3D11_BLEND_DEST_ALPHA, D3D11_BLEND_INV_DEST_ALPHA, D3D11_BLEND_BLEND_FACTOR, D3D11_BLEND_INV_BLEND_FACTOR,
                                               D3D11_BLEND_BLEND_FACTOR, D3D11_BLEND_INV_BLEND_FACTOR, D3D11_BLEND_SRC_ALPHA_SAT};
        static const D3D11_BLEND kAlphaFactor[15] = {D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA,
                                                    D3D11_BLEND_DEST_ALPHA, D3D11_BLEND_INV_DEST_ALPHA, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA,
                                                    D3D11_BLEND_DEST_ALPHA, D3D11_BLEND_INV_DEST_ALPHA, D3D11_BLEND_BLEND_FACTOR, D3D11_BLEND_INV_BLEND_FACTOR,
                                                    D3D11_BLEND_BLEND_FACTOR, D3D11_BLEND_INV_BLEND_FACTOR, D3D11_BLEND_ONE};
        static const D3D11_BLEND_OP kOp[5] = {D3D11_BLEND_OP_ADD, D3D11_BLEND_OP_SUBTRACT, D3D11_BLEND_OP_REV_SUBTRACT, D3D11_BLEND_OP_MIN,
                                             D3D11_BLEND_OP_MAX};
        const u64 key = u64(st.blend) | u64(st.srcRgb) << 1 | u64(st.dstRgb) << 5 | u64(st.srcA) << 9 | u64(st.dstA) << 13 | u64(st.eqRgb) << 17 |
                        u64(st.eqA) << 20 | u64(st.writeMask) << 23;
        auto& slot = blends[key];
        if (!slot) {
            D3D11_BLEND_DESC bd{};
            auto& rt = bd.RenderTarget[0];
            rt.BlendEnable = st.blend;
            rt.SrcBlend = kFactor[std::min(st.srcRgb, 14u)];
            rt.DestBlend = kFactor[std::min(st.dstRgb, 14u)];
            rt.SrcBlendAlpha = kAlphaFactor[std::min(st.srcA, 14u)];
            rt.DestBlendAlpha = kAlphaFactor[std::min(st.dstA, 14u)];
            rt.BlendOp = kOp[std::min(st.eqRgb, 4u)];
            rt.BlendOpAlpha = kOp[std::min(st.eqA, 4u)];
            rt.RenderTargetWriteMask = u8(st.writeMask);
            dev->CreateBlendState(&bd, slot.put());
        }
        return slot.get();
    }

    ID3D11DepthStencilState* depthState(const State& st, bool hasStencil) {
        static const D3D11_COMPARISON_FUNC kCmp[8] = {D3D11_COMPARISON_NEVER, D3D11_COMPARISON_ALWAYS, D3D11_COMPARISON_EQUAL, D3D11_COMPARISON_NOT_EQUAL,
                                                     D3D11_COMPARISON_LESS, D3D11_COMPARISON_LESS_EQUAL, D3D11_COMPARISON_GREATER,
                                                     D3D11_COMPARISON_GREATER_EQUAL};
        static const D3D11_STENCIL_OP kSop[8] = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_ZERO, D3D11_STENCIL_OP_REPLACE, D3D11_STENCIL_OP_INCR_SAT,
                                                D3D11_STENCIL_OP_DECR_SAT, D3D11_STENCIL_OP_INVERT, D3D11_STENCIL_OP_INCR, D3D11_STENCIL_OP_DECR};
        const bool stencil = st.stencilTest && hasStencil;
        const u64 key = u64(st.depthTest) | u64(st.depthFunc) << 1 | u64(st.depthWrite) << 4 | u64(stencil) << 5 | u64(st.stencilFunc) << 6 |
                        u64(st.sFail) << 9 | u64(st.sZFail) << 12 | u64(st.sZPass) << 15 | u64(st.stencilMask) << 18 | u64(st.stencilWriteMask) << 26 |
                        u64(st.stencilWrite) << 34;
        auto& slot = depths[key];
        if (!slot) {
            D3D11_DEPTH_STENCIL_DESC dd{};
            dd.DepthEnable = st.depthTest || st.depthWrite;
            dd.DepthFunc = st.depthTest ? kCmp[st.depthFunc & 7] : D3D11_COMPARISON_ALWAYS;
            dd.DepthWriteMask = st.depthWrite ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
            dd.StencilEnable = stencil;
            dd.StencilReadMask = st.stencilMask;
            dd.StencilWriteMask = st.stencilWrite ? st.stencilWriteMask : 0;
            D3D11_DEPTH_STENCILOP_DESC f{kSop[st.sFail & 7], kSop[st.sZFail & 7], kSop[st.sZPass & 7], kCmp[st.stencilFunc & 7]};
            dd.FrontFace = dd.BackFace = f;
            dev->CreateDepthStencilState(&dd, slot.put());
        }
        return slot.get();
    }

    ID3D11SamplerState* sampler(const TexUnit& u) {
        static const D3D11_TEXTURE_ADDRESS_MODE kWrap[8] = {D3D11_TEXTURE_ADDRESS_CLAMP, D3D11_TEXTURE_ADDRESS_BORDER, D3D11_TEXTURE_ADDRESS_WRAP,
                                                           D3D11_TEXTURE_ADDRESS_MIRROR, D3D11_TEXTURE_ADDRESS_CLAMP, D3D11_TEXTURE_ADDRESS_BORDER,
                                                           D3D11_TEXTURE_ADDRESS_WRAP, D3D11_TEXTURE_ADDRESS_WRAP};
        const u64 key = u64(u.linear) | u64(u.wrapS) << 1 | u64(u.wrapT) << 4 | u64(u.border) << 8;
        auto& slot = samplers[key];
        if (!slot) {
            D3D11_SAMPLER_DESC sd{};
            sd.Filter = u.linear ? D3D11_FILTER_MIN_MAG_MIP_LINEAR : D3D11_FILTER_MIN_MAG_POINT_MIP_LINEAR;
            sd.AddressU = kWrap[u.wrapS & 7];
            sd.AddressV = kWrap[u.wrapT & 7];
            sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
            for (int k = 0; k < 4; k++) sd.BorderColor[k] = float(u.border >> (8 * k) & 255) / 255.0f;
            sd.MaxLOD = D3D11_FLOAT32_MAX;
            dev->CreateSamplerState(&sd, slot.put());
        }
        return slot.get();
    }

    ID3D11ShaderResourceView* texture(const Texture* t) {
        if (!t) return blankSrv.get();
        TexEntry& e = textures[t];
        if (!e.tex || e.width != t->width || e.height != t->height) {
            textureCardBytes -= e.bytes;
            e.bytes = 0;
            D3D11_TEXTURE2D_DESC td{};
            // With smaller copies of itself (mipmaps), so fine patterns far away do not shimmer.
            td.Width = t->width, td.Height = t->height, td.MipLevels = 0, td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            td.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
            if (FAILED(dev->CreateTexture2D(&td, nullptr, e.tex.put()))) return blankSrv.get();
            dev->CreateShaderResourceView(e.tex.get(), nullptr, e.srv.put());
            e.width = t->width, e.height = t->height, e.version = 0;
            for (u32 w = t->width, h = t->height;; w = std::max(1u, w / 2), h = std::max(1u, h / 2)) {
                e.bytes += u64(w) * h * 4;
                if (w == 1 && h == 1) break;
            }
            textureCardBytes += e.bytes;
        }
        if (e.version != t->version) {
            ctx->UpdateSubresource(e.tex.get(), 0, nullptr, t->texels.data(), t->width * 4, 0);
            ctx->GenerateMips(e.srv.get());
            e.version = t->version;
        }
        return e.srv.get();
    }
    // The texture cache dropped this texture (between frames, so no draw waits for it): its copy here goes too.
    void dropTexture(const Texture* t) {
        const auto it = textures.find(t);
        if (it == textures.end()) return;
        textureCardBytes -= it->second.bytes;
        textures.erase(it);
    }

    // A texture unit's picture: a render target on the card, or the decoded texture.
    ID3D11ShaderResourceView* unitTexture(const TexUnit& u, Surface* target) {
        if (!u.on) return blankSrv.get();
        if (!u.tex) {
            Surface* s = colorSurfaceAt(u.addr, u.width, u.height);
            if (s && s != target) {
                prepare(*s);
                packPlanes(*s);
                return s->srv.get();
            }
            return blankSrv.get();
        }
        return texture(u.tex);
    }

    void updateLuts(const State& st) {
        if (st.lighting && st.light.luts.get() != lutsUploaded) {
            lutsUploaded = st.light.luts.get();
            lutsKeep = st.light.luts;
            std::vector<float> d(256 * 24 * 2);
            for (int t = 0; t < 24; t++)
                for (int i = 0; i < 256; i++) {
                    const u32 e = lutsKeep->entry[t][i];
                    d[size_t(t * 256 + i) * 2] = float(e & 0xFFF) / 4095.0f;
                    d[size_t(t * 256 + i) * 2 + 1] = lutDifference(e);
                }
            ctx->UpdateSubresource(lutTex.get(), 0, nullptr, d.data(), 256 * 8, 0);
            static int dumps = 0;
            if (const char* path = getenv("GM_LUT_DUMP"); path && dumps < 3 && !st.fog) {  // (debugging: the tables as text)
                char name[512];
                snprintf(name, sizeof name, "%s.%d.txt", path, dumps++);
                if (FILE* f = fopen(name, "w")) {
                    fprintf(f, "config0 %08X config1 %08X inputs %08X abs %08X scales %08X\n", st.light.regs[0x1C3 - 0x140], st.light.regs[0x1C4 - 0x140],
                            st.light.regs[0x1D1 - 0x140], st.light.regs[0x1D0 - 0x140], st.light.regs[0x1D2 - 0x140]);
                    for (int t = 0; t < 24; t++) {
                        fprintf(f, "table %d:", t);
                        for (int i = 0; i < 256; i++) fprintf(f, " %08X", lutsKeep->entry[t][i]);
                        fprintf(f, "\n");
                    }
                    fclose(f);
                }
            }
        }
        if (st.fog && memcmp(st.fogLut, fogUploaded, sizeof fogUploaded)) {
            memcpy(fogUploaded, st.fogLut, sizeof fogUploaded);
            float d[256];
            for (int i = 0; i < 128; i++) {
                const u32 e = st.fogLut[i];
                d[i * 2] = float(e >> 13 & 0x7FF) / 2047.0f;
                d[i * 2 + 1] = float(s32(e << 19) >> 19) / 2047.0f;
            }
            ctx->UpdateSubresource(fogTex.get(), 0, nullptr, d, 128 * 8, 0);
            static int fogDumps = 0;
            if (const char* path = getenv("GM_LUT_DUMP"); path && fogDumps < 3) {
                std::string name = std::string(path) + ".fog" + std::to_string(fogDumps++) + ".txt";
                if (FILE* f = fopen(name.c_str(), "w")) {
                    for (int i = 0; i < 128; i++) fprintf(f, " %08X", st.fogLut[i]);
                    fclose(f);
                }
            }
        }
    }

    void fillConsts(const State& st, Consts& c) {
        memset(&c, 0, sizeof c);
        for (int s = 0; s < 6; s++) {
            const Stage& g = st.stages[s];
            u32 src = 0, mod = 0;
            for (int k = 0; k < 6; k++) src |= u32(g.src[k]) << (4 * k), mod |= u32(g.mod[k]) << (4 * k);
            c.stage[s][0] = src, c.stage[s][1] = mod, c.stage[s][2] = u32(g.colorOp) | u32(g.alphaOp) << 8, c.stage[s][3] = u32(g.colorScale) | u32(g.alphaScale) << 8;
            for (int k = 0; k < 4; k++) c.constColor[s][k] = float(g.constant[k]) / 255.0f;
        }
        for (int k = 0; k < 4; k++) c.bufferInit[k] = float(st.bufferInit[k]) / 255.0f;
        c.misc[0] = u32(st.stageCount);
        c.misc[1] = u32(st.updateRgb) | u32(st.updateA) << 4;
        u32 flags = (st.alphaFunc & 7) | (st.alphaTest ? 8u : 0) | (st.fog ? 0x10u : 0) | (st.fogFlip ? 0x20u : 0) | (st.lighting ? 0x40u : 0);
        for (int t = 0; t < 3; t++)
            if (st.tex[t].on) flags |= 0x100u << t;
        if (st.tex2UsesTc1) flags |= 0x800;
        if (st.tex[0].type == 3) flags |= 0x1000;
        if (st.tex[0].on && st.tex[0].type == 2) flags |= 0x2000;  // shadow texture (compared, not sampled)
        static const bool shadowLit = getenv("GM_SHADOW_LIT") != nullptr;
        if ((flags & 0x2000) && shadowLit) flags |= 0x8000;
        if (st.tex[0].on && st.tex[0].type == 5) flags |= 0x4000;  // unit 0 disabled by its type
        c.misc[2] = flags;
        c.shadowCfg[0] = st.shadowTexReg & 0x00FFFFFEu;
        c.shadowCfg[1] = (st.shadowTexReg & 1) | (st.wBuffer ? 2u : 0);
        c.shadowAtt[0] = halfToFloat(st.shadowAtten & 0xFFFF), c.shadowAtt[1] = halfToFloat(st.shadowAtten >> 16);
        static const int show = getenv("GM_SHOW") ? atoi(getenv("GM_SHOW")) : 0;
        if (show > 0 && show < 8) c.misc[2] |= u32(show) << 17;
        static const bool drawIds = getenv("GM_DRAW_IDS") != nullptr;
        static u32 drawNo = 0;
        if (drawIds) c.misc[2] |= 0x10000, c.shadowCfg[2] = ++drawNo;
        c.misc[3] = st.alphaRef;
        for (int k = 0; k < 3; k++) c.fogColor[k] = float(st.fogColor[k]) / 255.0f;
        if (st.lighting) {
            const LightState& L = st.light;
            auto R = [&](u32 reg) { return L.regs[reg - 0x140]; };
            c.lightMisc[0] = L.count, c.lightMisc[1] = R(0x1C3), c.lightMisc[2] = R(0x1C4), c.lightMisc[3] = R(0x1C3) >> 4 & 15;
            c.lutSel[0] = R(0x1D1), c.lutSel[1] = R(0x1D0), c.lutSel[2] = R(0x1D2);
            for (int k = 0; k < 3; k++) c.ambient[k] = L.ambient[k];
            for (u32 i = 0; i < L.count && i < 8; i++) {
                const LightPre& p = L.light[i];
                for (int k = 0; k < 3; k++) {
                    c.lights[i * 6 + 0][k] = p.spec0[k], c.lights[i * 6 + 1][k] = p.spec1[k], c.lights[i * 6 + 2][k] = p.diffuse[k];
                    c.lights[i * 6 + 3][k] = p.ambient[k], c.lights[i * 6 + 4][k] = p.pos[k], c.lights[i * 6 + 5][k] = p.spot[k];
                }
                c.lights[i * 6 + 4][3] = p.directional ? 1.0f : 0.0f;
                c.lights[i * 6 + 5][3] = p.twoSided ? 1.0f : 0.0f;
                c.lightParams[i][0] = p.distScale, c.lightParams[i][1] = p.distBias, c.lightParams[i][2] = float(p.num);
                c.lightParams[i][3] = float((p.geo0 ? 1 : 0) | (p.geo1 ? 2 : 0) | (p.distAtten ? 4 : 0) | (p.spotAtten ? 8 : 0) | (p.shadow ? 16 : 0));
            }
        }
    }

    // ---- Shadow maps as two planes (feature level 10) ----

    bool makePlanes(Surface& s) {
        if (s.zPlane) return true;
        D3D11_TEXTURE2D_DESC td{};
        td.Width = s.width * s.sc, td.Height = s.height * s.sc, td.MipLevels = 1, td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R32_FLOAT;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        D3D11_RENDER_TARGET_VIEW_DESC rd{};
        rd.Format = DXGI_FORMAT_R8G8B8A8_UINT;
        rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R8G8B8A8_UINT;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, s.zPlane.put())) || FAILED(dev->CreateTexture2D(&td, nullptr, s.sPlane.put())) ||
            FAILED(dev->CreateRenderTargetView(s.zPlane.get(), nullptr, s.zRtv.put())) || FAILED(dev->CreateRenderTargetView(s.sPlane.get(), nullptr, s.sRtv.put())) ||
            FAILED(dev->CreateShaderResourceView(s.zPlane.get(), nullptr, s.zSrv.put())) ||
            FAILED(dev->CreateShaderResourceView(s.sPlane.get(), nullptr, s.sSrv.put())) ||
            FAILED(dev->CreateRenderTargetView(s.tex.get(), &rd, s.uintRtv.put())) || FAILED(dev->CreateShaderResourceView(s.tex.get(), &sd, s.uintSrv.put()))) {
            s.zPlane.reset();  // (no planes: the map keeps what it has)
            static bool logged = false;
            if (!logged) logged = true, logf("gpu: no shadow planes for a %ux%u map", td.Width, td.Height);
            return false;
        }
        s.planesValid = s.planesNewer = false;
        return true;
    }

    // A full-screen pass over one picture, one pixel per pixel. It changes the pipeline state, which draw() then sets
    // again (helperPass).
    void fullPass(const Surface& s, ID3D11PixelShader* shader, u32 targets, ID3D11RenderTargetView* const* rtvs, u32 slot, u32 inputs,
                  ID3D11ShaderResourceView* const* srvs) {
        ensureTransferShader();
        ID3D11ShaderResourceView* none[8] = {};
        ctx->PSSetShaderResources(0, 8, none);  // (none of them may stay bound to what becomes a target)
        ctx->OMSetRenderTargets(targets, rtvs, nullptr);
        ctx->PSSetShaderResources(slot, inputs, srvs);
        const D3D11_VIEWPORT vp{0, 0, float(s.width * s.sc), float(s.height * s.sc), 0, 1};
        ctx->RSSetViewports(1, &vp);
        const D3D11_RECT sc{0, 0, LONG(s.width * s.sc), LONG(s.height * s.sc)};
        ctx->RSSetScissorRects(1, &sc);
        ctx->RSSetState(raster.get());
        ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
        ctx->OMSetDepthStencilState(noDepth.get(), 0);
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(fullVs.get(), nullptr, 0);
        ctx->PSSetShader(shader, nullptr, 0);
        ctx->Draw(3, 0);
        ctx->PSSetShaderResources(0, 8, none);
        ID3D11RenderTargetView* nrtv[2] = {};
        ctx->OMSetRenderTargets(2, nrtv, nullptr);
        helperPass = true;
    }

    // The colour texture into the planes (before shadow draws when something else wrote the map last).
    void unpackPlanes(Surface& s) {
        ID3D11RenderTargetView* rtvs[2] = {s.zRtv.get(), s.sRtv.get()};
        ID3D11ShaderResourceView* in[1] = {s.uintSrv.get()};
        fullPass(s, psUnpack.get(), 2, rtvs, 7, 1, in);
        s.planesValid = true, s.planesNewer = false;
    }

    // The planes into the colour texture, before anything reads it or writes only part of it.
    void packPlanes(Surface& s) {
        if (!s.planesNewer) return;
        ID3D11RenderTargetView* rtvs[1] = {s.uintRtv.get()};
        ID3D11ShaderResourceView* in[2] = {s.zSrv.get(), s.sSrv.get()};
        fullPass(s, psPack.get(), 1, rtvs, 5, 2, in);
        s.planesNewer = false;
    }

    // GM_SHADOW_DUMP=folder (tests): every 10 emulated seconds, each shadow map as the first draw reading it then sees
    // it, as <seconds>-<address>-<width>x<height>.bin: 32-bit words depth << 8 | penumbra, rows top-down as the texture
    // holds them (at the drawing scale). The software rasterizer writes the same files.
    u64 dumpPeriod = 0;
    std::vector<u32> dumped;
    void dumpShadowMap(const TexUnit& u, u32 target) {
        static const char* const dir = getenv("GM_SHADOW_DUMP");
        if (!dir || !u.on || u.type != 2) return;
        const u64 period = kernel::now() / (10 * kernel::kTicksPerSecond);
        if (period != dumpPeriod) dumpPeriod = period, dumped.clear();
        if (!period || std::find(dumped.begin(), dumped.end(), u.addr) != dumped.end()) return;
        Surface* s = u.tex ? nullptr : colorSurfaceAt(u.addr, u.width, u.height);
        if (!u.tex && (!s || s->addr == target)) return;
        dumped.push_back(u.addr);
        const u32 w = s ? s->width * s->sc : u.tex->width, h = s ? s->height * s->sc : u.tex->height;
        std::vector<u32> words(size_t(w) * h);
        if (s) {
            prepare(*s);
            packPlanes(*s);
            ctx->CopyResource(s->staging.get(), s->tex.get());
            D3D11_MAPPED_SUBRESOURCE m;
            if (FAILED(ctx->Map(s->staging.get(), 0, D3D11_MAP_READ, 0, &m))) return;
            for (u32 y = 0; y < h; y++) memcpy(&words[size_t(y) * w], (const u8*)m.pData + size_t(y) * m.RowPitch, size_t(w) * 4);
            ctx->Unmap(s->staging.get(), 0);
        } else {
            words = u.tex->texels;
        }
        char name[96];
        snprintf(name, sizeof name, "%03llu-%08X-%ux%u.bin", (unsigned long long)(period * 10), u.addr, w, h);
        if (FILE* f = _wfopen((fs::path(dir) / name).c_str(), L"wb")) fwrite(words.data(), 4, words.size(), f), fclose(f);
    }

    // ---- Drawing ----

    void draw(const Batch* batches, size_t count) override {
        applyScale();
        // All triangles of the batch in one vertex buffer.
        verts.clear();
        std::vector<std::pair<u32, u32>> ranges(count);
        for (size_t d = 0; d < count; d++) {
            const State& st = batches[d].st;
            const u32 start = u32(verts.size());
            const float w2 = 2.0f / float(st.width), h2 = 2.0f / float(st.height);
            for (const auto& t : batches[d].tris) {
                const float ar = (t[1].pos[0] - t[0].pos[0]) * (t[2].pos[1] - t[0].pos[1]) - (t[2].pos[0] - t[0].pos[0]) * (t[1].pos[1] - t[0].pos[1]);
                if (ar == 0 || (st.cull == 1 && ar > 0) || (st.cull == 2 && ar < 0)) continue;
                for (int k = 0; k < 3; k++) {
                    const Vertex& v = t[size_t(k)];
                    GpuVertex g;
                    const float w = v.pos[3] != 0 ? 1.0f / v.pos[3] : 1.0f;
                    g.pos[0] = (v.pos[0] * w2 - 1.0f) * w, g.pos[1] = (v.pos[1] * h2 - 1.0f) * w, g.pos[2] = v.pos[2] * w, g.pos[3] = w;
                    for (int j = 0; j < 4; j++) g.color[j] = v.color[j], g.quat[j] = v.quat[j];
                    g.tc01[0] = v.tc0[0], g.tc01[1] = v.tc0[1], g.tc01[2] = v.tc1[0], g.tc01[3] = v.tc1[1];
                    g.tc2w[0] = v.tc2[0], g.tc2w[1] = v.tc2[1], g.tc2w[2] = v.tc0w, g.tc2w[3] = 0;
                    g.view[0] = v.view[0], g.view[1] = v.view[1], g.view[2] = v.view[2], g.view[3] = 0;
                    verts.push_back(g);
                }
            }
            ranges[d] = {start, u32(verts.size()) - start};
        }
        // Vertex shaders on the card: their attributes and indices go into buffers of their own.
        gpuBytes.clear();
        gpuIndices.clear();
        std::vector<std::pair<u32, u32>> gpuRanges(count);  // byte offset in gpuBytes, first index
        bool anyGpu = false;
        for (size_t d = 0; d < count; d++) {
            const GpuDraw* g = batches[d].gpu.get();
            if (!g || g->indices.empty()) continue;
            if (g->vkey) {  // vertices kept on the card: made once, used by every draw of the same bytes
                VertexCacheEntry& e = vertexCache[g->vkey];
                e.used = flushCount;
                if (!e.buf && !g->vertices.empty()) {
                    D3D11_BUFFER_DESC bd{};
                    bd.ByteWidth = UINT(g->vertices.size() * 4);
                    bd.Usage = D3D11_USAGE_IMMUTABLE;
                    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
                    D3D11_SUBRESOURCE_DATA sd{g->vertices.data(), 0, 0};
                    if (SUCCEEDED(dev->CreateBuffer(&bd, &sd, e.buf.put()))) e.bytes = bd.ByteWidth, vertexCacheBytes += bd.ByteWidth;
                }
                gpuRanges[d] = {0, u32(gpuIndices.size())};
                gpuIndices.insert(gpuIndices.end(), g->indices.begin(), g->indices.end());
                anyGpu = true;
                continue;
            }
            anyGpu = true;
            const size_t bytes = g->vertices.size() * 4;
            gpuRanges[d] = {u32(gpuBytes.size()), u32(gpuIndices.size())};
            gpuBytes.resize(gpuBytes.size() + ((bytes + 15) & ~size_t(15)));
            memcpy(gpuBytes.data() + gpuRanges[d].first, g->vertices.data(), bytes);
            gpuIndices.insert(gpuIndices.end(), g->indices.begin(), g->indices.end());
        }
        if (anyGpu) {
            if (gpuBytes.size() > gvbCapacity) {
                gvbCapacity = std::max<size_t>(gpuBytes.size() * 2, 1 << 22);
                D3D11_BUFFER_DESC bd{};
                bd.ByteWidth = UINT(gvbCapacity);
                bd.Usage = D3D11_USAGE_DYNAMIC;
                bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
                bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                dev->CreateBuffer(&bd, nullptr, gvb.put());
            }
            if (gpuIndices.size() > gibCapacity) {
                gibCapacity = std::max<size_t>(gpuIndices.size() * 2, 1 << 20);
                D3D11_BUFFER_DESC bd{};
                bd.ByteWidth = UINT(gibCapacity * 4);
                bd.Usage = D3D11_USAGE_DYNAMIC;
                bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
                bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                dev->CreateBuffer(&bd, nullptr, gib.put());
            }
            D3D11_MAPPED_SUBRESOURCE gm;
            if (gvb && !gpuBytes.empty() && SUCCEEDED(ctx->Map(gvb.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &gm))) {
                memcpy(gm.pData, gpuBytes.data(), gpuBytes.size());
                ctx->Unmap(gvb.get(), 0);
            }
            if (SUCCEEDED(ctx->Map(gib.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &gm))) {
                memcpy(gm.pData, gpuIndices.data(), gpuIndices.size() * 4);
                ctx->Unmap(gib.get(), 0);
            }
        }
        if (verts.empty() && !anyGpu) return;
        if (verts.size() > vbCapacity) {
            vbCapacity = std::max<size_t>(verts.size() * 2, 65536);
            D3D11_BUFFER_DESC bd{};
            bd.ByteWidth = UINT(vbCapacity * sizeof(GpuVertex));
            bd.Usage = D3D11_USAGE_DYNAMIC;
            bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
            bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            dev->CreateBuffer(&bd, nullptr, vb.put());
        }
        if (!verts.empty()) {
            D3D11_MAPPED_SUBRESOURCE m;
            if (FAILED(ctx->Map(vb.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
            memcpy(m.pData, verts.data(), verts.size() * sizeof(GpuVertex));
            ctx->Unmap(vb.get(), 0);
        }
        ctx->PSSetShader(ps.get(), nullptr, 0);
        ID3D11Buffer* cbs[] = {constants.get()};
        ctx->PSSetConstantBuffers(0, 1, cbs);
        ID3D11Buffer* vcbs[] = {vsConstants.get()};
        ctx->VSSetConstantBuffers(1, 1, vcbs);
        helperPass = false;
        int mode = -1;  // 0: vertices from the CPU, 1: vertex shader on the card
        ID3D11PixelShader* curPs = ps.get();
        auto usePs = [&](ID3D11PixelShader* p) {
            if (p != curPs) ctx->PSSetShader(p, nullptr, 0), curPs = p;
        };
        for (size_t d = 0; d < count; d++) {
            const State& st = batches[d].st;
            dumpShadowMap(st.tex[0], st.color ? st.colorAddr : 0);  // (also for draws with nothing to draw, as in software)
            const GpuDraw* g = batches[d].gpu.get();
            if (g ? g->indices.empty() : !ranges[d].second) continue;
            ID3D11Buffer* cached = nullptr;
            if (g && g->vkey) {
                auto it = vertexCache.find(g->vkey);
                if (it == vertexCache.end() || !it->second.buf) continue;  // (cannot happen: it was made above)
                cached = it->second.buf.get();
            }
            Surface* color = st.color ? surface(st.colorAddr, st.width, st.height, st.colorFmt, false) : nullptr;
            Surface* depth = st.depth ? surface(st.depthAddr, st.width, st.height, st.depthFmt, true) : nullptr;
            if (!color && !depth) continue;
            const bool shadowDraw = st.fragMode == 3, planes = shadowDraw && shadowMode == kShadowPlanes;
            if (shadowDraw && (shadowMode == kShadowOff || !color)) continue;  // (without a shadow pass the map stays clear: no shadows)
            if (color) prepareTarget(*color);
            if (depth) prepareTarget(*depth);
            // What can need a pass of its own (packing or unpacking shadow planes) comes before this draw's state.
            ID3D11ShaderResourceView* srvs[5] = {unitTexture(st.tex[0], color), unitTexture(st.tex[1], color), unitTexture(st.tex[2], color), lutSrv.get(),
                                                 fogSrv.get()};
            if (planes) {
                if (!makePlanes(*color)) continue;
                if (!color->planesValid) unpackPlanes(*color);
            } else if (color) {
                packPlanes(*color);
            }
            if (helperPass) {
                helperPass = false;
                mode = -1, curPs = nullptr;
                ctx->PSSetConstantBuffers(0, 1, cbs);
                ctx->VSSetConstantBuffers(1, 1, vcbs);
            }
            if (!g && mode != 0) {
                mode = 0;
                const UINT stride = sizeof(GpuVertex), offset = 0;
                ID3D11Buffer* vbs[] = {vb.get()};
                ctx->IASetVertexBuffers(0, 1, vbs, &stride, &offset);
                ctx->IASetInputLayout(inputLayout.get());
                ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                ctx->VSSetShader(vs.get(), nullptr, 0);
                ctx->RSSetState(raster.get());
            }
            if (g) {
                mode = 1;
                const UINT strides[2] = {g->attrCount * 16, 0}, offsets[2] = {gpuRanges[d].first, 0};
                ID3D11Buffer* vbs[2] = {cached ? cached : gvb.get(), defaultAttr.get()};
                ctx->IASetVertexBuffers(0, 2, vbs, strides, offsets);
                ctx->IASetIndexBuffer(gib.get(), DXGI_FORMAT_R32_UINT, 0);
                ctx->IASetInputLayout(attrLayouts[std::min(g->attrCount, 12u)].get());
                ctx->IASetPrimitiveTopology(g->strip ? D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP : D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                ctx->VSSetShader(shaders[g->shader].vs.get(), nullptr, 0);
                ctx->RSSetState(rasterCull[g->cull < 3 ? g->cull : 0]);
                VsConsts vc;
                memcpy(vc.c, g->uniforms, sizeof vc.c);
                memcpy(vc.iu, g->ints, sizeof vc.iu);
                vc.bools[0] = g->bools, vc.bools[1] = vc.bools[2] = vc.bools[3] = 0;
                memset(vc.inRegs, 0, sizeof vc.inRegs);
                memset(vc.outRegs, 0, sizeof vc.outRegs);
                memset(vc.outSem, 0, sizeof vc.outSem);
                for (int k = 0; k < 12; k++) vc.inRegs[k][0] = g->inRegs[k];
                for (int k = 0; k < 7; k++) vc.outRegs[k][0] = g->outRegs[k], vc.outSem[k][0] = g->outSem[k];
                vc.misc[0] = g->outTotal, vc.misc[1] = g->attrCount, vc.misc[2] = vc.misc[3] = 0;
                vc.vp[0] = g->depthScale, vc.vp[1] = g->depthOffset, vc.vp[2] = vc.vp[3] = 0;
                D3D11_MAPPED_SUBRESOURCE vm;
                if (SUCCEEDED(ctx->Map(vsConstants.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &vm))) {
                    memcpy(vm.pData, &vc, sizeof vc);
                    ctx->Unmap(vsConstants.get(), 0);
                }
            }
            if (shadowDraw && !planes) {
                // The shadow pass reads and writes the map as 32-bit words; no render target, no depth buffer.
                if (!color->uav) {
                    D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
                    ud.Format = DXGI_FORMAT_R32_UINT;
                    ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
                    dev->CreateUnorderedAccessView(color->tex.get(), &ud, color->uav.put());
                }
                ID3D11UnorderedAccessView* uavs[] = {color->uav.get()};
                ctx->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, 1, uavs, nullptr);
                usePs(psShadow.get());
            } else if (planes) {  // first the hard casters into the depth plane (the soft ones follow below)
                ID3D11RenderTargetView* rtvs[] = {color->zRtv.get()};
                ctx->OMSetRenderTargets(1, rtvs, nullptr);
                usePs(psHard.get());
            } else {
                ID3D11RenderTargetView* rtvs[] = {color ? color->rtv.get() : nullptr};
                ctx->OMSetRenderTargets(1, rtvs, depth ? depth->dsv.get() : nullptr);
                usePs(ps.get());
            }
            const float k = float(color ? color->sc : depth->sc);
            D3D11_VIEWPORT vp{0, 0, float(st.width) * k, float(st.height) * k, 0, 1};
            if (g) {  // the PICA viewport, y measured from the bottom
                vp.TopLeftX = g->viewport[2] * k;
                vp.TopLeftY = (float(st.height) - g->viewport[3] - 2.0f * g->viewport[1]) * k;
                vp.Width = 2.0f * g->viewport[0] * k;
                vp.Height = 2.0f * g->viewport[1] * k;
            }
            ctx->RSSetViewports(1, &vp);
            D3D11_RECT sc{0, 0, LONG(st.width), LONG(st.height)};
            if (st.scissorMode == 3) sc = {st.sx1, LONG(st.height) - 1 - st.sy2, st.sx2 + 1, LONG(st.height) - st.sy1};
            sc.left = LONG(float(sc.left) * k), sc.top = LONG(float(sc.top) * k), sc.right = LONG(float(sc.right) * k), sc.bottom = LONG(float(sc.bottom) * k);
            ctx->RSSetScissorRects(1, &sc);
            float bf[4];
            const bool constAlpha = st.srcRgb == 12 || st.srcRgb == 13 || st.dstRgb == 12 || st.dstRgb == 13;
            for (int k = 0; k < 4; k++) bf[k] = float(st.blendConst[constAlpha ? 3 : k]) / 255.0f;
            static const bool drawIds = getenv("GM_DRAW_IDS") != nullptr;
            ctx->OMSetBlendState(planes ? minBlend.get() : color && !drawIds ? blendState(st) : nullptr, bf, 0xFFFFFFFF);
            ctx->OMSetDepthStencilState(depthState(st, depth && depth->format == 3), st.stencilRef);
            updateLuts(st);
            ctx->PSSetShaderResources(0, 5, srvs);
            ID3D11SamplerState* ss[3] = {sampler(st.tex[0]), sampler(st.tex[1]), sampler(st.tex[2])};
            ctx->PSSetSamplers(0, 3, ss);
            Consts c;
            fillConsts(st, c);
            D3D11_MAPPED_SUBRESOURCE cm;
            if (SUCCEEDED(ctx->Map(constants.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &cm))) {
                memcpy(cm.pData, &c, sizeof c);
                ctx->Unmap(constants.get(), 0);
            }
            if (g) ctx->DrawIndexed(UINT(g->indices.size()), gpuRanges[d].second, 0);
            else ctx->Draw(ranges[d].second, ranges[d].first);
            if (planes) {  // then the soft casters into the penumbra plane, against the depth the hard ones left
                ID3D11RenderTargetView* rtvs[] = {color->sRtv.get()};
                ctx->OMSetRenderTargets(1, rtvs, nullptr);
                ID3D11ShaderResourceView* z[] = {color->zSrv.get()};
                ctx->PSSetShaderResources(5, 1, z);
                usePs(psSoft.get());
                if (g) ctx->DrawIndexed(UINT(g->indices.size()), gpuRanges[d].second, 0);
                else ctx->Draw(ranges[d].second, ranges[d].first);
                z[0] = nullptr;
                ctx->PSSetShaderResources(5, 1, z);
                color->planesNewer = true;
            } else if (color) {
                color->planesValid = false;  // (the colour texture is newer)
            }
            if (g && !g->check.empty()) checkVertexShader(*g);
            if (color) wrote({color}, color->addr, color->addr + color->bytes);
            if (depth && (st.depthWrite || (st.stencilTest && st.stencilWrite))) wrote({depth}, depth->addr, depth->addr + depth->bytes);
        }
        if (curPs != ps.get()) ctx->PSSetShader(ps.get(), nullptr, 0);
        trimVertexCache();
        // Unbind so render targets can be read back or used as textures later.
        ID3D11RenderTargetView* none[] = {nullptr};
        ctx->OMSetRenderTargets(1, none, nullptr);
    }

    Com<ID3D11Device> dev;
    Com<ID3D11DeviceContext> ctx;
    Com<ID3D11VertexShader> vs;
    Com<ID3D11PixelShader> ps;
    Com<ID3D11PixelShader> psShadow;  // the shadow pass (feature level 11)
    enum ShadowMode { kShadowOff, kShadowUav, kShadowPlanes } shadowMode = kShadowOff;
    Com<ID3D11PixelShader> psHard, psSoft, psUnpack, psPack;  // the shadow pass into planes (below feature level 11)
    Com<ID3D11BlendState> minBlend;
    bool helperPass = false;   // a pass of its own changed the pipeline state since draw() set it
    bool depthCopies = true;   // depth buffers can be copied (not at feature level 10_0)
    Com<ID3D11InputLayout> inputLayout;
    Com<ID3D11Buffer> constants, vb;
    size_t vbCapacity = 0;
    Com<ID3D11RasterizerState> raster;
    Com<ID3D11VertexShader> fullVs;
    Com<ID3D11PixelShader> transferPs;
    Com<ID3D11Buffer> transferCb;
    Com<ID3D11DepthStencilState> noDepth;
    ID3D11RasterizerState* rasterCull[3] = {};
    Com<ID3D11Buffer> vsConstants, defaultAttr, gvb, gib;
    size_t gvbCapacity = 0, gibCapacity = 0;
    Com<ID3D11InputLayout> attrLayouts[13];
    std::unordered_map<u64, VsEntry> shaders;
    std::vector<u8> gpuBytes;
    std::vector<u32> gpuIndices;
    Com<ID3D11Texture2D> lutTex, fogTex, blankTex;
    Com<ID3D11ShaderResourceView> lutSrv, fogSrv, blankSrv;
    const LightLuts* lutsUploaded = nullptr;
    std::shared_ptr<const LightLuts> lutsKeep;
    u32 fogUploaded[128]{};
    std::vector<std::unique_ptr<Surface>> surfaces;
    std::unordered_map<u64, Com<ID3D11BlendState>> blends;
    std::unordered_map<u64, Com<ID3D11DepthStencilState>> depths;
    std::unordered_map<u64, Com<ID3D11SamplerState>> samplers;
    std::unordered_map<const Texture*, TexEntry> textures;
    u64 textureCardBytes = 0;  // what the textures take on the card
    std::vector<GpuVertex> verts;
};

D3D11Renderer* g_renderer = nullptr;

}  // namespace

bool startHardwareRenderer() {
    if (g_renderer) return true;
    if (const char* e = getenv("GM_RENDERER"); e && *e) {
        if (!strcmp(e, "software")) {
            logf("gpu: drawing in software at the 3DS resolution (GM_RENDERER=software)");
            return false;
        }
        if (!strcmp(e, "warp")) logf("gpu: Direct3D 11 on WARP, on the processor (GM_RENDERER=warp)");
        else logf("gpu: GM_RENDERER=%s is not warp or software (ignored)", e);
    }
    auto* r = new D3D11Renderer;
    if (!r->init()) {
        const bool onProcessor = r->onProcessor;
        delete r;
        if (onProcessor) logf("gpu: the Direct3D 11 device is Microsoft's Basic Render Driver (no graphics driver); drawing in software");
        else logf("gpu: no Direct3D 11 device; drawing in software");
        return false;
    }
    g_renderer = r;
    setHwRenderer(r);
    return true;
}

void setRenderScale(int scale, bool fit) { g_wantedScale = std::clamp(scale, 1, 8) | (fit ? kFitWindow : 0); }

void stopHardwareRenderer() {
    clearTextureCache();  // the game stopped: its decoded textures go, and their copies on the card with them
    if (!g_renderer) return;
    setHwRenderer(nullptr);
    delete g_renderer;
    g_renderer = nullptr;
}

int d3dLevelsSkipped() {
    const char* e = getenv("GM_D3D_LEVEL");
    if (!e || !*e || !strcmp(e, "11_0")) return 0;
    if (!strcmp(e, "10_1")) return 1;
    if (!strcmp(e, "10_0")) return 2;
    static bool logged = false;
    if (!logged) logged = true, logf("gpu: GM_D3D_LEVEL=%s is not 11_0, 10_1 or 10_0 (ignored)", e);
    return 0;
}

bool d3dOnWarp() {
    const char* e = getenv("GM_RENDERER");
    return e && !strcmp(e, "warp");
}

void logD3dDevice(const char* who, ID3D11Device* dev) {
    DXGI_ADAPTER_DESC desc{};
    IDXGIDevice* dxgi = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgi))) {
        IDXGIAdapter* adapter = nullptr;
        if (SUCCEEDED(dxgi->GetAdapter(&adapter))) adapter->GetDesc(&desc), adapter->Release();
        dxgi->Release();
    }
    logf("%s: %ls (vendor %04X, device %04X, %llu MB own memory, %llu MB shared), feature level %X", who, desc.Description, desc.VendorId,
         desc.DeviceId, (unsigned long long)(desc.DedicatedVideoMemory >> 20), (unsigned long long)(desc.SharedSystemMemory >> 20),
         unsigned(dev->GetFeatureLevel()));
}

// What this PC can take (see gpuTier).
namespace {

std::atomic<int> g_tier{-1};  // a Tier once decided
u64 g_videoMemory = 0;  // the card's own memory (0 when it has none or does not say)
constexpr u64 kLowMemory = 9ull << 29;  // 4.5 GB
const char* const kTierNames[] = {"software", "low", "integrated", "normal"};

u64 installedMemory() {
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof m;
    return GlobalMemoryStatusEx(&m) ? m.ullTotalPhys : 0;
}

// The processors this process may run on.
int logicalProcessors() {
    DWORD_PTR process = 0, system = 0;
    if (GetProcessAffinityMask(GetCurrentProcess(), &process, &system) && process) return std::popcount(u64(process));
    return int(std::max(1u, std::thread::hardware_concurrency()));
}

int tierFromEnvironment() {
    const char* e = getenv("GM_TIER");
    if (!e || !*e) return -1;
    for (int k = 0; k < 4; k++)
        if (!strcmp(e, kTierNames[k])) return k;
    static std::atomic<bool> logged{false};  // (any thread may ask)
    if (!logged.exchange(true)) logf("gpu: GM_TIER=%s is not software, low, integrated or normal (ignored)", e);
    return -1;
}

Tier decideTier(ID3D11Device* dev) {
    if (const int t = g_tier.load(std::memory_order_acquire); t >= 0) return Tier(t);
    const u64 memory = installedMemory();
    const int processors = logicalProcessors();
    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    DXGI_ADAPTER_DESC desc{};
    if (dev) {
        level = dev->GetFeatureLevel();
        Com<IDXGIDevice> dxgi;
        Com<IDXGIAdapter> adapter;
        if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), (void**)dxgi.put())) && SUCCEEDED(dxgi->GetAdapter(adapter.put())))
            adapter->GetDesc(&desc);
        g_videoMemory = desc.DedicatedVideoMemory;
    }
    Tier tier = Tier::Normal;
    std::string why;
    const auto because = [&](const char* reason) { why += (why.empty() ? "" : ", ") + std::string(reason); };
    if (const int forced = tierFromEnvironment(); forced >= 0) {
        tier = Tier(forced), why = "GM_TIER";
    } else if (!dev) {
        tier = Tier::Software, why = "the software rasterizer draws";
    } else if (desc.VendorId == 0x1414) {  // WARP or the Basic Render Driver
        tier = Tier::Software, why = "Direct3D on the processor";
    } else {
        if (level < D3D_FEATURE_LEVEL_11_0) because("feature level below 11_0");
        if (processors <= 2) because("at most 2 logical processors");
        if (memory && memory <= kLowMemory) because("at most 4.5 GB of memory");
        if (!why.empty()) tier = Tier::Low;
        else if (desc.DedicatedVideoMemory < (1ull << 30)) tier = Tier::Integrated, why = "less than 1 GB of video memory of its own";
    }
    char card[384] = "no Direct3D 11 device";
    if (dev)
        snprintf(card, sizeof card, "%ls, feature level %X, %llu MB of video memory of its own", desc.Description, unsigned(level),
                 (unsigned long long)(desc.DedicatedVideoMemory >> 20));
    logf("gpu: this PC's tier: %s%s%s%s; %s; %d logical processors, %.1f GB of memory", kTierNames[int(tier)], why.empty() ? "" : " (",
         why.c_str(), why.empty() ? "" : ")", card, processors, double(memory) / double(1ull << 30));
    g_tier.store(int(tier), std::memory_order_release);
    return tier;
}

u32 fitCap(Tier t) {
    static const u32 kCap[] = {1, 2, 4, 6};
    return kCap[int(t)];
}

// 512 MB, at most a quarter of the card's own memory, and 128 MB on the low tier.
u64 vertexBudget(Tier t) {
    u64 budget = 512ull << 20;
    if (g_videoMemory) budget = std::min(budget, g_videoMemory / 4);
    if (t == Tier::Low) budget = std::min(budget, u64(128) << 20);
    return budget;
}

}  // namespace

Tier gpuTier() {
    if (const int t = g_tier.load(std::memory_order_acquire); t >= 0) return Tier(t);
    if (const int t = tierFromEnvironment(); t >= 0) return Tier(t);
    const u64 memory = installedMemory();  // not decided yet: what the processors and the memory say
    return logicalProcessors() <= 2 || (memory && memory <= kLowMemory) ? Tier::Low : Tier::Normal;
}

u64 textureBudget() {
    static const u64 budget = []() -> u64 {
        if (const char* e = getenv("GM_TEXTURE_BUDGET_MB")) return u64(strtoull(e, nullptr, 10)) << 20;
        const u64 memory = installedMemory();
        return memory && memory <= kLowMemory ? 256ull << 20 : 1ull << 30;
    }();
    return budget;
}

void textureDropped(const Texture* t) {
    if (g_renderer) g_renderer->dropTexture(t);
}

void frameEnded(u64 cacheBytes, size_t cached, u64 dropped) {
    decideTier(g_renderer ? g_renderer->dev.get() : nullptr);
    if (g_renderer) g_renderer->frameEnd();
    using clock = std::chrono::steady_clock;
    static clock::time_point next = clock::now() + std::chrono::seconds(60);
    const clock::time_point now = clock::now();
    if (now < next) return;
    next = now + std::chrono::seconds(60);
    PROCESS_MEMORY_COUNTERS_EX pm{};
    pm.cb = sizeof pm;
    GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm, sizeof pm);
    logf("memory: %llu MB private, %llu MB working set; textures: %zu decoded (%llu MB, %llu dropped so far), %llu MB on the card; "
         "vertices: %llu MB on the card",
         (unsigned long long)(pm.PrivateUsage >> 20), (unsigned long long)(pm.WorkingSetSize >> 20), cached, (unsigned long long)(cacheBytes >> 20),
         (unsigned long long)dropped, (unsigned long long)(g_renderer ? g_renderer->textureCardBytes >> 20 : 0),
         (unsigned long long)(g_renderer ? g_renderer->vertexCacheBytes >> 20 : 0));
}

}  // namespace pica
#endif
