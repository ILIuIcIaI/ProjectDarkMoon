// The state of one draw as the rasterizer needs it, shared by the software rasterizer and the Direct3D 11 one.
#pragma once

#include <array>
#include <string>
#include <memory>
#include <vector>

#include "core/gpu/lighting.h"
#include "core/gpu/pica.h"
#include "core/gpu/texture.h"

namespace pica {

struct TexUnit {
    bool on = false;
    const Texture* tex = nullptr;
    u32 addr = 0, width = 0, height = 0, format = 0;  // where it is (the hardware renderer may have it as a render target)
    u32 wrapS = 0, wrapT = 0, border = 0, type = 0;
    bool linear = false;
};

struct Stage {
    u8 src[6], mod[6];
    u8 colorOp, alphaOp;
    u8 constant[4];
    u8 colorScale, alphaScale;
};

struct State {
    u8* color = nullptr;
    u32 colorFmt = 0, colorBpp = 4, width = 0, height = 0;
    bool colorWrite = false;
    u32 writeMask = 0;  // bit 0 r .. bit 3 a
    u8* depth = nullptr;
    u32 depthFmt = 0, depthBpp = 0;
    bool depthWrite = false, stencilWrite = false, depthTest = false;
    u32 depthFunc = 1;
    bool alphaTest = false;
    u32 alphaFunc = 1;
    u8 alphaRef = 0;
    bool stencilTest = false;
    u32 stencilFunc = 1, sFail = 0, sZFail = 0, sZPass = 0;
    u8 stencilRef = 0, stencilMask = 0, stencilWriteMask = 0;
    bool blend = false;
    u32 eqRgb = 0, eqA = 0, srcRgb = 1, dstRgb = 0, srcA = 1, dstA = 0, logicOp = 3;
    u8 blendConst[4]{};
    u32 cull = 0, scissorMode = 0;
    s32 sx1 = 0, sy1 = 0, sx2 = 0, sy2 = 0;
    TexUnit tex[3];
    bool tex2UsesTc1 = false;
    Stage stages[6];
    u8 updateRgb = 0, updateA = 0;
    u8 bufferInit[4]{};
    bool lighting = false;
    LightState light;
    u32 fragMode = 0;     // 0x100 bits 0-1: 0 normal, 1 gas, 3 shadow (the colour buffer receives depth and penumbra)
    u32 shadowTexReg = 0; // 0x8B: shadow texture lookups (bit 0 orthographic, bits 1-23 bias)
    u32 shadowAtten = 0;  // 0x130: shadow pass penumbra attenuation (constant, linear as float16)
    bool wBuffer = false; // 0x6D bit 0 clear: the depth is z * scale + w * offset (linear), not divided by w
    bool fog = false, fogFlip = false;
    u8 fogColor[3]{};
    u32 fogLut[128]{};
    int stageCount = 6;  // stages after this one only pass the previous result on
    u32 colorAddr = 0, colorSize = 0, depthAddr = 0, depthSize = 0;  // game addresses, for render-to-texture checks
};


// A draw whose vertex shader runs on the graphics card: the loaded vertex attributes and what the shader needs.
struct GpuDraw {
    u64 shader = 0;
    u32 attrCount = 0;            // float4 attributes per vertex
    std::vector<float> vertices;  // attrCount * 4 floats per vertex
    std::vector<u32> indices;
    bool strip = false;
    float uniforms[96][4];
    s32 ints[4][4];
    u32 bools = 0;
    u32 inRegs[12]{}, outRegs[7]{}, outSem[7]{}, outTotal = 0;
    float viewport[4]{};  // half width, half height, x, y
    float depthScale = 0, depthOffset = 0;
    u32 cull = 0;
    u64 vkey = 0;               // the vertices' cache key on the card (0: not cached); vertices is empty when the card has them
    std::vector<Vertex> check;  // GM_VS_CHECK: the CPU's results for the first vertices, to compare with the card's
};

struct Batch {
    State st;
    std::vector<std::array<Vertex, 3>> tris;
    std::shared_ptr<GpuDraw> gpu;
};

// The hardware renderer, when there is one: it draws a batch of draws instead of the software rasterizer.
struct HwRenderer {
    virtual ~HwRenderer() = default;
    virtual void draw(const Batch* batches, size_t count) = 0;
    // Before the CPU side reads this memory: write back what the GPU drew there.
    virtual void syncToMemory(u32 addr, u32 size) = 0;
    // After the CPU side wrote this memory: the GPU's copies are out of date.
    virtual void memoryChanged(u32 addr, u32 size) = 0;
    // The CPU side is about to overwrite this memory completely: pictures lying wholly inside need no writing back.
    virtual void discard(u32 addr, u32 size) = 0;
    // After the CPU side filled memory with one value: pictures lying wholly inside can be cleared on the card instead of uploaded.
    virtual void filled(u32 start, u32 end, u32 value, u32 width) {}
    // GSP operations the card can do itself when the memory is a picture it holds. False: do it on the CPU.
    virtual bool displayTransfer(u32 in, u32 out, u32 inDims, u32 outDims, u32 flags) = 0;
    virtual bool textureCopy(u32 in, u32 out, u32 size, u32 inDims, u32 outDims) = 0;
    virtual bool memoryFill(u32 start, u32 end, u32 value, u32 width) = 0;
    // Is there a picture the card drew at this address? Then textures there are read from the card directly.
    virtual bool hasSurface(u32 addr, u32 width, u32 height) = 0;
    // Can the current vertex shader program run on the card? (Translates and compiles it the first time.)
    virtual bool useVertexShader(u64 key) = 0;
    virtual std::string report() { return {}; }
    // Whether the card still has the vertices with this key (made from the same bytes in memory).
    virtual bool hasVertices(u64 key) { return false; }
    // A screen's picture straight from the card, at the resolution the card draws at (framebuffer lines of 240
    // pixels, `columns` of them, the LCD turned as on the console). False when memory has the newer picture.
    virtual bool screenPicture(int screen, u32 addr, u32 stride, u32 fmt, u32 columns, std::vector<u32>& rgba, int& width, int& height) { return false; }
};
// The draw being set up, made a GPU draw (after beginDraw).
GpuDraw& makeGpuDraw();
void setHwRenderer(HwRenderer* r);
HwRenderer* hwRenderer();

}  // namespace pica
