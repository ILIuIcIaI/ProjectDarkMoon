// The command processor and the geometry part of the PICA200: registers, vertex loading, the vertex shader,
// primitive assembly, clipping and the viewport.
#include "core/gpu/pica.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <map>
#include <vector>

#include "core/gpu/lighting.h"
#include "core/gpu/pool.h"
#include "core/gpu/raster.h"
#include "core/gpu/shader_hlsl.h"
#include "core/gpu/texture.h"
#include "core/kernel/kernel.h"
#include "core/memory.h"

namespace pica {

int g_debugDraws = 0;
bool g_skipDraws = false;
u32 g_regs[0x300];
ShaderState g_vs;

namespace {

Stats g_stats;
Vec4 g_defaultAttr[16];
u32 g_fogLut[128];
u32 g_defaultWords[3], g_defaultCount = 0;

constexpr float kEpsilon = 0.00001f;

u32 physToGame(u32 pa) {
    const u32 a = kernel::fromPhysical(pa);
    return a;
}

// Whether `bytes` bytes at game address a can be read (a vertex's attribute; 0 when the physical address had no
// game address).
bool readable(u32 a, u32 bytes) { return a && memory::isMapped(a) && memory::isMapped(a + bytes - 1); }

// ---- Immediate attribute and uniform packing: three words hold four 24-bit floats (w, z, y, x).
Vec4 unpack24(const u32* w) {
    return {f24(w[2] & 0xFFFFFF), f24(((w[1] & 0xFFFF) << 8) | (w[2] >> 24)), f24(((w[0] & 0xFF) << 16) | (w[1] >> 16)), f24(w[0] >> 8)};
}

// ---- Vertex output to the rasterizer's attributes.
Vertex makeVertex(const Vec4* out) {
    Vertex v;
    const u32 total = g_regs[0x04F] & 7, mask = g_regs[0x2BD] & 0xFFFF;
    u32 reg = 0;
    for (u32 k = 0; k < total && k < 7; k++) {
        while (reg < 16 && !(mask >> reg & 1)) reg++;
        if (reg >= 16) break;
        const Vec4& o = out[reg++];
        const u32 map = g_regs[0x050 + k];
        for (int comp = 0; comp < 4; comp++) {
            const u32 sem = map >> (8 * comp) & 0x1F;
            const float x = o[size_t(comp)];
            if (sem <= 3) v.pos[sem] = x;
            else if (sem <= 7) v.quat[sem - 4] = x;
            else if (sem <= 11) v.color[sem - 8] = std::fmin(std::fabs(x), 1.0f);
            else if (sem <= 13) v.tc0[sem - 12] = x;
            else if (sem <= 15) v.tc1[sem - 14] = x;
            else if (sem == 16) v.tc0w = x;
            else if (sem >= 18 && sem <= 20) v.view[sem - 18] = x;
            else if (sem == 22 || sem == 23) v.tc2[sem - 22] = x;
        }
    }
    return v;
}

Vertex lerp(const Vertex& a, const Vertex& b, float t) {
    Vertex r;
    auto mix = [t](float x, float y) { return x + (y - x) * t; };
    for (int k = 0; k < 4; k++) r.pos[k] = mix(a.pos[k], b.pos[k]), r.quat[k] = mix(a.quat[k], b.quat[k]), r.color[k] = mix(a.color[k], b.color[k]);
    for (int k = 0; k < 2; k++) r.tc0[k] = mix(a.tc0[k], b.tc0[k]), r.tc1[k] = mix(a.tc1[k], b.tc1[k]), r.tc2[k] = mix(a.tc2[k], b.tc2[k]);
    r.tc0w = mix(a.tc0w, b.tc0w);
    for (int k = 0; k < 3; k++) r.view[k] = mix(a.view[k], b.view[k]);
    return r;
}

// Clips against the view volume (-w <= x, y <= w, -w <= z <= 0, w > 0) and draws the result as a fan.
void clipAndDraw(const Vertex& a, const Vertex& b, const Vertex& c) {
    static const float kPlanes[7][4] = {{-1, 0, 0, 1}, {1, 0, 0, 1}, {0, -1, 0, 1}, {0, 1, 0, 1}, {0, 0, -1, 0}, {0, 0, 1, 1}, {0, 0, 0, 1}};
    auto dist = [](const Vertex& v, int p) {
        const float* k = kPlanes[p];
        return k[0] * v.pos[0] + k[1] * v.pos[1] + k[2] * v.pos[2] + k[3] * v.pos[3] - (p == 6 ? kEpsilon : 0.0f);
    };
    Vertex buf[2][12];
    int n = 3;
    buf[0][0] = a, buf[0][1] = b, buf[0][2] = c;
    int cur = 0;
    for (int p = 0; p < 7; p++) {
        // Skip planes all vertices are inside of.
        bool allIn = true;
        for (int k = 0; k < n; k++)
            if (dist(buf[cur][k], p) < 0) allIn = false;
        if (allIn) continue;
        int m = 0;
        for (int k = 0; k < n && m < 11; k++) {
            const Vertex& v0 = buf[cur][k];
            const Vertex& v1 = buf[cur][(k + 1) % n];
            const float d0 = dist(v0, p), d1 = dist(v1, p);
            if (d0 >= 0) buf[cur ^ 1][m++] = v0;
            if ((d0 >= 0) != (d1 >= 0) && m < 11) buf[cur ^ 1][m++] = lerp(v0, v1, d0 / (d0 - d1));
        }
        cur ^= 1;
        n = m;
        if (n < 3) return;
    }
    // To screen space.
    const float hw = f24(g_regs[0x041]), hh = f24(g_regs[0x043]);
    const s32 vx = s32(g_regs[0x068] << 22) >> 22, vy = s32((g_regs[0x068] >> 16) << 22) >> 22;
    const float zScale = f24(g_regs[0x04D]), zOffset = f24(g_regs[0x04E]);
    for (int k = 0; k < n; k++) {
        Vertex& v = buf[cur][k];
        const float iw = 1.0f / v.pos[3];
        v.pos[0] = (v.pos[0] * iw + 1.0f) * hw + float(vx);
        v.pos[1] = (v.pos[1] * iw + 1.0f) * hh + float(vy);
        v.pos[2] = v.pos[2] * iw * zScale + zOffset;
        v.pos[3] = iw;
    }
    for (int k = 1; k + 1 < n; k++) addTriangle(buf[cur][0], buf[cur][k], buf[cur][k + 1]);
    g_stats.triangles++;
}

// ---- Drawing

struct AttributeSource {
    u32 addr = 0, stride = 0, type = 0, count = 0;
    bool fixed = true;
};

void draw(bool indexed) {
    const auto drawStart = std::chrono::steady_clock::now();
    const u64 pixelsBefore = g_stats.pixels, trianglesBefore = g_stats.triangles;
    beginDraw();
    g_stats.beginSeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - drawStart).count();
    g_stats.draws++;
    const u32 base = (g_regs[0x200] & 0x1FFFFFFF) * 8;
    const u64 fmt64 = u64(g_regs[0x201]) | u64(g_regs[0x202] & 0xFFFF) << 32;
    const u32 fixedMask = g_regs[0x202] >> 16 & 0xFFF, attrCount = (g_regs[0x202] >> 28) + 1;
    AttributeSource src[12];
    for (u32 i = 0; i < 12; i++) {
        src[i].type = u32(fmt64 >> (4 * i)) & 3;
        src[i].count = (u32(fmt64 >> (4 * i)) >> 2 & 3) + 1;
        src[i].fixed = true;
    }
    static const u32 kTypeSize[4] = {1, 1, 2, 4};
    for (u32 l = 0; l < 12; l++) {
        const u32 offset = g_regs[0x203 + l * 3], lo = g_regs[0x204 + l * 3], hi = g_regs[0x205 + l * 3];
        const u32 comps = hi >> 28, stride = hi >> 16 & 0xFF;
        u32 at = 0;
        for (u32 k = 0; k < comps && k < 12; k++) {
            const u32 id = k < 8 ? (lo >> (4 * k) & 15) : (hi >> (4 * (k - 8)) & 15);
            if (id < 12) {
                const u32 size = kTypeSize[src[id].type];
                at = (at + size - 1) & ~(size - 1);
                src[id].addr = base + offset + at;
                src[id].stride = stride;
                src[id].fixed = (fixedMask >> id) & 1;
                at += size * src[id].count;
            } else {
                at = (at + 3) & ~3u;
                at += (id - 11) * 4;
            }
        }
    }
    u32 count = g_regs[0x228];
    const u32 first = g_regs[0x22A];
    if (g_debugDraws > 0) {
        g_debugDraws--;
        logf("draw %s count %u first %u topology %u target %08X %ux%u vsout %u", indexed ? "indexed" : "arrays", count, first, g_regs[0x25E] >> 8 & 3,
             (g_regs[0x11D] & 0x0FFFFFFF) * 8, g_regs[0x11E] & 0x7FF, (g_regs[0x11E] >> 12 & 0x3FF) + 1, g_regs[0x04F] & 7);
    }
    const u32 indexInfo = g_regs[0x227];
    const bool index16 = indexInfo >> 31;
    const u32 indexAddr = physToGame(base + (indexInfo & 0x0FFFFFFF));
    // An index list outside the game's memory (the 3DS reads whatever is there): the draw is left out rather than
    // reading memory that is not there.
    if (indexed && count &&
        (!indexAddr || !memory::isMapped(indexAddr) || !memory::isMapped(indexAddr + count * (index16 ? 2 : 1) - 1))) {
        static int told = 0;
        if (told < 5) told++, logf("gpu: a draw's index list at %08X lies outside the game's memory; the draw is left out", base + (indexInfo & 0x0FFFFFFF));
        count = 0;
    }
    const u32 topology = g_regs[0x25E] >> 8 & 3;
    // The input register each attribute goes to.
    const u64 inputMap = u64(g_regs[0x2BB]) | u64(g_regs[0x2BC]) << 32;

