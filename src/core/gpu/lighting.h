// The PICA200's per-pixel lighting: up to eight lights with lookup tables for distribution, reflection, Fresnel,
// spot and distance attenuation. Its two results are the "fragment" colours the texture combiners can use.
#pragma once

#include <array>
#include <memory>

#include "common.h"

namespace pica {

// The 24 lookup tables (256 entries each); shared between waiting draws until the game changes one.
struct LightLuts {
    u32 entry[24][256]{};
};

// One light, decoded once per draw.
struct LightPre {
    float spec0[3], spec1[3], diffuse[3], ambient[3], pos[3], spot[3];
    float distScale, distBias;
    u32 num;
    bool directional, twoSided, geo0, geo1, distAtten, spotAtten, shadow;
};

struct LightState {
    bool enabled = false;
    u32 regs[0xA0]{};  // registers 0x140..0x1DF
    std::shared_ptr<const LightLuts> luts;
    u32 count = 0;
    LightPre light[8];
    float ambient[3]{};
};

// Takes a snapshot for a draw.
void snapshotLighting(LightState& out);
// Lookup table writes from the command processor.
void writeLightingLut(u32 value);
void resetLighting();

// quat: the interpolated normal quaternion (x, y, z, w); view: the view vector; tex: the texture colours (RGBA 0..255).
void fragmentLighting(const LightState& s, const float* quat, const float* view, const int (*tex)[4], int* primary, int* secondary);

}  // namespace pica
