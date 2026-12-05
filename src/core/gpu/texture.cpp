// Texture formats of the PICA200 and a cache of decoded textures. Textures are tiled like the framebuffer and
// stored bottom row first. The cache checks a hash of the texture's bytes on every use, so textures the game
// changes in memory are picked up without any write tracking.
#include "core/gpu/texture.h"

#include "core/gpu/raster.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <unordered_map>

#include "core/gpu/d3d11.h"
#include "core/gpu/pixel.h"
#include "core/memory.h"
#include "core/png.h"

namespace pica {

namespace {

u32 rgba(u32 r, u32 g, u32 b, u32 a) { return r | g << 8 | b << 16 | a << 24; }

u32 etc1Texel(u64 block, u32 x, u32 y) {
    static const int kModifier[8][2] = {{2, 8}, {5, 17}, {9, 29}, {13, 42}, {18, 60}, {24, 80}, {33, 106}, {47, 183}};
    const u32 texel = 4 * x + y;
    const bool flip = block >> 32 & 1, diff = block >> 33 & 1;
    if (flip) std::swap(x, y);
    const bool second = x >= 2;
    int r, g, b;
    if (diff) {
        auto s3 = [](u64 v) { return int(s32(u32(v & 7) << 29) >> 29); };
        r = int(block >> 59 & 31), g = int(block >> 51 & 31), b = int(block >> 43 & 31);
        if (second) r += s3(block >> 56), g += s3(block >> 48), b += s3(block >> 40);
        r = expand5(u32(r) & 31), g = expand5(u32(g) & 31), b = expand5(u32(b) & 31);
    } else if (!second) {
        r = expand4(u32(block >> 60 & 15)), g = expand4(u32(block >> 52 & 15)), b = expand4(u32(block >> 44 & 15));
    } else {
        r = expand4(u32(block >> 56 & 15)), g = expand4(u32(block >> 48 & 15)), b = expand4(u32(block >> 40 & 15));
    }
    const u32 table = second ? u32(block >> 34 & 7) : u32(block >> 37 & 7);
    int m = kModifier[table][block >> texel & 1];
    if (block >> (16 + texel) & 1) m = -m;
    auto clamp = [](int v) { return u32(v < 0 ? 0 : v > 255 ? 255 : v); };
    return rgba(clamp(r + m), clamp(g + m), clamp(b + m), 255);
}

u64 hashBytes(const u8* p, size_t n) {
    u64 h = 0x9E3779B97F4A7C15ull ^ n;
    size_t k = 0;
    for (; k + 8 <= n; k += 8) {
        u64 v;
        memcpy(&v, p + k, 8);
        h = (h ^ v) * 0x100000001B3ull;
        h ^= h >> 29;
    }
    for (; k < n; k++) h = (h ^ p[k]) * 0x100000001B3ull;
    return h;
}

struct Entry {
    u32 addr = 0, size = 0;
    u64 hash = 0;
    u64 checked = ~0ull;  // the epoch in which the bytes were last compared
    u64 used = 0;  // the epoch in which it was last drawn with
    Texture tex;
};
u64 g_epoch = 0;
std::unordered_map<u64, Entry> g_cache;
u64 g_bytes = 0, g_dropped = 0;  // what the decoded textures take; how many went so far

std::unordered_map<u64, Entry>::iterator drop(std::unordered_map<u64, Entry>::iterator it) {
    g_bytes -= it->second.tex.texels.size() * 4;
    g_dropped++;
#ifdef _WIN32
    textureDropped(&it->second.tex);
#endif
    return g_cache.erase(it);
}

// Textures not drawn with for about ten seconds go, and while the cache is over its budget also those that waited
// longest (but none drawn with in the last second: they would only be decoded again). Only between frames, when no
// waiting draw still points at one.
void trim() {
    constexpr u64 kUnused = 600, kRecent = 60;  // epochs, that is frames
    flushDraws();
    std::vector<std::pair<u64, u64>> idle;  // when last used, key
    for (auto it = g_cache.begin(); it != g_cache.end();) {
        if (it->second.used + kUnused < g_epoch) {
            it = drop(it);
            continue;
        }
        if (it->second.used + kRecent < g_epoch) idle.push_back({it->second.used, it->first});
        ++it;
    }
#ifdef _WIN32
    const u64 budget = textureBudget();
#else
    const u64 budget = 1ull << 30;
#endif
    if (g_bytes <= budget) return;
    std::sort(idle.begin(), idle.end());
    for (size_t k = 0; k < idle.size() && g_bytes > budget; k++) drop(g_cache.find(idle[k].second));
}

}  // namespace

u32 textureBytes(u32 format, u32 w, u32 h) {
    static const u32 kBits[14] = {32, 24, 16, 16, 16, 16, 16, 8, 8, 8, 4, 4, 4, 8};
    return format < 14 ? w * h * kBits[format] / 8 : 0;
}

// GM_TEXDUMP=folder (debugging): every texture decoded while drawing is on goes there once as a PNG.
static void dumpTexture(const Texture& t, u32 addr, u32 format) {
    static const char* dir = getenv("GM_TEXDUMP");
    if (!dir || g_skipDraws) return;
    char name[512];
    snprintf(name, sizeof name, "%s/%08X_%ux%u_f%u.png", dir, addr, t.width, t.height, format);
    if (FILE* f = fopen(name, "rb")) {
        fclose(f);
        return;
    }
    writePng(name, t.texels.data(), int(t.width), int(t.height));
}

const Texture* getTexture(u32 addr, u32 w, u32 h, u32 format) {
    if (!w || !h || w > 1024 || h > 1024 || format >= 14) return nullptr;
    const u32 size = textureBytes(format, w, h);
    if (!memory::isMapped(addr) || !memory::isMapped(addr + size - 1)) return nullptr;
    const u8* src = memory::ptr(addr);
    const u64 key = u64(addr) << 32 ^ u64(w) << 20 ^ u64(h) << 8 ^ format;
    Entry& e = g_cache[key];
    e.addr = addr, e.size = size;
    e.used = g_epoch;
    if (e.checked == g_epoch && !e.tex.texels.empty()) return &e.tex;
    const u64 h64 = hashBytes(src, size);
    e.checked = g_epoch;
    if (e.hash == h64 && !e.tex.texels.empty()) return &e.tex;
    e.hash = h64;
    Texture& t = e.tex;
    t.width = w, t.height = h;
    static u64 versions = 0;
    t.version = ++versions;
    g_bytes -= t.texels.size() * 4;
    t.texels.assign(size_t(w) * h, 0);
    g_bytes += t.texels.size() * 4;
    // Texels are decoded into memory order (row 0 = top row in memory = the texture's highest t).
    if (format == 12 || format == 13) {
        const bool alpha = format == 13;
        const u32 tileBytes = alpha ? 64 : 32;  // four 4x4 blocks of 8 (16 with alpha) bytes
        for (u32 ty = 0; ty < h / 8; ty++)
            for (u32 tx = 0; tx < w / 8; tx++) {
                const u8* tile = src + (ty * (w / 8) + tx) * tileBytes;
                for (u32 y = 0; y < 8; y++)
                    for (u32 x = 0; x < 8; x++) {
                        const u32 sub = (x / 4) + 2 * (y / 4);
                        const u8* p = tile + sub * (alpha ? 16 : 8);
                        u32 a = 255;
                        if (alpha) {
                            u64 pa;
                            memcpy(&pa, p, 8);
                            a = expand4(u32(pa >> (4 * ((x % 4) * 4 + (y % 4))) & 15));
                            p += 8;
                        }
                        u64 block;
                        memcpy(&block, p, 8);
                        const u32 c = etc1Texel(block, x % 4, y % 4);
                        t.texels[size_t(ty * 8 + y) * w + tx * 8 + x] = (c & 0x00FFFFFF) | a << 24;
                    }
            }
        dumpTexture(t, addr, format);
        return &t;
    }
    for (u32 y = 0; y < h; y++)
        for (u32 x = 0; x < w; x++) {
            const u32 i = mortonPixel(x, y) + (y & ~7u) * w;  // texel index in memory order
            u32 c = 0;
            switch (format) {
                case 0: { const u8* p = src + i * 4; c = rgba(p[3], p[2], p[1], p[0]); break; }
                case 1: { const u8* p = src + i * 3; c = rgba(p[2], p[1], p[0], 255); break; }
                case 2: {
                    const u32 v = rd16(src + i * 2);
                    c = rgba(expand5(v >> 11), expand5(v >> 6 & 31), expand5(v >> 1 & 31), (v & 1) * 255);
                    break;
                }
                case 3: {
                    const u32 v = rd16(src + i * 2);
                    c = rgba(expand5(v >> 11), expand6(v >> 5 & 63), expand5(v & 31), 255);
                    break;
                }
                case 4: {
                    const u32 v = rd16(src + i * 2);
                    c = rgba(expand4(v >> 12), expand4(v >> 8 & 15), expand4(v >> 4 & 15), expand4(v & 15));
                    break;
                }
                case 5: { const u8* p = src + i * 2; c = rgba(p[1], p[1], p[1], p[0]); break; }  // IA8
                case 6: { const u8* p = src + i * 2; c = rgba(p[1], p[0], 0, 255); break; }      // RG8
                case 7: { const u8 v = src[i]; c = rgba(v, v, v, 255); break; }                   // I8
                case 8: c = rgba(0, 0, 0, src[i]); break;                                         // A8
                case 9: { const u8 v = src[i]; const u32 l = expand4(v >> 4); c = rgba(l, l, l, expand4(v & 15)); break; }  // IA4
                case 10: { const u32 v = expand4(src[i / 2] >> ((i & 1) * 4) & 15); c = rgba(v, v, v, 255); break; }  // I4
                default: c = rgba(0, 0, 0, expand4(src[i / 2] >> ((i & 1) * 4) & 15)); break;   // A4
            }
            t.texels[size_t(y) * w + x] = c;
        }
    dumpTexture(t, addr, format);
    return &t;
}

void clearTextureCache() {
#ifdef _WIN32
    for (auto& [k, e] : g_cache) textureDropped(&e.tex);
#endif
    g_cache.clear();
    g_bytes = 0;
}

void newTextureEpoch() {
    g_epoch++;
    if (g_epoch % 60 == 0) trim();  // once a second
#ifdef _WIN32
    frameEnded(g_bytes, g_cache.size(), g_dropped);
#endif
}

void textureMemoryChanged(u32 addr, u32 size) {
    for (auto& [k, e] : g_cache)
        if (addr < e.addr + e.size && e.addr < addr + size) e.checked = ~0ull;
}

}  // namespace pica

namespace pica {
// The texture cache compares each texture's bytes when it is used; only the hardware renderer needs to know.
void invalidate(u32 addr, u32 size) {
    textureMemoryChanged(addr, size);
    if (HwRenderer* hw = hwRenderer()) hw->memoryChanged(addr, size);
}
}  // namespace pica
