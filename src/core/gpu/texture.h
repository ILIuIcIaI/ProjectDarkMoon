// Decoded textures for the rasterizer.
#pragma once

#include <vector>

#include "common.h"

namespace pica {

struct Texture {
    u32 width = 0, height = 0;
    u64 version = 0;  // changes whenever the texels are decoded again
    std::vector<u32> texels;  // RGBA (R in the low byte), memory order: row 0 is the top row (highest t)
};

// The texture at a game address, decoded (cached while its bytes stay the same). Null when it cannot be read.
const Texture* getTexture(u32 addr, u32 width, u32 height, u32 format);
u32 textureBytes(u32 format, u32 width, u32 height);
void clearTextureCache();
// Textures are compared with memory once per epoch: a new one starts with each frame, and memory written by the
// GPU side marks the textures under it.
void newTextureEpoch();
// Memory under these textures changed (a copy, a transfer, a render target written back): compare them again.
void textureMemoryChanged(u32 addr, u32 size);

}  // namespace pica