    // The vertices the draw uses, each shaded once, spread over the worker threads.
    static std::vector<u32> indices, unique;
    static std::vector<int> slot(65536, -1);
    static std::vector<int> refs;
    static std::vector<Vertex> shaded;
    indices.resize(count);
    refs.resize(count);
    unique.clear();
    for (u32 n = 0; n < count; n++) {
        if (indexed) indices[n] = index16 ? memory::read<u16>(indexAddr + n * 2) : memory::read<u8>(indexAddr + n);
        else indices[n] = first + n;
    }
    // On the graphics card, when the hardware renderer can run this vertex shader program.
    g_stats.indexSeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - drawStart).count();
    if (HwRenderer* hw = hwRenderer(); hw && count) {
        static u64 keyVersion = ~0ull, key = 0;
        if (keyVersion != g_shaderVersion) keyVersion = g_shaderVersion, key = vertexShaderKey();
        const auto tk = std::chrono::steady_clock::now();
        const bool onCard = hw->useVertexShader(key);
        g_stats.beginSeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - tk).count();
        if (onCard) {
            GpuDraw& g = makeGpuDraw();
            g.shader = key;
            u32 lo = ~0u, hi = 0;
            for (u32 n = 0; n < count; n++) lo = std::min(lo, indices[n]), hi = std::max(hi, indices[n]);
            // Load the index range, or only the vertices used when they are spread thin over a large range.
            static std::vector<u32> used;
            used.clear();
            const bool sparse = indexed && hi - lo + 1 > count * 2 + 64;
            if (sparse) {
                for (u32 n = 0; n < count; n++) {
                    int& sl = slot[indices[n] & 0xFFFF];
                    if (sl < 0) sl = int(used.size()), used.push_back(indices[n]);
                    indices[n] = u32(sl);
                }
                for (u32 u : used) slot[u & 0xFFFF] = -1;
                lo = 0;
            }
            const u32 nverts = sparse ? u32(used.size()) : hi - lo + 1, na = std::min(attrCount, 12u);
            g.attrCount = na;
            g.vertices.resize(size_t(nverts) * na * 4);
            float* outv = g.vertices.data();
            // Each attribute's data as a host pointer (the whole range checked once), so the loop reads it directly.
            const u8* ptrs[12] = {};
            static const bool noPtrs = getenv("GM_NO_ATTR_PTRS") != nullptr;
            for (u32 i = 0; i < na && !noPtrs; i++) {
                if (src[i].fixed || !src[i].addr) continue;
                const u32 firstIndex = sparse ? *std::min_element(used.begin(), used.end()) : lo;
                const u32 lastIndex = sparse ? *std::max_element(used.begin(), used.end()) : hi;
                const u32 a0 = physToGame(src[i].addr + firstIndex * src[i].stride);
                const u32 a1 = physToGame(src[i].addr + lastIndex * src[i].stride) + src[i].count * kTypeSize[src[i].type];
                if (a0 && a1 > a0 && a1 - a0 == (lastIndex - firstIndex) * src[i].stride + src[i].count * kTypeSize[src[i].type] && memory::isMapped(a0) &&
                    memory::isMapped(a1 - 1))
                    ptrs[i] = memory::ptr(a0) - size_t(firstIndex) * src[i].stride;
            }
            // The same bytes as a draw before: the card still has the vertices, nothing to load.
            u64 vkey = 0;
            if (!noPtrs) {
                auto mix = [](u64 h, u64 v) { h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2); return h * 0xFF51AFD7ED558CCDull; };
                u64 h = mix(mix(mix(0x51ED27u, nverts), na), sparse);
                bool ok = true;
                const u32 firstIndex = sparse ? *std::min_element(used.begin(), used.end()) : lo;
                const u32 lastIndex = sparse ? *std::max_element(used.begin(), used.end()) : hi;
                u32 hashedAddr[12], hashedStride[12], hashedCount = 0;
                for (u32 i = 0; i < na && ok; i++) {
                    h = mix(h, u64(src[i].fixed) | u64(src[i].type) << 1 | u64(src[i].count) << 3 | u64(src[i].stride) << 8 | u64(src[i].addr) << 32);
                    if (src[i].fixed || !src[i].addr) {
                        u64 d[2];
                        memcpy(d, g_defaultAttr[i].data(), 16);
                        h = mix(mix(h, d[0]), d[1]);
                        continue;
                    }
                    if (!ptrs[i]) {
                        ok = false;
                        break;
                    }
                    bool seen = false;  // attributes of one interleaved buffer: its bytes once
                    for (u32 k = 0; k < hashedCount; k++)
                        if (hashedStride[k] == src[i].stride && src[i].addr - hashedAddr[k] + src[i].stride < 2 * src[i].stride) seen = true;
                    if (seen) continue;
                    hashedAddr[hashedCount] = src[i].addr, hashedStride[hashedCount++] = src[i].stride;
                    const u8* p = ptrs[i] + size_t(firstIndex) * src[i].stride;
                    const size_t n = size_t(lastIndex - firstIndex) * src[i].stride + src[i].count * kTypeSize[src[i].type];
                    u64 l0 = h, l1 = h ^ 0x1234567u, l2 = h ^ 0x89ABCDEFu, l3 = h ^ 0x5A5A5A5Au;
                    size_t k = 0;
                    for (; k + 32 <= n; k += 32) {
                        u64 w[4];
                        memcpy(w, p + k, 32);
                        l0 = (l0 ^ w[0]) * 0x9E3779B97F4A7C15ull, l1 = (l1 ^ w[1]) * 0x9E3779B97F4A7C15ull;
                        l2 = (l2 ^ w[2]) * 0x9E3779B97F4A7C15ull, l3 = (l3 ^ w[3]) * 0x9E3779B97F4A7C15ull;
                    }
                    for (; k < n; k++) l0 = (l0 ^ p[k]) * 0x100000001B3ull;
                    h = mix(mix(mix(mix(h, l0), l1), l2), l3);
                }
                if (ok && sparse) {
                    u64 l0 = h;
                    for (u32 u : used) l0 = (l0 ^ u) * 0x9E3779B97F4A7C15ull;
                    h = mix(h, l0);
                }
                vkey = ok ? (h | 1) : 0;
            }
            g.vkey = vkey;
            HwRenderer* hwr = hwRenderer();
            const bool cached = vkey && hwr->hasVertices(vkey);
            if (cached) g.vertices.clear();
            auto load = [&](u32 v0, u32 v1) {
                for (u32 v = v0; v < v1; v++) {
                    float* o = outv + size_t(v) * na * 4;
                    const u32 index = sparse ? used[v] : lo + v;
                    for (u32 i = 0; i < na; i++) {
                        float* a = o + i * 4;
                        if (src[i].fixed || !src[i].addr) {
                            memcpy(a, g_defaultAttr[i].data(), 16);
                            continue;
                        }
                        a[0] = a[1] = a[2] = 0, a[3] = 1;
                        if (const u8* pp = ptrs[i]) {
                            const u8* p = pp + size_t(index) * src[i].stride;
                            const u32 n = src[i].count;
                            switch (src[i].type) {
                                case 0: for (u32 e = 0; e < n; e++) a[e] = float(s8(p[e])); break;
                                case 1: for (u32 e = 0; e < n; e++) a[e] = float(p[e]); break;
                                case 2: for (u32 e = 0; e < n; e++) { s16 x; memcpy(&x, p + e * 2, 2); a[e] = float(x); } break;
                                default: memcpy(a, p, n * 4); break;
                            }
                            continue;
                        }
                        const u32 ga = physToGame(src[i].addr + index * src[i].stride);
                        if (!readable(ga, src[i].count * kTypeSize[src[i].type])) continue;  // outside the game's memory: 0, 0, 0, 1
                        for (u32 e = 0; e < src[i].count; e++) {
                            switch (src[i].type) {
                                case 0: a[e] = float(memory::read<s8>(ga + e)); break;
                                case 1: a[e] = float(memory::read<u8>(ga + e)); break;
                                case 2: a[e] = float(memory::read<s16>(ga + e * 2)); break;
                                default: a[e] = memory::read<float>(ga + e * 4); break;
                            }
                        }
                    }
                }
            };
            const auto tl = std::chrono::steady_clock::now();
            if (cached) {
            } else if (nverts > 8192) parallelFor(int((nverts + 4095) / 4096), [&](int c) { load(u32(c) * 4096, std::min(nverts, u32(c + 1) * 4096)); });
            else load(0, nverts);
            g_stats.shaderSeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - tl).count();  // (attribute loading)
            const auto ti = std::chrono::steady_clock::now();
            if (topology == 2) {  // a fan becomes a list
                for (u32 n = 2; n < count; n++) g.indices.insert(g.indices.end(), {indices[0] - lo, indices[n - 1] - lo, indices[n] - lo});
            } else {
                g.indices.resize(count);
                for (u32 n = 0; n < count; n++) g.indices[n] = indices[n] - lo;
            }
            g.strip = topology == 1;
            g_stats.indexSeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - ti).count();
            for (int k = 0; k < 96; k++) memcpy(g.uniforms[k], g_vs.f[k].data(), 16);
            for (int k = 0; k < 4; k++) g.ints[k][0] = g_vs.i[k][0], g.ints[k][1] = g_vs.i[k][1], g.ints[k][2] = s8(g_vs.i[k][2]), g.ints[k][3] = 0;
            g.ints[0][3] = s32(g_regs[0x2BA] & 0xFFFF);  // the entry point
            g.bools = 0;
            for (int k = 0; k < 16; k++) g.bools |= u32(g_vs.b[k]) << k;
            for (u32 i = 0; i < 12; i++) g.inRegs[i] = u32(inputMap >> (4 * i)) & 15;
            const u32 mask = g_regs[0x2BD] & 0xFFFF;
            g.outTotal = std::min(g_regs[0x04F] & 7, 7u);
            u32 r = 0;
            for (u32 k = 0; k < g.outTotal; k++) {
                while (r < 16 && !(mask >> r & 1)) r++;
                g.outRegs[k] = r < 16 ? r : 0;
                g.outSem[k] = g_regs[0x050 + k];
                r++;
            }
            g.viewport[0] = f24(g_regs[0x041]), g.viewport[1] = f24(g_regs[0x043]);
            g.viewport[2] = float(s32(g_regs[0x068] << 22) >> 22), g.viewport[3] = float(s32((g_regs[0x068] >> 16) << 22) >> 22);
            g.depthScale = f24(g_regs[0x04D]), g.depthOffset = f24(g_regs[0x04E]);
            g.cull = g_regs[0x040] & 3;
            {  // GM_VS_CHECK: the CPU shader's results for the first vertices of a few draws of each program
                static const bool check = getenv("GM_VS_CHECK") != nullptr;
                static std::map<u64, int> checked;
                static u64 drawNo = 0;
                if (check && !g.vertices.empty() && (++drawNo % 7) == 0 && checked[key]++ < 400) {
                    prepareShader();
                    const u32 n = std::min(nverts, 48u);
                    for (u32 v = 0; v < n; v++) {
                        Vec4 in[16]{};
                        for (int k = 0; k < 16; k++) in[k] = {0, 0, 0, 1};
                        for (u32 i = 0; i < na; i++) memcpy(in[g.inRegs[i]].data(), outv + (size_t(v) * na + i) * 4, 16);
                        Vec4 out[16]{};
                        runVertexShader(in, out);
                        g.check.push_back(makeVertex(out));
                    }
                }
            }
            g_stats.vertices += nverts;
            g_stats.triangles += count / 3;
            g_stats.drawSeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - drawStart).count();
            return;
        }
    }
    if (indexed) {
        for (u32 n = 0; n < count; n++) {
            int& sl = slot[indices[n] & 0xFFFF];
            if (sl < 0) sl = int(unique.size()), unique.push_back(indices[n]);
            refs[n] = sl;
        }
        for (u32 u : unique) slot[u & 0xFFFF] = -1;
    } else {
        unique.assign(indices.begin(), indices.end());
        for (u32 n = 0; n < count; n++) refs[n] = int(n);
    }
    shaded.resize(unique.size());
    prepareShader();
    const auto t0 = std::chrono::steady_clock::now();
    const int chunks = int((unique.size() + 63) / 64);
    auto shadeChunk = [&](int chunk) {
        const size_t endK = std::min(unique.size(), size_t(chunk + 1) * 64);
        for (size_t k = size_t(chunk) * 64; k < endK; k++) {
            const u32 index = unique[k];
            Vec4 in[16];
            for (int q = 0; q < 16; q++) in[q] = {0, 0, 0, 1};
            for (u32 i = 0; i < attrCount && i < 12; i++) {
                Vec4 a;
                if (src[i].fixed || !src[i].addr) {
                    a = g_defaultAttr[i];
                } else {
                    a = {0, 0, 0, 1};
                    const u32 ga = physToGame(src[i].addr + index * src[i].stride);
                    for (u32 e = 0; e < src[i].count && readable(ga, src[i].count * kTypeSize[src[i].type]); e++) {
                        switch (src[i].type) {
                            case 0: a[e] = float(memory::read<s8>(ga + e)); break;
                            case 1: a[e] = float(memory::read<u8>(ga + e)); break;
                            case 2: a[e] = float(memory::read<s16>(ga + e * 2)); break;
                            default: a[e] = memory::read<float>(ga + e * 4); break;
                        }
                    }
                }
                in[(inputMap >> (4 * i)) & 15] = a;
            }
            Vec4 out[16]{};
            runVertexShader(in, out);
            shaded[k] = makeVertex(out);
        }
    };
    if (chunks <= 4) {
        for (int c = 0; c < chunks; c++) shadeChunk(c);
    } else {
        parallelFor(chunks, shadeChunk);
    }
    g_stats.shaderSeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    g_stats.vertices += unique.size();

    Vertex strip[2];
    int stripIndex = 0;
    bool stripReady = false;
    Vertex list[3];
    int listCount = 0;
    for (u32 n = 0; n < count; n++) {
        const Vertex& v = shaded[size_t(refs[n])];
        if (topology == 1 || topology == 2) {
            if (stripReady) clipAndDraw(strip[0], strip[1], v);
            strip[stripIndex] = v;
            stripReady |= stripIndex == 1;
            stripIndex = topology == 1 ? !stripIndex : 1;
        } else {
            list[listCount++] = v;
            if (listCount == 3) {
                clipAndDraw(list[0], list[1], list[2]);
                listCount = 0;
            }
        }
    }
    g_stats.drawSeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - drawStart).count();
    if (g_debugDraws > 0)
        logf("  -> %llu pixels, %llu triangles", (unsigned long long)(g_stats.pixels - pixelsBefore), (unsigned long long)(g_stats.triangles - trianglesBefore));
}

