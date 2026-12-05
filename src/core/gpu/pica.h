// The 3DS GPU (PICA200) in software: the command lists the game submits set its registers and start draws; the
// vertex shader runs on each vertex, triangles are clipped and rasterized, and each pixel goes through texturing,
// the texture combiners, the tests and blending into the render target in the game's memory, exactly where the
// GPU would have put it. A display transfer then copies it to the screen.
#pragma once

#include <array>
#include <string>

#include "common.h"

namespace pica {

void reset();
// Runs a command list at a game address.
void runCommandList(u32 addr, u32 size);
// Tells the texture cache that the GPU or a copy changed this memory.
void invalidate(u32 addr, u32 size);
// Before reading memory the GPU may have drawn into (the hardware renderer keeps its pictures on the graphics card).
void syncMemory(u32 addr, u32 size);
// Before overwriting memory completely (fills, the destination of copies): no need to write the GPU's pictures back.
void discardMemory(u32 addr, u32 size);

struct Stats {
    u64 draws = 0, vertices = 0, triangles = 0, pixels = 0;
    u64 indices = 0;  // counted even for skipped frames: the GPU time model uses it
    double shaderSeconds = 0, rasterSeconds = 0, drawSeconds = 0, transferSeconds = 0, beginSeconds = 0, indexSeconds = 0;
};
Stats& stats();
extern int g_debugDraws;  // logs this many draws
// While set, draws only update the GPU's state and are not rasterized (frame skipping when behind real time).
extern bool g_skipDraws;

// ---- Internal parts shared by the GPU's source files ----

using Vec4 = std::array<float, 4>;

float f24(u32 v);  // the GPU's 24-bit floats
float f31(u32 v);
float f16(u32 v);

// A vertex after the shader: what the rasterizer interpolates.
struct Vertex {
    Vec4 pos{};    // clip space
    Vec4 quat{};
    Vec4 color{};  // 0..1
    float tc0[2]{}, tc1[2]{}, tc2[2]{};
    float tc0w = 0;
    float view[3]{};
};

extern u32 g_regs[0x300];
const u32* fogLut();  // 128 entries

struct ShaderState {
    Vec4 f[96]{};        // float uniforms
    bool b[16]{};        // bool uniforms
    u8 i[4][4]{};        // int uniforms: count, start, step
    u32 code[4096]{};
    u32 swizzle[4096]{};
    u32 codeAt = 0, swizzleAt = 0, uniformAt = 0;
    bool uniform32 = false;
    u32 uniformWords[4]{};
    u32 uniformCount = 0;
};
extern ShaderState g_vs;

// Runs the vertex shader on the inputs (v0..v15) and returns the 16 output registers.
void runVertexShader(const Vec4* inputs, Vec4* outputs);
// The shader program is taken apart once after the game changes it (call before shading in parallel).
extern u64 g_shaderVersion;
void prepareShader();
std::string shaderReport();
void markShaderCode(u32 index);
u32 shaderCodeEnd();  // the highest instruction index the game wrote
void markShaderSwizzle();
// Takes the state for the next draw (may first finish the waiting draws when this one reads what they render).
void beginDraw();
// Adds a triangle of the current draw, in screen space (x, y in pixels, z depth 0..1, w = 1 / clip w).
void addTriangle(const Vertex& a, const Vertex& b, const Vertex& c);
// Rasterizes the waiting draws on all worker threads.
void flushDraws();

}  // namespace pica
