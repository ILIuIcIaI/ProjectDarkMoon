#include "core/gpu/lighting.h"

#include <algorithm>
#include <cmath>

#include "core/gpu/pica.h"

namespace pica {

namespace {

std::shared_ptr<LightLuts> g_luts = std::make_shared<LightLuts>();

struct V3 {
    float x = 0, y = 0, z = 0;
};
V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 operator*(V3 a, float k) { return {a.x * k, a.y * k, a.z * k}; }
V3 mul(V3 a, V3 b) { return {a.x * b.x, a.y * b.y, a.z * b.z}; }
float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
float length(V3 a) { return std::sqrt(dot(a, a)); }
V3 normalized(V3 a) {
    const float l = length(a);
    return l > 0 ? a * (1.0f / l) : a;
}


float f20(u32 v) {
    v &= 0xFFFFF;
    const u32 sign = v >> 19, exp = v >> 12 & 0x7F, mant = v & 0xFFF;
    if (!exp && !mant) return 0.0f;
    u32 bits = sign << 31 | (exp + 64) << 23 | mant << 11;
    float f;
    memcpy(&f, &bits, 4);
    return f;
}

float lookup(const LightLuts& l, u32 table, u8 index, float delta) {
    const u32 e = l.entry[table][index];
    const float value = float(e & 0xFFF) / 4095.0f;
    const float diff = float(e >> 12 & 0x7FF) / 2047.0f * ((e >> 23 & 1) ? -1.0f : 1.0f);  // sign and magnitude
    return value + diff * delta;
}

float scaleOf(u32 code) {
    switch (code & 7) {
        case 1: return 2.0f;
        case 2: return 4.0f;
        case 3: return 8.0f;
        case 6: return 0.25f;
        case 7: return 0.5f;
        default: return 1.0f;
    }
}

bool supported(u32 config, int sampler) {
    switch (sampler) {
        case 0: return config != 1;                                   // distribution 0
        case 1: return config != 0 && config != 1 && config != 5;     // distribution 1
        case 8: return config != 2 && config != 3;                    // spot
        case 3: return config != 0 && config != 2 && config != 4;     // Fresnel
        case 6: return config != 3;                                   // reflect red
        case 5: case 4: return config == 4 || config == 5 || config == 8;  // reflect green, blue
        default: return true;
    }
}

}  // namespace

void resetLighting() { g_luts = std::make_shared<LightLuts>(); }

void writeLightingLut(u32 value) {
    if (g_luts.use_count() > 1) g_luts = std::make_shared<LightLuts>(*g_luts);  // a waiting draw still uses the old tables
    u32& cfg = g_regs[0x1C5];
    const u32 index = cfg & 0xFF, table = cfg >> 8 & 0x1F;
    if (table < 24) g_luts->entry[table][index] = value;
    cfg = (cfg & ~0xFFu) | ((index + 1) & 0xFF);
}

void snapshotLighting(LightState& out) {
    out.enabled = (g_regs[0x08F] & 1) && !(g_regs[0x1C6] & 1);
    if (!out.enabled) return;
    memcpy(out.regs, g_regs + 0x140, sizeof out.regs);
    out.luts = g_luts;
    const u32* R = g_regs;
    const u32 c1 = R[0x1C4], enableMap = R[0x1D9];
    out.count = (R[0x1C2] & 7) + 1;
    auto color = [](u32 v, float* o) { o[0] = float(v >> 20 & 255) / 255.0f, o[1] = float(v >> 10 & 255) / 255.0f, o[2] = float(v & 255) / 255.0f; };
    color(R[0x1C0], out.ambient);
    for (u32 li = 0; li < out.count; li++) {
        LightPre& L = out.light[li];
        const u32 num = enableMap >> (4 * li) & 7, b = 0x140 + num * 0x10, cfg = R[b + 9];
        L.num = num;
        color(R[b + 0], L.spec0), color(R[b + 1], L.spec1), color(R[b + 2], L.diffuse), color(R[b + 3], L.ambient);
        L.pos[0] = f16(R[b + 4] & 0xFFFF), L.pos[1] = f16(R[b + 4] >> 16), L.pos[2] = f16(R[b + 5] & 0xFFFF);
        L.spot[0] = float(s32(R[b + 6] << 19) >> 19) / 2047.0f, L.spot[1] = float(s32((R[b + 6] >> 16) << 19) >> 19) / 2047.0f;
        L.spot[2] = float(s32(R[b + 7] << 19) >> 19) / 2047.0f;
        L.distBias = f20(R[b + 0xA]), L.distScale = f20(R[b + 0xB]);
        L.directional = cfg & 1, L.twoSided = cfg >> 1 & 1, L.geo0 = cfg >> 2 & 1, L.geo1 = cfg >> 3 & 1;
        L.distAtten = !(c1 >> (24 + num) & 1), L.spotAtten = !(c1 >> (8 + num) & 1), L.shadow = !(c1 >> num & 1);
    }
}

void fragmentLighting(const LightState& s, const float* q, const float* viewIn, const int (*tex)[4], int* primary, int* secondary) {
    auto R = [&](u32 reg) { return s.regs[reg - 0x140]; };
    const LightLuts& luts = *s.luts;
    const u32 c0 = R(0x1C3), c1 = R(0x1C4), absIn = R(0x1D0), inSel = R(0x1D1), scales = R(0x1D2);
    const u32 config = c0 >> 4 & 15;
    float shadow[4] = {1, 1, 1, 1};
    if (c0 & 1) {
        const int* t = tex[c0 >> 24 & 3];
        for (int k = 0; k < 4; k++) shadow[k] = float(t[k]) / 255.0f;
        if (c0 >> 18 & 1)
            for (float& v : shadow) v = 1.0f - v;
    }
    V3 surfaceNormal{0, 0, 1}, surfaceTangent{1, 0, 0};
    const u32 bump = c0 >> 28 & 3;
    if (bump) {
        const int* t = tex[c0 >> 22 & 3];
        V3 p{float(t[0]) / 127.5f - 1.0f, float(t[1]) / 127.5f - 1.0f, float(t[2]) / 127.5f - 1.0f};
        if (bump == 1) {
            if (!(c0 >> 30 & 1)) p.z = std::sqrt(std::max(1.0f - (p.x * p.x + p.y * p.y), 0.0f));
            surfaceNormal = p;
        } else if (bump == 2) {
            surfaceTangent = p;
        }
    }
    // The normal quaternion rotates the surface normal and tangent.
    float ql = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (ql == 0) ql = 1;
    const V3 qv{q[0] / ql, q[1] / ql, q[2] / ql};
    const float qw = q[3] / ql;
    auto rotate = [&](V3 v) { return v + cross(qv, cross(qv, v) + v * qw) * 2.0f; };
    const V3 normal = rotate(surfaceNormal), tangent = rotate(surfaceTangent);
    const V3 view{viewIn[0], viewIn[1], viewIn[2]};
    const V3 normView = normalized(view);

    float diffuse[4] = {0, 0, 0, 1}, specular[4] = {0, 0, 0, 1};
    const u32 lights = s.count;
    for (u32 li = 0; li < lights; li++) {
        const LightPre& L = s.light[li];
        const u32 num = L.num;
        const V3 position{L.pos[0], L.pos[1], L.pos[2]};
        V3 lightVector = L.directional ? position : position + view;
        lightVector = normalized(lightVector);
        const V3 half = normView + lightVector;
        float distAtten = 1.0f;
        if (L.distAtten) {
            const float distance = length(V3{0, 0, 0} - view - position);
            const float sl = std::clamp(L.distScale * distance + L.distBias, 0.0f, 1.0f);
            const u8 index = u8(std::clamp(std::floor(sl * 256.0f), 0.0f, 255.0f));
            distAtten = lookup(luts, 16 + num, index, sl * 256.0f - float(index));
        }
        auto lutValue = [&](u32 input, bool absolute, u32 scale, u32 table) {
            float r = 0;
            switch (input) {
                case 0: r = dot(normal, normalized(half)); break;
                case 1: r = dot(normView, normalized(half)); break;
                case 2: r = dot(normal, normView); break;
                case 3: r = dot(lightVector, normal); break;
                case 4: r = dot(lightVector, V3{L.spot[0], L.spot[1], L.spot[2]}); break;
                case 5:
                    if (config == 8) {
                        const V3 nh = normalized(half);
                        r = dot(nh - normal * dot(normal, nh), tangent);
                    }
                    break;
                default: break;
            }
            u8 index;
            float delta;
            if (absolute) {
                r = L.twoSided ? std::fabs(r) : std::max(r, 0.0f);
                const float fl = std::floor(r * 256.0f);
                index = u8(std::clamp(fl, 0.0f, 255.0f));
                delta = r * 256.0f - float(index);
            } else {
                const float fl = std::floor(r * 128.0f);
                const s8 si = s8(std::clamp(fl, -128.0f, 127.0f));
                delta = r * 128.0f - float(si);
                index = u8(si);
            }
            return scaleOf(scale) * lookup(luts, table, index, delta);
        };
        float spotAtten = 1.0f;
        if (L.spotAtten && supported(config, 8)) spotAtten = lutValue(inSel >> 8 & 7, !(absIn >> 9 & 1), scales >> 8, 8 + num);
        float d0 = 1.0f;
        if (!(c1 >> 16 & 1) && supported(config, 0)) d0 = lutValue(inSel & 7, !(absIn >> 1 & 1), scales, 0);
        V3 spec0 = V3{L.spec0[0], L.spec0[1], L.spec0[2]} * d0;
        V3 refl;
        refl.x = (!(c1 >> 20 & 1) && supported(config, 6)) ? lutValue(inSel >> 24 & 7, !(absIn >> 25 & 1), scales >> 24, 6) : 1.0f;
        refl.y = (!(c1 >> 21 & 1) && supported(config, 5)) ? lutValue(inSel >> 20 & 7, !(absIn >> 21 & 1), scales >> 20, 5) : refl.x;
        refl.z = (!(c1 >> 22 & 1) && supported(config, 4)) ? lutValue(inSel >> 16 & 7, !(absIn >> 17 & 1), scales >> 16, 4) : refl.x;
        float d1 = 1.0f;
        if (!(c1 >> 17 & 1) && supported(config, 1)) d1 = lutValue(inSel >> 4 & 7, !(absIn >> 5 & 1), scales >> 4, 1);
        V3 spec1 = mul(V3{L.spec1[0], L.spec1[1], L.spec1[2]}, refl) * d1;
        if (li == lights - 1 && !(c1 >> 19 & 1) && supported(config, 3)) {
            const float fr = lutValue(inSel >> 12 & 7, !(absIn >> 13 & 1), scales >> 12, 3);
            if (c0 >> 2 & 1) diffuse[3] = fr;
            if (c0 >> 3 & 1) specular[3] = fr;
        }
        float nl = dot(lightVector, normal);
        nl = L.twoSided ? std::fabs(nl) : std::max(nl, 0.0f);
        const float clampHighlights = (c0 >> 27 & 1) ? (nl == 0.0f ? 0.0f : 1.0f) : 1.0f;
        if (L.geo0 || L.geo1) {
            float geo = dot(half, half);
            geo = geo == 0.0f ? 0.0f : std::min(nl / geo, 1.0f);
            if (L.geo0) spec0 = spec0 * geo;
            if (L.geo1) spec1 = spec1 * geo;
        }
        const bool shadowOff = !L.shadow;
        const bool sp = (c0 >> 16 & 1) && !shadowOff, ss = (c0 >> 17 & 1) && !shadowOff;
        // The shadow darkens the light's diffuse part only, not its ambient part.
        const V3 dl = V3{L.diffuse[0], L.diffuse[1], L.diffuse[2]} * nl, la{L.ambient[0], L.ambient[1], L.ambient[2]};
        const float att = distAtten * spotAtten;
        const V3 sc = (spec0 + spec1) * (clampHighlights * distAtten * spotAtten);
        diffuse[0] += (dl.x * (sp ? shadow[0] : 1) + la.x) * att, diffuse[1] += (dl.y * (sp ? shadow[1] : 1) + la.y) * att,
            diffuse[2] += (dl.z * (sp ? shadow[2] : 1) + la.z) * att;
        specular[0] += sc.x * (ss ? shadow[0] : 1), specular[1] += sc.y * (ss ? shadow[1] : 1), specular[2] += sc.z * (ss ? shadow[2] : 1);
    }
    if (c0 >> 19 & 1) {
        if (c0 >> 2 & 1) diffuse[3] *= shadow[3];
        if (c0 >> 3 & 1) specular[3] *= shadow[3];
    }
    const V3 ambient{s.ambient[0], s.ambient[1], s.ambient[2]};
    diffuse[0] += ambient.x, diffuse[1] += ambient.y, diffuse[2] += ambient.z;
    for (int k = 0; k < 4; k++) {
        primary[k] = int(std::clamp(diffuse[k], 0.0f, 1.0f) * 255.0f);
        secondary[k] = int(std::clamp(specular[k], 0.0f, 1.0f) * 255.0f);
    }
}

}  // namespace pica