void writeReg(u32 id, u32 value, u32 mask) {
    if (id >= 0x300) return;
    const u32 m = (mask & 1 ? 0xFFu : 0) | (mask & 2 ? 0xFF00u : 0) | (mask & 4 ? 0xFF0000u : 0) | (mask & 8 ? 0xFF000000u : 0);
    const u32 v = (g_regs[id] & ~m) | (value & m);
    g_regs[id] = v;
    switch (id) {
        case 0x22E: g_stats.indices += g_regs[0x228]; if (!g_skipDraws) draw(false); break;
        case 0x22F: g_stats.indices += g_regs[0x228]; if (!g_skipDraws) draw(true); break;
        case 0x232: g_defaultCount = 0; break;  // default attribute index
        case 0x233: case 0x234: case 0x235: {
            g_defaultWords[g_defaultCount++] = v;
            if (g_defaultCount == 3) {
                g_defaultCount = 0;
                const u32 index = g_regs[0x232] & 15;
                if (index < 16) g_defaultAttr[index] = unpack24(g_defaultWords);
                g_regs[0x232] = (g_regs[0x232] & ~15u) | ((index + 1) & 15);
            }
            break;
        }
        case 0x1C8: case 0x1C9: case 0x1CA: case 0x1CB: case 0x1CC: case 0x1CD: case 0x1CE: case 0x1CF: writeLightingLut(v); break;
        case 0x0E8: case 0x0E9: case 0x0EA: case 0x0EB: case 0x0EC: case 0x0ED: case 0x0EE: case 0x0EF: {
            const u32 index = g_regs[0x0E6] & 0x7F;
            g_fogLut[index] = v;
            g_regs[0x0E6] = (g_regs[0x0E6] & ~0x7Fu) | ((index + 1) & 0x7F);
            break;
        }
        case 0x2B0: for (int k = 0; k < 16; k++) g_vs.b[k] = v >> k & 1; break;
        case 0x2B1: case 0x2B2: case 0x2B3: case 0x2B4:
            for (int k = 0; k < 4; k++) g_vs.i[id - 0x2B1][k] = u8(v >> (8 * k));
            break;
        case 0x2C0:
            g_vs.uniformAt = v & 0xFF;
            g_vs.uniform32 = v >> 31;
            g_vs.uniformCount = 0;
            break;
        case 0x2C1: case 0x2C2: case 0x2C3: case 0x2C4: case 0x2C5: case 0x2C6: case 0x2C7: case 0x2C8: {
            g_vs.uniformWords[g_vs.uniformCount++] = v;
            const u32 need = g_vs.uniform32 ? 4 : 3;
            if (g_vs.uniformCount == need) {
                g_vs.uniformCount = 0;
                Vec4 u;
                if (g_vs.uniform32) {
                    for (int k = 0; k < 4; k++) memcpy(&u[size_t(3 - k)], &g_vs.uniformWords[k], 4);
                } else {
                    u = unpack24(g_vs.uniformWords);
                }
                if (g_vs.uniformAt < 96) g_vs.f[g_vs.uniformAt] = u;
                g_vs.uniformAt++;
            }
            break;
        }
        case 0x2CB: g_vs.codeAt = v & 0xFFF; break;
        case 0x2CC: case 0x2CD: case 0x2CE: case 0x2CF: case 0x2D0: case 0x2D1: case 0x2D2: case 0x2D3:
            if (g_vs.code[g_vs.codeAt & 0xFFF] != v) markShaderCode(g_vs.codeAt & 0xFFF);
            g_vs.code[g_vs.codeAt++ & 0xFFF] = v;
            break;
        case 0x2D5: g_vs.swizzleAt = v & 0xFFF; break;
        case 0x2D6: case 0x2D7: case 0x2D8: case 0x2D9: case 0x2DA: case 0x2DB: case 0x2DC: case 0x2DD:
            if (g_vs.swizzle[g_vs.swizzleAt & 0xFFF] != v) markShaderSwizzle();
            g_vs.swizzle[g_vs.swizzleAt++ & 0xFFF] = v;
            break;
        default: break;
    }
}

}  // namespace

