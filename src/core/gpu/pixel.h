// Pixel layouts of the 3DS GPU and helpers for its tiled memory order: 8x8 tiles, Z-order inside a tile, tiles
// row by row.
#pragma once

#include "common.h"

namespace pica {

struct Color {
    u8 r = 0, g = 0, b = 0, a = 0;
};

// Formats of the display transfer and the LCD (GPU_Regs::PixelFormat).
enum TransferFormat : u32 { kXfRGBA8 = 0, kXfRGB8 = 1, kXfRGB565 = 2, kXfRGB5A1 = 3, kXfRGBA4 = 4 };
inline u32 transferBytes(u32 f) { return f == kXfRGBA8 ? 4 : f == kXfRGB8 ? 3 : 2; }

// Formats of the render target (the framebuffer registers number them differently).
enum ColorFormat : u32 { kCfRGBA8 = 0, kCfRGB8 = 1, kCfRGB5A1 = 2, kCfRGB565 = 3, kCfRGBA4 = 4 };
inline u32 colorBytes(u32 f) { return f == kCfRGBA8 ? 4 : f == kCfRGB8 ? 3 : 2; }
inline u32 colorToTransfer(u32 f) {
    static const u32 k[5] = {kXfRGBA8, kXfRGB8, kXfRGB5A1, kXfRGB565, kXfRGBA4};
    return f < 5 ? k[f] : kXfRGBA8;
}

inline u8 expand5(u32 v) { return u8((v << 3) | (v >> 2)); }
inline u8 expand6(u32 v) { return u8((v << 2) | (v >> 4)); }
inline u8 expand4(u32 v) { return u8(v * 17); }

inline Color decodeTransfer(const u8* p, u32 format) {
    Color c;
    switch (format) {
        case kXfRGBA8: c.a = p[0], c.b = p[1], c.g = p[2], c.r = p[3]; break;
        case kXfRGB8: c.b = p[0], c.g = p[1], c.r = p[2], c.a = 255; break;
        case kXfRGB565: {
            const u32 v = u32(p[0] | p[1] << 8);
            c.r = expand5(v >> 11), c.g = expand6(v >> 5 & 63), c.b = expand5(v & 31), c.a = 255;
            break;
        }
        case kXfRGB5A1: {
            const u32 v = u32(p[0] | p[1] << 8);
            c.r = expand5(v >> 11), c.g = expand5(v >> 6 & 31), c.b = expand5(v >> 1 & 31), c.a = (v & 1) ? 255 : 0;
            break;
        }
        default: {
            const u32 v = u32(p[0] | p[1] << 8);
            c.r = expand4(v >> 12), c.g = expand4(v >> 8 & 15), c.b = expand4(v >> 4 & 15), c.a = expand4(v & 15);
            break;
        }
    }
    return c;
}

inline void encodeTransfer(u8* p, u32 format, Color c) {
    switch (format) {
        case kXfRGBA8: p[0] = c.a, p[1] = c.b, p[2] = c.g, p[3] = c.r; break;
        case kXfRGB8: p[0] = c.b, p[1] = c.g, p[2] = c.r; break;
        case kXfRGB565: {
            const u32 v = u32(c.r >> 3) << 11 | u32(c.g >> 2) << 5 | u32(c.b >> 3);
            p[0] = u8(v), p[1] = u8(v >> 8);
            break;
        }
        case kXfRGB5A1: {
            const u32 v = u32(c.r >> 3) << 11 | u32(c.g >> 3) << 6 | u32(c.b >> 3) << 1 | u32(c.a >> 7);
            p[0] = u8(v), p[1] = u8(v >> 8);
            break;
        }
        default: {
            const u32 v = u32(c.r >> 4) << 12 | u32(c.g >> 4) << 8 | u32(c.b >> 4) << 4 | u32(c.a >> 4);
            p[0] = u8(v), p[1] = u8(v >> 8);
            break;
        }
    }
}

// Offset of pixel (x, y) inside its 8-pixel row of tiles, in pixels: tile column * 64 + Z-order inside the tile.
inline u32 mortonPixel(u32 x, u32 y) {
    static const u8 kX[8] = {0x00, 0x01, 0x04, 0x05, 0x10, 0x11, 0x14, 0x15};
    static const u8 kY[8] = {0x00, 0x02, 0x08, 0x0A, 0x20, 0x22, 0x28, 0x2A};
    return (x & ~7u) * 8 + kX[x & 7] + kY[y & 7];
}
// Byte offset of pixel (x, y) in a tiled image `width` pixels wide.
inline u32 tiledOffset(u32 x, u32 y, u32 width, u32 bytesPerPixel) {
    return (mortonPixel(x, y) + (y & ~7u) * width) * bytesPerPixel;
}

}  // namespace pica
