// The PICA200's rasterizer and per-pixel stages: triangle setup with the GPU's fill rule (4-bit subpixels),
// perspective-correct attributes, texture units 0-2, the six texture combiners, alpha test, stencil and depth
// test, blending or logic op, and the write into the tiled render target in the game's memory.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <unordered_map>
#include <vector>

#include "core/gpu/pica.h"
#include "core/gpu/lighting.h"
#include "core/gpu/pixel.h"
#include "core/gpu/pool.h"
#include "core/gpu/raster.h"
#include "core/gpu/texture.h"
#include "core/kernel/kernel.h"
#include "core/memory.h"

namespace pica {

namespace {

State g_build;  // the state of the draw being set up

// Is this memory a target of a draw that is waiting in the batch? (A texture rendered earlier in the batch.)
bool targetsOverlap(u32 addr, u32 size);
void commitDraw();

u32 gameAddr(u32 reg) { return kernel::fromPhysical((reg & 0x0FFFFFFF) * 8); }

bool compare(u32 f, u32 a, u32 b) {
    switch (f) {
        case 0: return false;
        case 1: return true;
        case 2: return a == b;
        case 3: return a != b;
        case 4: return a < b;
        case 5: return a <= b;
        case 6: return a > b;
        default: return a >= b;
    }
}

int wrap(u32 mode, int v, int size, bool& border) {
    switch (mode) {
        case 1: case 5:
            if (v < 0 || v >= size) border = true;
            return v;
        case 2: case 6: case 7: {
            v %= size;
            return v < 0 ? v + size : v;
        }
        case 3: {
            int p = v % (2 * size);
            if (p < 0) p += 2 * size;
            return p >= size ? 2 * size - 1 - p : p;
        }
        default: return v < 0 ? 0 : v >= size ? size - 1 : v;
    }
}

u32 texel(const TexUnit& u, int s, int t) {
    const Texture& T = *u.tex;
    bool border = false;
    s = wrap(u.wrapS, s, int(T.width), border);
    t = wrap(u.wrapT, t, int(T.height), border);
    if (border) return u.border;
    return T.texels[size_t(int(T.height) - 1 - t) * T.width + u32(s)];
}

u32 sample(const TexUnit& u, float s, float t) {
    if (!u.tex) return 0;
    const float fs = s * float(u.tex->width), ft = t * float(u.tex->height);
    if (!u.linear) return texel(u, int(std::floor(fs)), int(std::floor(ft)));
    const float xs = fs - 0.5f, xt = ft - 0.5f;
    const int s0 = int(std::floor(xs)), t0 = int(std::floor(xt));
    const int fx = int((xs - float(s0)) * 256.0f), fy = int((xt - float(t0)) * 256.0f);
    const u32 c00 = texel(u, s0, t0), c10 = texel(u, s0 + 1, t0), c01 = texel(u, s0, t0 + 1), c11 = texel(u, s0 + 1, t0 + 1);
    u32 out = 0;
    for (int k = 0; k < 32; k += 8) {
        const int a = int(c00 >> k & 255), b = int(c10 >> k & 255), c = int(c01 >> k & 255), d = int(c11 >> k & 255);
        const int top = a * (256 - fx) + b * fx, bottom = c * (256 - fx) + d * fx;
        out |= u32(((top * (256 - fy) + bottom * fy) >> 16) & 255) << k;
    }
    return out;
}

// IEEE half precision (the PICA's float16 registers).
float halfToFloat(u32 h) {
    const u32 sign = h >> 15 & 1, e = h >> 10 & 31, m = h & 1023;
    float v;
    if (e == 0) v = std::ldexp(float(m), -24);
    else if (e == 31) v = m ? NAN : INFINITY;
    else v = std::ldexp(float(m | 1024), int(e) - 25);
    return sign ? -v : v;
}

// Texture unit 0 as a shadow texture: each texel holds 24 bits of depth and an 8-bit penumbra (as decoded RGBA8:
// the word is depth << 8 | penumbra). Lit, by the penumbra, where the stored depth lies beyond the reference;
// four comparisons filtered (the results, never the depth bytes). Returns 0..255.
int shadowLookup(const State& st, const TexUnit& u, float s, float t, float w) {
    if (!(st.shadowTexReg & 1) && w != 0.0f) s /= w, t /= w;
    const int zr = int(std::min(std::fabs(w), 1.0f) * 16777215.0f) - int(st.shadowTexReg & 0x00FFFFFEu);
    const u32 zref = u32(std::max(zr, 0));
    const Texture& T = *u.tex;
    const int W = int(T.width), H = int(T.height);
    const float fs = s * float(W) - 0.5f, ft = t * float(H) - 0.5f;
    // All four taps outside: lit (this also keeps huge coordinates, near w = 0, away from the int conversion).
    if (fs < -1.0f || fs >= float(W) || ft < -1.0f || ft >= float(H)) return 255;
    const int s0 = int(std::floor(fs)), t0 = int(std::floor(ft));
    const float fx = fs - float(s0), fy = ft - float(t0);
    // A tap outside the texture is fully lit, whatever the wrap modes and the border colour say (as in the
    // Direct3D 11 renderer and Citra).
    auto lit = [&](int ss, int tt) {
        if (ss < 0 || tt < 0 || ss >= W || tt >= H) return 1.0f;
        const u32 v = T.texels[size_t(H - 1 - tt) * T.width + u32(ss)];
        return (v >> 8) > zref ? float(v & 255) / 255.0f : 0.0f;
    };
    const float v = (lit(s0, t0) * (1 - fx) + lit(s0 + 1, t0) * fx) * (1 - fy) + (lit(s0, t0 + 1) * (1 - fx) + lit(s0 + 1, t0 + 1) * fx) * fy;
    return std::clamp(int(v * 255.0f + 0.5f), 0, 255);
}

// GM_SHADOW_LOG=2 (tests): counts the shadow-pass pixels where a hard caster lowers the depth after a soft caster of
// the same draw passed there. Only that order can make the Direct3D 11 renderer's shadow pass differ from this one
// (its two-plane fallback runs a draw's hard casters first, its atomic writes take them in no fixed order).
struct MixedMap {
    std::vector<u32> soft;    // per pixel: the serial of the draw whose soft caster passed there last
    std::vector<u8> flagged;  // pixels where it happened since the map was last dumped (GM_SHADOW_DUMP)
};
struct MixedCheck {
    std::unordered_map<u32, MixedMap> maps;  // by the map's address
    std::vector<MixedMap*> batchMap;         // per draw of the batch being rasterized (null: no shadow draw)
    std::vector<u32> batchPixels, batchKinds;  // per draw: pixels counted; casters seen (1 hard, 2 soft)
    u32 serial = 0;  // of the batch's first draw
    u64 shadowDraws = 0, mixedKinds = 0, draws = 0, pixels = 0, period = 0;
} g_mixed;
thread_local size_t t_batch = 0;  // the draw this thread is rasterizing

bool mixedCheck() {
    static const bool on = [] {
        const char* e = getenv("GM_SHADOW_LOG");
        return e && atoi(e) >= 2;
    }();
    return on;
}

void mixedNote(const State& st, int x, u32 my, bool hard) {
    MixedMap* m = g_mixed.batchMap[t_batch];
    if (!m) return;
    const u32 serial = g_mixed.serial + u32(t_batch) + 1, kind = hard ? 1 : 2;
    std::atomic_ref<u32> kinds(g_mixed.batchKinds[t_batch]);
    if (!(kinds.load(std::memory_order_relaxed) & kind)) kinds |= kind;
    const size_t i = size_t(my) * st.width + u32(x);  // (a pixel belongs to one band: one thread)
    if (!hard) {
        m->soft[i] = serial;
    } else if (m->soft[i] == serial) {
        m->flagged[i] = 1;
        std::atomic_ref<u32>(g_mixed.batchPixels[t_batch])++;
    }
}

// The shadow pass writes a pixel of the shadow map: 24-bit depth (bytes 0-2, big-endian) and penumbra (byte 3),
// only for closer fragments; green 0 is a hard caster (new depth), else the penumbra may only darken.
void shadowWrite(const State& st, int x, u32 my, float depth, int green) {
    u8* p = st.color + tiledOffset(u32(x), my, st.width, 4);
    const u32 d = u32(std::clamp(depth, 0.0f, 1.0f) * 16777215.0f);
    const u32 zs = u32(p[0]) << 16 | u32(p[1]) << 8 | p[2], ss = p[3];
    if (d >= zs) return;
    if (mixedCheck()) mixedNote(st, x, my, green == 0);
    if (green == 0) {
        p[0] = u8(d >> 16), p[1] = u8(d >> 8), p[2] = u8(d);
        return;
    }
    const float c = halfToFloat(st.shadowAtten & 0xFFFF), l = halfToFloat(st.shadowAtten >> 16);
    const u32 s2 = u32(std::clamp(float(green) / (c + l * float(d) / float(zs)), 0.0f, 255.0f));
    if (s2 < ss) p[3] = u8(s2);
}

struct C4 {
    int r, g, b, a;
};
C4 unpack(u32 v) { return {int(v & 255), int(v >> 8 & 255), int(v >> 16 & 255), int(v >> 24)}; }

int colorChannel(u8 mod, const C4& c, int ch) {
    const int v[4] = {c.r, c.g, c.b, c.a};
    switch (mod) {
        case 0: return v[ch];
        case 1: return 255 - v[ch];
        case 2: return c.a;
        case 3: return 255 - c.a;
        case 4: return c.r;
        case 5: return 255 - c.r;
        case 8: return c.g;
        case 9: return 255 - c.g;
        case 12: return c.b;
        case 13: return 255 - c.b;
        default: return v[ch];
    }
}
int alphaValue(u8 mod, const C4& c) {
    switch (mod) {
        case 0: return c.a;
        case 1: return 255 - c.a;
        case 2: return c.r;
        case 3: return 255 - c.r;
        case 4: return c.g;
        case 5: return 255 - c.g;
        case 6: return c.b;
        default: return 255 - c.b;
    }
}
int combine(u8 op, int a, int b, int c) {
    switch (op) {
        case 0: return a;
        case 1: return a * b / 255;
        case 2: return std::min(a + b, 255);
        case 3: return std::clamp(a + b - 128, 0, 255);
        case 4: return (a * c + b * (255 - c)) / 255;
        case 5: return std::max(a - b, 0);
        case 8: return std::min(a * b / 255 + c, 255);
        case 9: return std::min(a + b, 255) * c / 255;
        default: return a;
    }
}

C4 tev(const State& st, const C4& primary, const C4* texColor, const C4& fragPrimary, const C4& fragSecondary) {
    const C4 zero{0, 0, 0, 0};
    C4 previous = zero;
    C4 buffer{st.bufferInit[0], st.bufferInit[1], st.bufferInit[2], st.bufferInit[3]};
    C4 nextBuffer = buffer;
    for (int s = 0; s < st.stageCount; s++) {
        const Stage& g = st.stages[s];
        buffer = nextBuffer;
        auto source = [&](u8 id) -> C4 {
            switch (id) {
                case 0: return primary;
                case 1: return fragPrimary;
                case 2: return fragSecondary;
                case 3: return texColor[0];
                case 4: return texColor[1];
                case 5: return texColor[2];
                case 13: return buffer;
                case 14: return {g.constant[0], g.constant[1], g.constant[2], g.constant[3]};
                default: return previous;
            }
        };
        const C4 s0 = source(g.src[0]), s1 = source(g.src[1]), s2 = source(g.src[2]);
        C4 out;
        int rgb[3];
        if (g.colorOp == 6 || g.colorOp == 7) {  // dot3
            const int d = 4 * ((colorChannel(g.mod[0], s0, 0) - 128) * (colorChannel(g.mod[1], s1, 0) - 128) +
                               (colorChannel(g.mod[0], s0, 1) - 128) * (colorChannel(g.mod[1], s1, 1) - 128) +
                               (colorChannel(g.mod[0], s0, 2) - 128) * (colorChannel(g.mod[1], s1, 2) - 128)) / 255;
            rgb[0] = rgb[1] = rgb[2] = std::clamp(d, 0, 255);
        } else {
            for (int ch = 0; ch < 3; ch++)
                rgb[ch] = combine(g.colorOp, colorChannel(g.mod[0], s0, ch), colorChannel(g.mod[1], s1, ch), colorChannel(g.mod[2], s2, ch));
        }
        int alpha;
        if (g.colorOp == 7) {
            alpha = rgb[0];
        } else {
            const C4 a0 = source(g.src[3]), a1 = source(g.src[4]), a2 = source(g.src[5]);
            alpha = combine(g.alphaOp == 6 || g.alphaOp == 7 ? 0 : g.alphaOp, alphaValue(g.mod[3], a0), alphaValue(g.mod[4], a1), alphaValue(g.mod[5], a2));
        }
        const int cs = 1 << g.colorScale, as = 1 << g.alphaScale;
        out = {std::min(rgb[0] * cs, 255), std::min(rgb[1] * cs, 255), std::min(rgb[2] * cs, 255), std::min(alpha * as, 255)};
        previous = out;
        if (s < 4) {
            if (st.updateRgb >> s & 1) nextBuffer.r = out.r, nextBuffer.g = out.g, nextBuffer.b = out.b;
            if (st.updateA >> s & 1) nextBuffer.a = out.a;
        }
    }
    return previous;
}

u8 blendFactor(const State& st, u32 f, int ch, const C4& src, const C4& dst) {
    const int s[4] = {src.r, src.g, src.b, src.a}, d[4] = {dst.r, dst.g, dst.b, dst.a};
    switch (f) {
        case 0: return 0;
        case 1: return 255;
        case 2: return u8(s[ch]);
        case 3: return u8(255 - s[ch]);
        case 4: return u8(d[ch]);
        case 5: return u8(255 - d[ch]);
        case 6: return u8(src.a);
        case 7: return u8(255 - src.a);
        case 8: return u8(dst.a);
        case 9: return u8(255 - dst.a);
        case 10: return st.blendConst[ch];
        case 11: return u8(255 - st.blendConst[ch]);
        case 12: return st.blendConst[3];
        case 13: return u8(255 - st.blendConst[3]);
        default: return ch == 3 ? 255 : u8(std::min(src.a, 255 - dst.a));
    }
}
int blendEq(u32 eq, int s, int d, int sf, int df) {
    switch (eq) {
        case 1: return std::clamp((s * sf - d * df) / 255, 0, 255);
        case 2: return std::clamp((d * df - s * sf) / 255, 0, 255);
        case 3: return std::min(s, d);
        case 4: return std::max(s, d);
        default: return std::min((s * sf + d * df) / 255, 255);
    }
}
int logic(u32 op, int s, int d) {
    switch (op) {
        case 0: return 0;
        case 1: return s & d;
        case 2: return s & ~d & 255;
        case 3: return s;
        case 4: return 255;
        case 5: return ~s & 255;
        case 6: return d;
        case 7: return ~d & 255;
        case 8: return ~(s & d) & 255;
        case 9: return s | d;
        case 10: return ~(s | d) & 255;
        case 11: return s ^ d;
        case 12: return ~(s ^ d) & 255;
        case 13: return ~s & d;
        case 14: return (s | ~d) & 255;
        default: return (~s | d) & 255;
    }
}

u8 stencilOp(u32 op, u8 old, u8 ref) {
    switch (op) {
        case 1: return 0;
        case 2: return ref;
        case 3: return old == 255 ? 255 : u8(old + 1);
        case 4: return old == 0 ? 0 : u8(old - 1);
        case 5: return u8(~old);
        case 6: return u8(old + 1);
        case 7: return u8(old - 1);
        default: return old;
    }
}

void shade(const State& st, int x, int y, float z, float clipW, const C4& primary, const float* tc0, const float* tc1, const float* tc2, float tc0w,
           const float* quat, const float* view) {
    const u32 my = st.height - 1 - u32(y);
    if (st.wBuffer) z *= clipW;  // a W-buffer keeps z * scale + w * offset, not divided by w
    // Depth and stencil.
    u32 depthOff = 0, stored = 0;
    u8 stencil = 0;
    const u32 zmax = st.depthFmt == 0 ? 0xFFFF : 0xFFFFFF;
    const u32 zi = u32(std::clamp(z, 0.0f, 1.0f) * float(zmax));
    if (st.depth) {
        depthOff = tiledOffset(u32(x), my, st.width, st.depthBpp);
        const u8* p = st.depth + depthOff;
        if (st.depthFmt == 0) stored = u32(p[0] | p[1] << 8);
        else stored = u32(p[0] | p[1] << 8 | p[2] << 16);
        if (st.depthFmt == 3) stencil = p[3];
    }
    // Stencil and depth. Without an alpha test the result is the same before the combiners, and hidden
    // pixels then cost no texturing.
    auto depthStencil = [&]() -> bool {
        if (!st.depth) return true;
        if (st.stencilTest && st.depthFmt == 3) {
            const u8 ref = st.stencilRef & st.stencilMask;
            if (!compare(st.stencilFunc, ref, u8(stencil & st.stencilMask))) {
                if (st.stencilWrite) {
                    const u8 n = stencilOp(st.sFail, stencil, st.stencilRef);
                    st.depth[depthOff + 3] = u8((stencil & ~st.stencilWriteMask) | (n & st.stencilWriteMask));
                }
                return false;
            }
        }
        if (st.depthTest && !compare(st.depthFunc, zi, stored)) {
            if (st.stencilTest && st.stencilWrite && st.depthFmt == 3) {
                const u8 n = stencilOp(st.sZFail, stencil, st.stencilRef);
                st.depth[depthOff + 3] = u8((stencil & ~st.stencilWriteMask) | (n & st.stencilWriteMask));
            }
            return false;
        }
        u8* p = st.depth + depthOff;
        if (st.depthWrite) {
            p[0] = u8(zi), p[1] = u8(zi >> 8);
            if (st.depthFmt != 0) p[2] = u8(zi >> 16);
        }
        if (st.stencilTest && st.stencilWrite && st.depthFmt == 3) {
            const u8 n = stencilOp(st.sZPass, stencil, st.stencilRef);
            p[3] = u8((stencil & ~st.stencilWriteMask) | (n & st.stencilWriteMask));
        }
        return true;
    };
    if (!st.alphaTest && !depthStencil()) return;
    if (!st.color && !st.alphaTest) return;
    // Texturing and the combiners.
    C4 texColor[3] = {{0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}};
    if (st.tex[0].on) {
        if (st.tex[0].type == 5) {
            texColor[0] = {0, 0, 0, 0};  // unit 0 switched off by its type
        } else if (st.tex[0].type == 2 && st.tex[0].tex) {
            const int v = shadowLookup(st, st.tex[0], tc0[0], tc0[1], tc0w);
            texColor[0] = {v, v, v, v};
        } else {
            float s = tc0[0], t = tc0[1];
            if (st.tex[0].type == 3 && tc0w != 0.0f) s /= tc0w, t /= tc0w;
            texColor[0] = unpack(sample(st.tex[0], s, t));
        }
    }
    if (st.tex[1].on) texColor[1] = unpack(sample(st.tex[1], tc1[0], tc1[1]));
    if (st.tex[2].on) texColor[2] = unpack(st.tex2UsesTc1 ? sample(st.tex[2], tc1[0], tc1[1]) : sample(st.tex[2], tc2[0], tc2[1]));
    C4 fragPrimary{0, 0, 0, 0}, fragSecondary{0, 0, 0, 0};
    if (st.lighting) {
        const int tex4[4][4] = {{texColor[0].r, texColor[0].g, texColor[0].b, texColor[0].a}, {texColor[1].r, texColor[1].g, texColor[1].b, texColor[1].a},
                                {texColor[2].r, texColor[2].g, texColor[2].b, texColor[2].a}, {0, 0, 0, 0}};
        int p[4], sc[4];
        fragmentLighting(st.light, quat, view, tex4, p, sc);
        fragPrimary = {p[0], p[1], p[2], p[3]};
        fragSecondary = {sc[0], sc[1], sc[2], sc[3]};
    }
    C4 out = tev(st, primary, texColor, fragPrimary, fragSecondary);
    if (st.fog) {
        const float fi = (st.fogFlip ? 1.0f - z : z) * 128.0f;
        const float fl = std::clamp(std::floor(fi), 0.0f, 127.0f);
        const u32 e = st.fogLut[int(fl)];
        const float f = std::clamp(float(e >> 13 & 0x7FF) / 2047.0f + float(s32(e << 19) >> 19) / 2047.0f * (fi - fl), 0.0f, 1.0f);
        out.r = int(f * float(out.r) + (1.0f - f) * float(st.fogColor[0]));
        out.g = int(f * float(out.g) + (1.0f - f) * float(st.fogColor[1]));
        out.b = int(f * float(out.b) + (1.0f - f) * float(st.fogColor[2]));
    }
    if (st.alphaTest) {
        if (!compare(st.alphaFunc, u32(out.a), st.alphaRef)) return;
        if (!depthStencil()) return;
    }
    if (st.fragMode == 3) {  // shadow pass: depth and penumbra into the shadow map, nothing else
        if (st.color) shadowWrite(st, x, my, z, out.g);
        return;
    }
    if (!st.color || !st.colorWrite || !st.writeMask) return;
    u8* cp = st.color + tiledOffset(u32(x), my, st.width, st.colorBpp);
    const u32 xf = colorToTransfer(st.colorFmt);
    if (!st.blend && st.logicOp == 3 && st.writeMask == 15) {
        encodeTransfer(cp, xf, Color{u8(out.r), u8(out.g), u8(out.b), u8(out.a)});
        return;
    }
    const Color dc = decodeTransfer(cp, xf);
    const C4 dst{dc.r, dc.g, dc.b, dc.a};
    C4 res;
    if (st.blend) {
        const int sv[4] = {out.r, out.g, out.b, out.a}, dv[4] = {dst.r, dst.g, dst.b, dst.a};
        int rv[4];
        for (int ch = 0; ch < 4; ch++) {
            const bool alpha = ch == 3;
            const int sf = blendFactor(st, alpha ? st.srcA : st.srcRgb, ch, out, dst), df = blendFactor(st, alpha ? st.dstA : st.dstRgb, ch, out, dst);
            rv[ch] = blendEq(alpha ? st.eqA : st.eqRgb, sv[ch], dv[ch], sf, df);
        }
        res = {rv[0], rv[1], rv[2], rv[3]};
    } else {
        res = {logic(st.logicOp, out.r, dst.r), logic(st.logicOp, out.g, dst.g), logic(st.logicOp, out.b, dst.b), logic(st.logicOp, out.a, dst.a)};
    }
    Color w{u8(st.writeMask & 1 ? res.r : dst.r), u8(st.writeMask & 2 ? res.g : dst.g), u8(st.writeMask & 4 ? res.b : dst.b),
            u8(st.writeMask & 8 ? res.a : dst.a)};
    encodeTransfer(cp, xf, w);
}

}  // namespace

void beginDraw() {
    const u32* r = g_regs;
    const u32 dims = r[0x11E];
    g_build.width = dims & 0x7FF;
    g_build.height = (dims >> 12 & 0x3FF) + 1;
    g_build.colorFmt = r[0x117] >> 16 & 7;
    g_build.colorBpp = colorBytes(g_build.colorFmt);
    const u32 ca = gameAddr(r[0x11D]);
    g_build.colorAddr = ca, g_build.colorSize = g_build.width * g_build.height * g_build.colorBpp;
    g_build.color = ca && memory::isMapped(ca) && memory::isMapped(ca + g_build.width * g_build.height * g_build.colorBpp - 1) ? memory::ptr(ca) : nullptr;
    g_build.depthFmt = r[0x116] & 3;
    g_build.depthBpp = g_build.depthFmt == 0 ? 2 : g_build.depthFmt == 3 ? 4 : 3;
    const u32 da = gameAddr(r[0x11C]);
    g_build.depthAddr = da, g_build.depthSize = g_build.width * g_build.height * g_build.depthBpp;
    g_build.depth = da && memory::isMapped(da) && memory::isMapped(da + g_build.width * g_build.height * g_build.depthBpp - 1) ? memory::ptr(da) : nullptr;
    const u32 dc = r[0x107];
    g_build.depthTest = dc & 1;
    g_build.depthFunc = dc >> 4 & 7;
    g_build.writeMask = dc >> 8 & 15;
    g_build.colorWrite = (r[0x113] & 15) != 0;
    g_build.depthWrite = (dc >> 12 & 1) && (r[0x115] & 2);
    g_build.stencilWrite = (r[0x115] & 1) != 0;
    if (!g_build.colorWrite) g_build.color = nullptr;
    if (!(r[0x114] & 3) && !(r[0x115] & 3)) g_build.depth = nullptr;
    g_build.alphaTest = r[0x104] & 1;
    g_build.alphaFunc = r[0x104] >> 4 & 7;
    g_build.alphaRef = u8(r[0x104] >> 8);
    g_build.stencilTest = r[0x105] & 1;
    g_build.stencilFunc = r[0x105] >> 4 & 7;
    g_build.stencilWriteMask = u8(r[0x105] >> 8);
    g_build.stencilRef = u8(r[0x105] >> 16);
    g_build.stencilMask = u8(r[0x105] >> 24);
    g_build.sFail = r[0x106] & 7, g_build.sZFail = r[0x106] >> 4 & 7, g_build.sZPass = r[0x106] >> 8 & 7;
    g_build.blend = r[0x100] >> 8 & 1;
    g_build.fragMode = r[0x100] & 3;
    g_build.shadowTexReg = r[0x08B];
    g_build.shadowAtten = r[0x130];
    g_build.wBuffer = !(r[0x06D] & 1);
    if (g_build.fragMode == 3) {
        // Shadow pass: the colour buffer (always 4 bytes a pixel) receives depth and penumbra by a fixed "closer"
        // rule; the depth buffer, blending, logic op and colour mask take no part.
        g_build.colorFmt = 0, g_build.colorBpp = 4;
        g_build.colorSize = g_build.width * g_build.height * 4;
        g_build.color = ca && memory::isMapped(ca) && memory::isMapped(ca + g_build.colorSize - 1) ? memory::ptr(ca) : nullptr;
        g_build.depth = nullptr;
        g_build.depthTest = g_build.depthWrite = g_build.stencilTest = g_build.stencilWrite = false;
        g_build.blend = false;
        g_build.writeMask = 15;
    }
    const u32 b = r[0x101];
    g_build.eqRgb = b & 7, g_build.eqA = b >> 8 & 7, g_build.srcRgb = b >> 16 & 15, g_build.dstRgb = b >> 20 & 15, g_build.srcA = b >> 24 & 15, g_build.dstA = b >> 28 & 15;
    g_build.logicOp = r[0x102] & 15;
    for (int k = 0; k < 4; k++) g_build.blendConst[k] = u8(r[0x103] >> (8 * k));
    g_build.cull = r[0x040] & 3;
    g_build.scissorMode = r[0x065] & 3;
    g_build.sx1 = s32(r[0x066] & 0x3FF), g_build.sy1 = s32(r[0x066] >> 16 & 0x3FF), g_build.sx2 = s32(r[0x067] & 0x3FF), g_build.sy2 = s32(r[0x067] >> 16 & 0x3FF);
    static const u32 kTex[3][6] = {{0x081, 0x082, 0x083, 0x085, 0x08E, 0}, {0x091, 0x092, 0x093, 0x095, 0x096, 0}, {0x099, 0x09A, 0x09B, 0x09D, 0x09E, 0}};
    for (int t = 0; t < 3; t++) {
        TexUnit& u = g_build.tex[t];
        u.on = r[0x080] >> t & 1;
        u.tex = nullptr;
        if (!u.on) continue;
        const u32 dimsT = r[kTex[t][1]], param = r[kTex[t][2]];
        u.border = r[kTex[t][0]];
        u.linear = param >> 1 & 1;
        u.wrapT = param >> 8 & 7;
        u.wrapS = param >> 12 & 7;
        u.type = param >> 28 & 7;
        const u32 addr = gameAddr(r[kTex[t][3]]);
        u.addr = addr, u.width = dimsT >> 16 & 0x7FF, u.height = dimsT & 0x7FF, u.format = r[kTex[t][4]] & 15;
        if (hwRenderer() && hwRenderer()->hasSurface(addr, u.width, u.height)) continue;  // drawn on the card: used from there
        const u32 tbytes = textureBytes(u.format, u.width, u.height);
        if (targetsOverlap(addr, tbytes)) flushDraws();
        syncMemory(addr, tbytes);
        u.tex = getTexture(addr, u.width, u.height, u.format);
        if (!u.tex) u.on = false;
    }
    g_build.tex2UsesTc1 = r[0x080] >> 13 & 1;
    static const u32 kStage[6] = {0x0C0, 0x0C8, 0x0D0, 0x0D8, 0x0F0, 0x0F8};
    for (int s = 0; s < 6; s++) {
        const u32* g = r + kStage[s];
        Stage& sg = g_build.stages[s];
        sg.src[0] = u8(g[0] & 15), sg.src[1] = u8(g[0] >> 4 & 15), sg.src[2] = u8(g[0] >> 8 & 15);
        sg.src[3] = u8(g[0] >> 16 & 15), sg.src[4] = u8(g[0] >> 20 & 15), sg.src[5] = u8(g[0] >> 24 & 15);
        sg.mod[0] = u8(g[1] & 15), sg.mod[1] = u8(g[1] >> 4 & 15), sg.mod[2] = u8(g[1] >> 8 & 15);
        sg.mod[3] = u8(g[1] >> 12 & 7), sg.mod[4] = u8(g[1] >> 16 & 7), sg.mod[5] = u8(g[1] >> 20 & 7);
        sg.colorOp = u8(g[2] & 15), sg.alphaOp = u8(g[2] >> 16 & 15);
        for (int k = 0; k < 4; k++) sg.constant[k] = u8(g[3] >> (8 * k));
        sg.colorScale = u8(g[4] & 3), sg.alphaScale = u8(g[4] >> 16 & 3);
        if (sg.colorScale == 3) sg.colorScale = 2;
        if (sg.alphaScale == 3) sg.alphaScale = 2;
    }
    g_build.stageCount = 0;
    for (int s = 0; s < 6; s++) {
        const Stage& g = g_build.stages[s];
        const bool pass = g.colorOp == 0 && g.alphaOp == 0 && g.src[0] == 15 && g.src[3] == 15 && g.mod[0] == 0 && g.mod[3] == 0 &&
                          g.colorScale == 0 && g.alphaScale == 0;
        if (!pass) g_build.stageCount = s + 1;
    }
    g_build.updateRgb = u8(r[0x0E0] >> 8 & 15);
    g_build.updateA = u8(r[0x0E0] >> 12 & 15);
    for (int k = 0; k < 4; k++) g_build.bufferInit[k] = u8(r[0x0FD] >> (8 * k));
    snapshotLighting(g_build.light);
    g_build.lighting = g_build.light.enabled;
    if (g_build.lighting) {  // only when a combiner stage reads the lighting results
        bool used = false;
        for (int st = 0; st < g_build.stageCount; st++)
            for (int k = 0; k < 6; k++) used |= g_build.stages[st].src[k] == 1 || g_build.stages[st].src[k] == 2;
        g_build.lighting = used;
    }
    g_build.fog = (r[0x0E0] & 7) == 5;
    g_build.fogFlip = r[0x0E0] >> 16 & 1;
    for (int k = 0; k < 3; k++) g_build.fogColor[k] = u8(r[0x0E1] >> (8 * k));
    if (g_build.fog) memcpy(g_build.fogLut, fogLut(), sizeof g_build.fogLut);
    {  // GM_SHADOW_LOG: draws that render or read shadow maps
        static const bool shadowLog = getenv("GM_SHADOW_LOG") != nullptr;
        static int logged = 0;
        const u32 mode = r[0x100] & 3;
        bool shadowTex = false;
        for (int t = 0; t < 3; t++) shadowTex |= (r[0x080] >> t & 1) && ((r[t == 0 ? 0x083 : t == 1 ? 0x093 : 0x09B] >> 28 & 7) == 2 || (r[t == 0 ? 0x083 : t == 1 ? 0x093 : 0x09B] >> 28 & 7) == 4);
        static int loggedMode = 0, totalMode = 0, totalTex = 0;
        static int wbufNormal = 0, zbufNormal = 0;
        if (shadowLog) {
            totalMode += mode != 0, totalTex += shadowTex;
            if (mode == 0) ((r[0x06D] & 1) ? zbufNormal : wbufNormal)++;
            if ((totalMode + totalTex) % 5000 == 1) logf("shadow: normal draws with W-buffer %d, with Z-buffer %d", wbufNormal, zbufNormal);
            if ((totalMode + totalTex) % 5000 == 1) logf("shadow: %d draws in shadow/gas mode, %d reading shadow textures so far", totalMode, totalTex);
        }
        if (shadowLog && ((mode != 0 && loggedMode < 40) || (shadowTex && logged < 20))) {
            (mode != 0 ? loggedMode : logged)++;
            logf("shadow: 6D %08X 4C %08X 4D %08X 4E %08X 81 %08X 104 %08X E0 %08X 107 %08X 112-115 %X%X%X%X stage0 %08X %08X %08X", r[0x06D], r[0x04C], r[0x04D], r[0x04E],
                 r[0x081], r[0x104], r[0x0E0], r[0x107], r[0x112] & 15, r[0x113] & 15, r[0x114] & 15, r[0x115] & 15, r[0x0C0], r[0x0C1], r[0x0C2]);
            logf("shadow: mode %u colour %08X %ux%u fmt %u depth %08X fmt %u depthTest %u func %u write %u | tex on %X type0 %u type1 %u type2 %u t0 %08X %ux%u fmt %u | 0x8B %08X 0x130 %08X | light %u cfg0 %08X cfg1 %08X | colourmask %X blend %u",
                 mode, g_build.colorAddr, g_build.width, g_build.height, g_build.colorFmt, g_build.depthAddr, g_build.depthFmt, g_build.depthTest, g_build.depthFunc,
                 g_build.depthWrite, r[0x080] & 7, r[0x083] >> 28 & 7, r[0x093] >> 28 & 7, r[0x09B] >> 28 & 7, gameAddr(r[0x085]), r[0x082] >> 16 & 0x7FF,
                 r[0x082] & 0x7FF, r[0x08E] & 15, r[0x08B], r[0x130], g_build.lighting, r[0x1C3], r[0x1C4], g_build.writeMask, g_build.blend);
        }
    }
    commitDraw();
}

namespace {

// A triangle made ready for rasterizing: fixed-point corners in drawing order, the fill rule biases, its
// bounding box and the attributes divided by w.
struct Setup {
    s64 X[3], Y[3], bias[3];
    s32 minX, maxX, minY, maxY;
    float inv;
    float attr[3][20], iw[3], z[3];
};

bool setupTriangle(const State& st, const Vertex& va, const Vertex& vb, const Vertex& vc, Setup& S) {
    if (!st.color && !st.depth) return false;
    const Vertex* v[3] = {&va, &vb, &vc};
    auto fix = [](float f) { return s64(std::lround(f * 16.0f)); };
    s64* X = S.X;
    s64* Y = S.Y;
    for (int k = 0; k < 3; k++) X[k] = fix(v[k]->pos[0]), Y[k] = fix(v[k]->pos[1]);
    s64 ar = (X[1] - X[0]) * (Y[2] - Y[0]) - (X[2] - X[0]) * (Y[1] - Y[0]);
    auto swap12 = [&]() {
        std::swap(v[1], v[2]);
        std::swap(X[1], X[2]);
        std::swap(Y[1], Y[2]);
        ar = -ar;
    };
    if (st.cull == 1) {
        if (ar >= 0) return false;
        swap12();
    } else if (st.cull == 2) {
        if (ar <= 0) return false;
    } else if (ar < 0) {
        swap12();
    }
    if (ar == 0) return false;
    s64 minX = std::min({X[0], X[1], X[2]}) >> 4, maxX = std::max({X[0], X[1], X[2]}) >> 4;
    s64 minY = std::min({Y[0], Y[1], Y[2]}) >> 4, maxY = std::max({Y[0], Y[1], Y[2]}) >> 4;
    minX = std::max<s64>(minX, 0), minY = std::max<s64>(minY, 0);
    maxX = std::min<s64>(maxX, s64(st.width) - 1), maxY = std::min<s64>(maxY, s64(st.height) - 1);
    if (st.scissorMode == 3) {
        minX = std::max<s64>(minX, st.sx1), minY = std::max<s64>(minY, st.sy1);
        maxX = std::min<s64>(maxX, st.sx2), maxY = std::min<s64>(maxY, st.sy2);
    }
    if (minX > maxX || minY > maxY) return false;
    S.minX = s32(minX), S.maxX = s32(maxX), S.minY = s32(minY), S.maxY = s32(maxY);
    // The fill rule: pixels exactly on a right or flat bottom edge belong to the neighbour.
    auto rightOrBottom = [&](int p, int a, int b) {
        if (Y[a] == Y[b]) return Y[p] < Y[a];
        return X[p] < X[a] + (X[b] - X[a]) * (Y[p] - Y[a]) / (Y[b] - Y[a]);
    };
    S.bias[0] = rightOrBottom(0, 1, 2) ? -1 : 0, S.bias[1] = rightOrBottom(1, 2, 0) ? -1 : 0, S.bias[2] = rightOrBottom(2, 0, 1) ? -1 : 0;
    for (int k = 0; k < 3; k++) {
        const Vertex& p = *v[k];
        S.iw[k] = p.pos[3];
        S.z[k] = p.pos[2];
        const float vals[20] = {p.color[0], p.color[1], p.color[2], p.color[3], p.tc0[0], p.tc0[1], p.tc1[0], p.tc1[1], p.tc2[0], p.tc2[1], p.tc0w, 0,
                                p.quat[0], p.quat[1], p.quat[2], p.quat[3], p.view[0], p.view[1], p.view[2], 0};
        for (int j = 0; j < 20; j++) S.attr[k][j] = vals[j] * S.iw[k];
    }
    S.inv = 1.0f / float(ar);
    return true;
}

// Rasterizes the rows of a triangle that belong to one band set: rows whose 8-row group % bands == band.
u64 rasterize(const State& st, const Setup& S, int band, int bands) {
    const s64* X = S.X;
    const s64* Y = S.Y;
    auto edge = [&](int a, int b, s64 px, s64 py) { return (X[b] - X[a]) * (py - Y[a]) - (Y[b] - Y[a]) * (px - X[a]); };
    const int used = st.lighting ? 19 : 11;
    u64 shaded = 0;
    for (s64 y = S.minY; y <= S.maxY; y++) {
        if (int((y >> 3) % bands) != band) {
            y |= 7;  // to the end of this 8-row group
            continue;
        }
        const s64 py = y * 16 + 8;
        // The span of this row inside all three edges: each edge is linear in x.
        static const int kEdge[3][2] = {{1, 2}, {2, 0}, {0, 1}};
        s64 start[3], step[3];
        s64 xs = S.minX, xe = S.maxX;
        const s64 px0 = s64(S.minX) * 16 + 8;
        bool empty = false;
        for (int e = 0; e < 3; e++) {
            const int a = kEdge[e][0], b = kEdge[e][1];
            start[e] = edge(a, b, px0, py) + S.bias[e];
            step[e] = -(Y[b] - Y[a]) * 16;
            if (step[e] == 0) {
                if (start[e] < 0) empty = true;
            } else if (step[e] > 0) {
                if (start[e] < 0) xs = std::max(xs, S.minX + (-start[e] + step[e] - 1) / step[e]);
            } else {
                if (start[e] < 0) empty = true;
                else xe = std::min(xe, S.minX + start[e] / -step[e]);
            }
        }
        if (empty || xs > xe) continue;
        s64 w0 = start[0] + step[0] * (xs - S.minX), w1 = start[1] + step[1] * (xs - S.minX), w2 = start[2] + step[2] * (xs - S.minX);
        for (s64 x = xs; x <= xe; x++, w0 += step[0], w1 += step[1], w2 += step[2]) {
            if (w0 < 0 || w1 < 0 || w2 < 0) continue;
            if (st.scissorMode == 1 && x >= st.sx1 && x <= st.sx2 && y >= st.sy1 && y <= st.sy2) continue;
            const float l0 = float(w0) * S.inv, l1 = float(w1) * S.inv, l2 = float(w2) * S.inv;
            const float w = 1.0f / (l0 * S.iw[0] + l1 * S.iw[1] + l2 * S.iw[2]);
            float a[20];
            for (int j = 0; j < used; j++) a[j] = (l0 * S.attr[0][j] + l1 * S.attr[1][j] + l2 * S.attr[2][j]) * w;
            const C4 primary{std::clamp(int(a[0] * 255.0f + 0.5f), 0, 255), std::clamp(int(a[1] * 255.0f + 0.5f), 0, 255),
                             std::clamp(int(a[2] * 255.0f + 0.5f), 0, 255), std::clamp(int(a[3] * 255.0f + 0.5f), 0, 255)};
            shade(st, int(x), int(y), l0 * S.z[0] + l1 * S.z[1] + l2 * S.z[2], w, primary, a + 4, a + 6, a + 8, a[10], a + 12, a + 16);
            shaded++;
        }
    }
    return shaded;
}

std::vector<Batch> g_batch;
size_t g_batchUsed = 0;

bool overlaps(u32 a, u32 asz, u32 b, u32 bsz) { return a && b && a < b + bsz && b < a + asz; }

bool targetsOverlap(u32 addr, u32 size) {
    for (size_t d = 0; d < g_batchUsed; d++) {
        const State& t = g_batch[d].st;
        if ((t.color && overlaps(addr, size, t.colorAddr, t.colorSize)) || (t.depth && overlaps(addr, size, t.depthAddr, t.depthSize))) return true;
    }
    return false;
}

void commitDraw() {
    if (g_batchUsed == g_batch.size()) g_batch.emplace_back();
    g_batch[g_batchUsed].st = g_build;
    g_batch[g_batchUsed].tris.clear();
    g_batch[g_batchUsed].gpu.reset();
    g_batchUsed++;
}

// GM_SHADOW_DUMP=folder (tests): every 10 emulated seconds, each shadow map as the first draw reading it then sees it,
// in the Direct3D 11 renderer's files: <seconds>-<address>-<width>x<height>.bin, 32-bit words depth << 8 | penumbra,
// rows top-down. With GM_SHADOW_LOG=2 also .mixed: one byte per pixel, 1 where it was counted since the last dump.
void dumpShadowMap(const char* dir, const TexUnit& u) {
    static u64 period = 0;
    static std::vector<u32> dumped;
    if (!u.on || u.type != 2 || !u.tex) return;
    const u64 now = kernel::now() / (10 * kernel::kTicksPerSecond);
    if (now != period) period = now, dumped.clear();
    if (!period || std::find(dumped.begin(), dumped.end(), u.addr) != dumped.end()) return;
    dumped.push_back(u.addr);
    char name[96];
    snprintf(name, sizeof name, "%03llu-%08X-%ux%u", (unsigned long long)(period * 10), u.addr, u.tex->width, u.tex->height);
    const std::string base = (fs::path(dir) / name).string();
    if (FILE* f = fopen((base + ".bin").c_str(), "wb")) fwrite(u.tex->texels.data(), 4, u.tex->texels.size(), f), fclose(f);
    auto it = g_mixed.maps.find(u.addr);
    if (it != g_mixed.maps.end() && it->second.flagged.size() == u.tex->texels.size()) {
        if (FILE* f = fopen((base + ".mixed").c_str(), "wb")) fwrite(it->second.flagged.data(), 1, it->second.flagged.size(), f), fclose(f);
        std::fill(it->second.flagged.begin(), it->second.flagged.end(), 0);
    }
}

// Before the software rasterizer draws a batch: the dumps of the maps its draws read, the counter's bookkeeping.
void shadowTestsBefore() {
    static const char* const dumpDir = getenv("GM_SHADOW_DUMP");
    if (dumpDir)
        for (size_t d = 0; d < g_batchUsed; d++) dumpShadowMap(dumpDir, g_batch[d].st.tex[0]);
    if (!mixedCheck()) return;
    g_mixed.batchMap.assign(g_batchUsed, nullptr);
    g_mixed.batchPixels.assign(g_batchUsed, 0);
    g_mixed.batchKinds.assign(g_batchUsed, 0);
    for (size_t d = 0; d < g_batchUsed; d++) {
        const State& st = g_batch[d].st;
        if (st.fragMode != 3 || !st.color) continue;
        MixedMap& m = g_mixed.maps[st.colorAddr];
        const size_t n = size_t(st.width) * st.height;
        if (m.soft.size() != n) m.soft.assign(n, 0), m.flagged.assign(n, 0);
        g_mixed.batchMap[d] = &m;
    }
}

void shadowTestsAfter() {
    if (!mixedCheck()) return;
    for (size_t d = 0; d < g_batchUsed; d++) {
        if (!g_mixed.batchMap[d]) continue;
        g_mixed.shadowDraws++;
        g_mixed.mixedKinds += g_mixed.batchKinds[d] == 3;
        if (!g_mixed.batchPixels[d]) continue;
        g_mixed.draws++, g_mixed.pixels += g_mixed.batchPixels[d];
        if (g_mixed.draws <= 40)
            logf("shadow: a draw into %08X has %u pixels where a hard caster follows a soft one", g_batch[d].st.colorAddr, g_mixed.batchPixels[d]);
    }
    g_mixed.serial += u32(g_batchUsed);
    const u64 period = kernel::now() / (10 * kernel::kTicksPerSecond);
    if (period != g_mixed.period) {
        g_mixed.period = period;
        logf("shadow: at %llu s %llu shadow draws, %llu of them with hard and soft casters, %llu with %llu pixels where a hard caster follows a soft one",
             (unsigned long long)(period * 10), (unsigned long long)g_mixed.shadowDraws, (unsigned long long)g_mixed.mixedKinds,
             (unsigned long long)g_mixed.draws, (unsigned long long)g_mixed.pixels);
    }
}

}  // namespace

HwRenderer* g_hw = nullptr;
void setHwRenderer(HwRenderer* r) { g_hw = r; }
HwRenderer* hwRenderer() { return g_hw; }

void syncMemory(u32 addr, u32 size) {
    if (!g_hw || !size) return;
    if (targetsOverlap(addr, size)) flushDraws();  // only when a waiting draw renders there
    g_hw->syncToMemory(addr, size);
}

void discardMemory(u32 addr, u32 size) {
    if (!g_hw || !size) return;
    if (targetsOverlap(addr, size)) flushDraws();
    g_hw->discard(addr, size);
    g_hw->syncToMemory(addr, size);  // what only partly overlaps is still written back
}

void flushDraws() {
    if (!g_batchUsed) return;
    if (g_hw) {
        const auto t0 = std::chrono::steady_clock::now();
        g_hw->draw(g_batch.data(), g_batchUsed);
        stats().rasterSeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        for (size_t d = 0; d < g_batchUsed; d++) g_batch[d].tris.clear(), g_batch[d].gpu.reset();
        g_batchUsed = 0;
        return;
    }
    const auto started = std::chrono::steady_clock::now();
    shadowTestsBefore();
    // All triangles of the batch, set up once each (in parallel), then sorted into the bands they touch.
    static std::vector<std::pair<u32, const std::array<Vertex, 3>*>> tris;
    static std::vector<Setup> setups;
    static std::vector<u8> valid;
    tris.clear();
    for (size_t d = 0; d < g_batchUsed; d++)
        for (const auto& t : g_batch[d].tris) tris.push_back({u32(d), &t});
    setups.resize(tris.size());
    valid.assign(tris.size(), 0);
    const int chunks = int((tris.size() + 255) / 256);
    parallelFor(chunks, [&](int c) {
        const size_t e = std::min(tris.size(), size_t(c + 1) * 256);
        for (size_t k = size_t(c) * 256; k < e; k++) {
            const auto& t = *tris[k].second;
            valid[k] = setupTriangle(g_batch[tris[k].first].st, t[0], t[1], t[2], setups[k]);
        }
    });
    const int bands = workerCount();
    static std::vector<std::vector<u32>> lists;
    lists.resize(size_t(bands));
    for (auto& l : lists) l.clear();
    for (size_t k = 0; k < tris.size(); k++) {
        if (!valid[k]) continue;
        const int g0 = setups[k].minY >> 3, g1 = setups[k].maxY >> 3;
        if (g1 - g0 + 1 >= bands) {
            for (auto& l : lists) l.push_back(u32(k));
        } else {
            for (int g = g0; g <= g1; g++) lists[size_t(g % bands)].push_back(u32(k));
        }
    }
    std::atomic<u64> pixels{0};
    parallelFor(bands, [&](int band) {
        u64 n = 0;
        for (u32 k : lists[size_t(band)]) {
            t_batch = tris[k].first;
            n += rasterize(g_batch[tris[k].first].st, setups[k], band, bands);
        }
        pixels += n;
    });
    stats().pixels += pixels;
    shadowTestsAfter();
    // The software rasterizer wrote its targets, which may be textures of later draws.
    for (size_t d = 0; d < g_batchUsed; d++) {
        const State& t = g_batch[d].st;
        if (t.color) textureMemoryChanged(t.colorAddr, t.colorSize);
        if (t.depth) textureMemoryChanged(t.depthAddr, t.depthSize);
    }
    for (size_t d = 0; d < g_batchUsed; d++) g_batch[d].tris.clear();
    g_batchUsed = 0;
    stats().rasterSeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
}

GpuDraw& makeGpuDraw() {
    auto& b = g_batch[g_batchUsed - 1];
    b.gpu = std::make_shared<GpuDraw>();
    return *b.gpu;
}

void addTriangle(const Vertex& a, const Vertex& b, const Vertex& c) {
    if (g_batchUsed) g_batch[g_batchUsed - 1].tris.push_back({a, b, c});
}

}  // namespace pica