float f24(u32 v) {
    v &= 0xFFFFFF;
    const u32 sign = v >> 23, exp = v >> 16 & 0x7F, mant = v & 0xFFFF;
    u32 bits;
    if (exp == 0) bits = sign << 31;  // zero (no denormals)
    else if (exp == 0x7F) bits = sign << 31 | 0xFFu << 23 | mant << 7;
    else bits = sign << 31 | (exp + 64) << 23 | mant << 7;
    float f;
    memcpy(&f, &bits, 4);
    return f;
}

float f31(u32 v) {
    v &= 0x7FFFFFFF;
    const u32 sign = v >> 30, exp = v >> 23 & 0x7F, mant = v & 0x7FFFFF;
    u32 bits;
    if (exp == 0) bits = sign << 31;
    else bits = sign << 31 | (exp + 64) << 23 | mant;
    float f;
    memcpy(&f, &bits, 4);
    return f;
}

float f16(u32 v) {
    v &= 0xFFFF;
    const u32 sign = v >> 15, exp = v >> 10 & 0x1F, mant = v & 0x3FF;
    u32 bits;
    if (exp == 0) bits = sign << 31;
    else bits = sign << 31 | (exp + 112) << 23 | mant << 13;
    float f;
    memcpy(&f, &bits, 4);
    return f;
}

void reset() {
    resetLighting();
    memset(g_fogLut, 0, sizeof g_fogLut);
    memset(g_regs, 0, sizeof g_regs);
    g_vs = ShaderState{};
    for (auto& a : g_defaultAttr) a = {0, 0, 0, 1};
    g_stats = {};
}

Stats& stats() { return g_stats; }
const u32* fogLut() { return g_fogLut; }

void runCommandList(u32 addr, u32 size) {
    struct Flush {
        ~Flush() { flushDraws(); }
    } flushAtEnd;
    u32 end = addr + size;
    int jumps = 0;
    while (addr + 8 <= end) {
        if (!memory::isMapped(addr)) return;
        const u32 value = memory::read<u32>(addr), header = memory::read<u32>(addr + 4);
        addr += 8;
        u32 id = header & 0xFFFF;
        const u32 mask = header >> 16 & 15, extra = header >> 20 & 0xFF;
        const bool consecutive = header >> 31;
        writeReg(id, value, mask);
        for (u32 k = 0; k < extra; k++) {
            if (consecutive) id++;
            writeReg(id, memory::read<u32>(addr), mask);
            addr += 4;
        }
        addr = (addr + 7) & ~7u;
        // Jumps to another command buffer (channel 0 or 1).
        if ((id == 0x23C || id == 0x23D) && jumps < 64) {
            const int ch = id - 0x23C;
            const u32 target = physToGame((g_regs[0x23A + ch] & 0x1FFFFFFF) * 8), bytes = (g_regs[0x238 + ch] & 0xFFFFF) * 8;
            if (target && bytes) {
                addr = target;
                end = target + bytes;
                jumps++;
            }
        }
    }
}

}  // namespace pica
