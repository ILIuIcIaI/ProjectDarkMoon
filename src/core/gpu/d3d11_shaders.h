// HLSL for the Direct3D 11 renderer: the PICA200's fragment stage (three texture units, six texture combiners,
// per-pixel lighting with its lookup tables, fog, alpha test). Kept in step with raster.cpp and lighting.cpp.
#pragma once

namespace pica {

inline const char* const kHlsl = R"HLSL(
cbuffer Draw : register(b0) {
    uint4 stage[6];       // x: sources (c0 c1 c2 a0 a1 a2, 4 bits each), y: operands (same), z: ops (color | alpha << 8), w: scales
    float4 constColor[6];
    float4 bufferInit;
    uint4 misc;           // x: stage count, y: buffer update rgb | a << 4, z: flags, w: alpha reference
    float4 fogColor;
    uint4 lightMisc;      // x: lights, y: config0, z: config1, w: lighting config
    uint4 lutSel;         // x: inputs, y: absolute flags, z: scales
    float4 ambient;
    float4 lights[48];    // per light: specular0, specular1, diffuse, ambient, position (w: directional), spot (w: two-sided)
    float4 lightParams[8];// distance scale, distance bias, lookup table number, flags (geo0 1, geo1 2, dist 4, spot 8, shadow 16)
    uint4 shadowCfg;      // x: shadow texture depth bias (24-bit units), y: bit 0 no perspective divide, bit 1 W-buffer depth
    float4 shadowAtt;     // shadow pass penumbra attenuation: x constant, y linear
};

Texture2D tex0 : register(t0);
Texture2D tex1 : register(t1);
Texture2D tex2 : register(t2);
Texture2D<float2> luts : register(t3);
Texture2D<float2> fogLut : register(t4);
SamplerState samp0 : register(s0);
SamplerState samp1 : register(s1);
SamplerState samp2 : register(s2);

struct VSIn {
    float4 pos : POSITION;
    float4 color : COLOR;
    float4 tc01 : TEXCOORD0;
    float4 tc2w : TEXCOORD1;   // tc2 uv, tc0 w, unused
    float4 quat : TEXCOORD2;
    float4 view : TEXCOORD3;
};
struct PSIn {
    float4 pos : SV_Position;
    float4 color : COLOR;
    float4 tc01 : TEXCOORD0;
    float4 tc2w : TEXCOORD1;
    float4 quat : TEXCOORD2;
    float4 view : TEXCOORD3;
    float wdepth : TEXCOORD4;  // z * scale + w * offset before the divide: the depth of a W-buffer
};

PSIn vsMain(VSIn i) {
    PSIn o;
    o.pos = i.pos;
    o.color = i.color;
    o.tc01 = i.tc01;
    o.tc2w = i.tc2w;
    o.quat = i.quat;
    o.view = i.view;
    o.wdepth = i.pos.z;  // (the CPU's vertices carry the window depth times w here)
    return o;
}

float3 colorOperand(uint m, float4 c) {
    switch (m) {
        case 0: return c.rgb;
        case 1: return 1.0 - c.rgb;
        case 2: return c.aaa;
        case 3: return 1.0 - c.aaa;
        case 4: return c.rrr;
        case 5: return 1.0 - c.rrr;
        case 8: return c.ggg;
        case 9: return 1.0 - c.ggg;
        case 12: return c.bbb;
        case 13: return 1.0 - c.bbb;
        default: return c.rgb;
    }
}
float alphaOperand(uint m, float4 c) {
    switch (m) {
        case 0: return c.a;
        case 1: return 1.0 - c.a;
        case 2: return c.r;
        case 3: return 1.0 - c.r;
        case 4: return c.g;
        case 5: return 1.0 - c.g;
        case 6: return c.b;
        default: return 1.0 - c.b;
    }
}
float3 combine3(uint op, float3 a, float3 b, float3 c) {
    switch (op) {
        case 0: return a;
        case 1: return a * b;
        case 2: return min(a + b, 1.0);
        case 3: return saturate(a + b - 0.5);
        case 4: return a * c + b * (1.0 - c);
        case 5: return max(a - b, 0.0);
        case 8: return min(a * b + c, 1.0);
        case 9: return min(a + b, 1.0) * c;
        default: return a;
    }
}
float combine1(uint op, float a, float b, float c) {
    switch (op) {
        case 0: return a;
        case 1: return a * b;
        case 2: return min(a + b, 1.0);
        case 3: return saturate(a + b - 0.5);
        case 4: return a * c + b * (1.0 - c);
        case 5: return max(a - b, 0.0);
        case 8: return min(a * b + c, 1.0);
        case 9: return min(a + b, 1.0) * c;
        default: return a;
    }
}

float lutLookup(uint table, uint index, float delta) {
    float2 e = luts.Load(int3(index, table, 0));
    return e.x + e.y * delta;
}
float scaleOf(uint code) {
    switch (code & 7) {
        case 1: return 2.0;
        case 2: return 4.0;
        case 3: return 8.0;
        case 6: return 0.25;
        case 7: return 0.5;
        default: return 1.0;
    }
}
bool supported(uint config, uint smp) {
    switch (smp) {
        case 0: return config != 1;
        case 1: return config != 0 && config != 1 && config != 5;
        case 8: return config != 2 && config != 3;
        case 3: return config != 0 && config != 2 && config != 4;
        case 6: return config != 3;
        case 5: case 4: return config == 4 || config == 5 || config == 8;
        default: return true;
    }
}
float3 qrotate(float4 q, float3 v) { return v + 2.0 * cross(q.xyz, cross(q.xyz, v) + q.w * v); }

void lighting(PSIn i, float4 tex[4], out float4 primary, out float4 secondary) {
    uint c0 = lightMisc.y, c1 = lightMisc.z, config = lightMisc.w;
    uint inSel = lutSel.x, absIn = lutSel.y, scales = lutSel.z;
    float4 shadow = float4(1, 1, 1, 1);
    if (c0 & 1) {
        shadow = tex[(c0 >> 24) & 3];
        if ((c0 >> 18) & 1) shadow = 1.0 - shadow;
    }
    float3 sn = float3(0, 0, 1), st = float3(1, 0, 0);
    uint bump = (c0 >> 28) & 3;
    if (bump != 0) {
        float3 p = tex[(c0 >> 22) & 3].rgb * 2.0 - 1.0;
        if (bump == 1) {
            if (((c0 >> 30) & 1) == 0) p.z = sqrt(max(1.0 - dot(p.xy, p.xy), 0.0));
            sn = p;
        } else if (bump == 2) st = p;
    }
    float ql = length(i.quat);
    float4 q = ql > 0 ? i.quat / ql : float4(0, 0, 0, 1);
    float3 normal = qrotate(q, sn), tangent = qrotate(q, st);
    float3 view = i.view.xyz;
    float3 nv = normalize(view);
    float4 diffuse = float4(0, 0, 0, 1), specular = float4(0, 0, 0, 1);
    uint count = lightMisc.x;
    for (uint li = 0; li < 8; li++) {
        if (li >= count) break;
        float4 spec0c = lights[li * 6 + 0], spec1c = lights[li * 6 + 1], difc = lights[li * 6 + 2], ambc = lights[li * 6 + 3];
        float4 pos = lights[li * 6 + 4], spot = lights[li * 6 + 5];
        float4 par = lightParams[li];
        uint num = (uint)par.z, flags = (uint)par.w;
        bool twoSided = spot.w > 0.5;
        float3 lv = normalize(pos.w > 0.5 ? pos.xyz : pos.xyz + view);
        float3 hv = nv + lv;
        float distAtten = 1.0;
        [branch] if (flags & 4) {
            float sl = saturate(par.x * length(-view - pos.xyz) + par.y);
            float fi = clamp(floor(sl * 256.0), 0.0, 255.0);
            distAtten = lutLookup(16 + num, (uint)fi, sl * 256.0 - fi);
        }
        float values[7];   // spot, d0, rr, rg, rb, d1, fresnel
        uint inputs[7] = { (inSel >> 8) & 7, inSel & 7, (inSel >> 24) & 7, (inSel >> 20) & 7, (inSel >> 16) & 7, (inSel >> 4) & 7, (inSel >> 12) & 7 };
        uint absBit[7] = { 9, 1, 25, 21, 17, 5, 13 };
        uint scaleSh[7] = { 8, 0, 24, 20, 16, 4, 12 };
        uint tables[7] = { 8 + num, 0, 6, 5, 4, 1, 3 };
        // Only the tables whose values are used below (the same conditions): a branch skips the others' work.
        bool used[7] = { (flags & 8) != 0 && supported(config, 8), ((c1 >> 16) & 1) == 0 && supported(config, 0),
                         ((c1 >> 20) & 1) == 0 && supported(config, 6), ((c1 >> 21) & 1) == 0 && supported(config, 5),
                         ((c1 >> 22) & 1) == 0 && supported(config, 4), ((c1 >> 17) & 1) == 0 && supported(config, 1),
                         li == count - 1 && ((c1 >> 19) & 1) == 0 && supported(config, 3) && ((c0 >> 2) & 3) != 0 };
        [unroll] for (uint k = 0; k < 7; k++) {
            values[k] = 1.0;
            [branch] if (!used[k]) continue;
            float r = 0;
            switch (inputs[k]) {
                case 0: r = dot(normal, normalize(hv)); break;
                case 1: r = dot(nv, normalize(hv)); break;
                case 2: r = dot(normal, nv); break;
                case 3: r = dot(lv, normal); break;
                case 4: r = dot(lv, spot.xyz); break;
                case 5: if (config == 8) { float3 nh = normalize(hv); r = dot(nh - normal * dot(normal, nh), tangent); } break;
            }
            uint index; float delta;
            if (((absIn >> absBit[k]) & 1) == 0) {
                r = twoSided ? abs(r) : max(r, 0.0);
                float fl = clamp(floor(r * 256.0), 0.0, 255.0);
                index = (uint)fl; delta = r * 256.0 - fl;
            } else {
                float fl = clamp(floor(r * 128.0), -128.0, 127.0);
                delta = r * 128.0 - fl;
                index = ((int)fl) & 255;
            }
            values[k] = scaleOf(scales >> scaleSh[k]) * lutLookup(tables[k], index, delta);
        }
        float spotAtten = ((flags & 8) && supported(config, 8)) ? values[0] : 1.0;
        float d0 = (((c1 >> 16) & 1) == 0 && supported(config, 0)) ? values[1] : 1.0;
        float3 refl;
        refl.x = (((c1 >> 20) & 1) == 0 && supported(config, 6)) ? values[2] : 1.0;
        refl.y = (((c1 >> 21) & 1) == 0 && supported(config, 5)) ? values[3] : refl.x;
        refl.z = (((c1 >> 22) & 1) == 0 && supported(config, 4)) ? values[4] : refl.x;
        float d1 = (((c1 >> 17) & 1) == 0 && supported(config, 1)) ? values[5] : 1.0;
        float3 s0 = spec0c.rgb * d0, s1 = spec1c.rgb * refl * d1;
        if (li == count - 1 && ((c1 >> 19) & 1) == 0 && supported(config, 3)) {
            if ((c0 >> 2) & 1) diffuse.a = values[6];
            if ((c0 >> 3) & 1) specular.a = values[6];
        }
        float nl = dot(lv, normal);
        nl = twoSided ? abs(nl) : max(nl, 0.0);
        float clampH = ((c0 >> 27) & 1) ? (nl == 0.0 ? 0.0 : 1.0) : 1.0;
        if (flags & 3) {
            float geo = dot(hv, hv);
            geo = geo == 0.0 ? 0.0 : min(nl / geo, 1.0);
            if (flags & 1) s0 *= geo;
            if (flags & 2) s1 *= geo;
        }
        bool shadowOn = (flags & 16) != 0;
        float3 sp = (((c0 >> 16) & 1) && shadowOn) ? shadow.rgb : float3(1, 1, 1);
        float3 ss = (((c0 >> 17) & 1) && shadowOn) ? shadow.rgb : float3(1, 1, 1);
        diffuse.rgb += (difc.rgb * nl * sp + ambc.rgb) * distAtten * spotAtten;  // the shadow spares the ambient part
        specular.rgb += (s0 + s1) * clampH * distAtten * spotAtten * ss;
    }
    if ((c0 >> 19) & 1) {
        if ((c0 >> 2) & 1) diffuse.a *= shadow.a;
        if ((c0 >> 3) & 1) specular.a *= shadow.a;
    }
    diffuse.rgb += ambient.rgb;
    primary = saturate(diffuse);
    secondary = saturate(specular);
}

// A shadow map texel holds 24 bits of depth and an 8-bit penumbra (as RGBA8: R penumbra, G/B/A depth low/mid/high).
// Lit when the stored depth lies beyond the reference; then the penumbra says how much light.
float shadowTap(int2 p, int2 sz, uint zref) {
    if (p.x < 0 || p.y < 0 || p.x >= sz.x || p.y >= sz.y) return 1.0;
    uint4 b = (uint4)round(tex0.Load(int3(p, 0)) * 255.0);
    uint dep = b.g | (b.b << 8) | (b.a << 16);
    return dep > zref ? float(b.r) / 255.0 : 0.0;
}
// Texture unit 0 as a shadow texture: four comparisons, then filtered (the results, never the depth bytes).
float shadowLookup(PSIn i) {
    float2 st = i.tc01.xy;
    float q = i.tc2w.z;
    if ((shadowCfg.y & 1) == 0 && q != 0) st /= q;
    int zr = (int)(min(abs(q), 1.0) * 16777215.0) - (int)shadowCfg.x;
    uint zref = (uint)max(zr, 0);
    uint W, H;
    tex0.GetDimensions(W, H);
    float2 c = float2(W, H) * float2(st.x, 1.0 - st.y) - 0.5;
    float2 fl = floor(c), f = c - fl;
    int2 p = int2(fl), sz = int2(W, H);
    float t00 = shadowTap(p, sz, zref), t10 = shadowTap(p + int2(1, 0), sz, zref);
    float t01 = shadowTap(p + int2(0, 1), sz, zref), t11 = shadowTap(p + int2(1, 1), sz, zref);
    return lerp(lerp(t00, t10, f.x), lerp(t01, t11, f.x), f.y);
}

float4 shadePixel(PSIn i) {
    uint flags = misc.z;
    float4 tex[4] = { float4(0, 0, 0, 0), float4(0, 0, 0, 0), float4(0, 0, 0, 0), float4(0, 0, 0, 0) };
    if (flags & 0x8000) {
        tex[0] = float4(1, 1, 1, 1);  // (debugging: shadow texture as fully lit)
    } else if (flags & 0x2000) {
        float v = shadowLookup(i);
        tex[0] = float4(v, v, v, v);
    } else if (flags & 0x4000) {
        tex[0] = float4(0, 0, 0, 0);  // unit 0 switched off by its type
    } else if (flags & 0x100) {
        float2 uv = i.tc01.xy;
        if ((flags & 0x1000) && i.tc2w.z != 0) uv /= i.tc2w.z;
        tex[0] = tex0.Sample(samp0, float2(uv.x, 1.0 - uv.y));
    }
    if (flags & 0x200) tex[1] = tex1.Sample(samp1, float2(i.tc01.z, 1.0 - i.tc01.w));
    if (flags & 0x400) {
        float2 uv = (flags & 0x800) ? i.tc01.zw : i.tc2w.xy;
        tex[2] = tex2.Sample(samp2, float2(uv.x, 1.0 - uv.y));
    }
    float4 fragP = float4(0, 0, 0, 0), fragS = float4(0, 0, 0, 0);
    if (flags & 0x40) lighting(i, tex, fragP, fragS);
    float4 primary = saturate(i.color);
    switch ((flags >> 17) & 7) {  // (debugging: one input of the combiners instead of the result)
        case 1: return float4(tex[0].rgb, 1);
        case 2: return float4(tex[1].rgb, 1);
        case 3: return float4(tex[2].rgb, 1);
        case 4: return float4(fragP.rgb, 1);
        case 5: return float4(fragS.rgb, 1);
        case 6: return float4(primary.rgb, 1);
        case 7: return float4(fragP.aaa, 1);
    }
    float4 prev = float4(0, 0, 0, 0);
    float4 buf = bufferInit, nextBuf = bufferInit;
    uint count = misc.x, upd = misc.y;
    for (uint s = 0; s < 6; s++) {
        if (s >= count) break;
        buf = nextBuf;
        uint4 g = stage[s];
        float4 src[6];
        [unroll] for (uint k = 0; k < 6; k++) {
            uint id = (g.x >> (4 * k)) & 15;
            float4 v = prev;
            switch (id) {
                case 0: v = primary; break;
                case 1: v = fragP; break;
                case 2: v = fragS; break;
                case 3: v = tex[0]; break;
                case 4: v = tex[1]; break;
                case 5: v = tex[2]; break;
                case 6: v = tex[3]; break;
                case 13: v = buf; break;
                case 14: v = constColor[s]; break;
            }
            src[k] = v;
        }
        uint cop = g.z & 15, aop = (g.z >> 8) & 15;
        float3 a = colorOperand(g.y & 15, src[0]), b = colorOperand((g.y >> 4) & 15, src[1]), c = colorOperand((g.y >> 8) & 15, src[2]);
        float3 rgb;
        if (cop == 6 || cop == 7) {
            float d = saturate(4.0 * dot(a - 0.5, b - 0.5));
            rgb = float3(d, d, d);
        } else rgb = combine3(cop, a, b, c);
        float alpha;
        if (cop == 7) alpha = rgb.r;
        else alpha = combine1((aop == 6 || aop == 7) ? 0 : aop, alphaOperand((g.y >> 12) & 7, src[3]), alphaOperand((g.y >> 16) & 7, src[4]), alphaOperand((g.y >> 20) & 7, src[5]));
        float cs = (float)(1u << (g.w & 3)), as = (float)(1u << ((g.w >> 8) & 3));
        prev = float4(min(rgb * cs, 1.0), min(alpha * as, 1.0));
        if (s < 4) {
            if ((upd >> s) & 1) nextBuf.rgb = prev.rgb;
            if ((upd >> (4 + s)) & 1) nextBuf.a = prev.a;
        }
    }
    if (flags & 0x10) {
        float z = i.pos.z;
        float fi = ((flags & 0x20) ? 1.0 - z : z) * 128.0;
        float fl = clamp(floor(fi), 0.0, 127.0);
        float2 e = fogLut.Load(int3((int)fl, 0, 0));
        float f = saturate(e.x + e.y * (fi - fl));
        prev.rgb = lerp(fogColor.rgb, prev.rgb, f);
    }
    if (flags & 8) {
        uint a8 = (uint)round(prev.a * 255.0), ref = misc.w;
        bool passed;
        switch (flags & 7) {
            case 0: passed = false; break;
            case 1: passed = true; break;
            case 2: passed = a8 == ref; break;
            case 3: passed = a8 != ref; break;
            case 4: passed = a8 < ref; break;
            case 5: passed = a8 <= ref; break;
            case 6: passed = a8 > ref; break;
            default: passed = a8 >= ref; break;
        }
        if (!passed) discard;
    }
    return prev;
}

float4 psMain(PSIn i) : SV_Target {
    if (misc.z & 0x10000) {  // (debugging: each draw in a colour of its own)
        float4 c = shadePixel(i);
        uint h = shadowCfg.z * 2654435761u;
        return float4(float(h & 255) / 255.0, float((h >> 8) & 255) / 255.0, float((h >> 16) & 255) / 255.0, 1);
    }
    return shadePixel(i);
}

#ifdef SHADOW_PASS
// The shadow pass: the colour buffer, seen as 32-bit words (depth << 8 | penumbra), keeps per pixel the closest
// depth (hard shadow casters, green 0) or the darkest attenuated penumbra (soft ones), as the PICA200 does.
RWTexture2D<uint> shadowBuf : register(u0);
void psShadow(PSIn i) {
    float4 c = shadePixel(i);
    float depth = (shadowCfg.y & 2) ? i.wdepth : i.pos.z;
    uint d = (uint)(saturate(depth) * 16777215.0);
    uint s = (uint)round(saturate(c.g) * 255.0);
    int2 p = int2(i.pos.xy);
    uint old = shadowBuf[p];
    [allow_uav_condition] for (int n = 0; n < 32; n++) {
        uint zs = old >> 8, ss = old & 255u;
        if (d >= zs) break;
        uint nv;
        if (s == 0) {
            nv = (d << 8) | ss;
        } else {
            uint s2 = (uint)clamp(float(s) / (shadowAtt.x + shadowAtt.y * (float(d) / float(zs))), 0.0, 255.0);
            if (s2 >= ss) break;
            nv = (zs << 8) | s2;
        }
        uint seen;
        InterlockedCompareExchange(shadowBuf[p], old, nv, seen);
        if (seen == old) break;
        old = seen;
    }
}
#endif

#ifdef SHADOW_PLANES
// The shadow pass without atomic writes (feature level 10): each shadow map as two float planes, Z (depth) and
// S (penumbra), each kept per pixel by MIN blending (a float holds the 24-bit values exactly). A shadow draw runs
// twice: its hard casters (green 0) lower Z, then its soft ones lower S against the Z the hard ones left. That is
// psShadow's result unless one draw has, at one pixel, a soft caster before a hard one that lowers the depth.
Texture2D<float> zPlane : register(t5);
Texture2D<float> sPlane : register(t6);
Texture2D<uint4> packedMap : register(t7);  // the map as R8G8B8A8_UINT
uint shadowDepth(PSIn i) {
    float depth = (shadowCfg.y & 2) ? i.wdepth : i.pos.z;
    return (uint)(saturate(depth) * 16777215.0);
}
float psShadowHard(PSIn i) : SV_Target {
    float4 c = shadePixel(i);
    if ((uint)round(saturate(c.g) * 255.0) != 0) discard;
    return float(shadowDepth(i));
}
float psShadowSoft(PSIn i) : SV_Target {
    float4 c = shadePixel(i);
    uint s = (uint)round(saturate(c.g) * 255.0), d = shadowDepth(i);
    uint zs = (uint)zPlane.Load(int3(int2(i.pos.xy), 0));
    if (s == 0 || d >= zs) discard;
    return float((uint)clamp(float(s) / (shadowAtt.x + shadowAtt.y * (float(d) / float(zs))), 0.0, 255.0));
}
// Full-screen passes between the planes and the map as the rest of the renderer sees it (RGBA8: R penumbra,
// G/B/A depth bits 0-7/8-15/16-23).
struct Planes {
    float z : SV_Target0;
    float s : SV_Target1;
};
Planes psUnpackPlanes(float4 pos : SV_Position) {
    uint4 b = packedMap.Load(int3(int2(pos.xy), 0));
    Planes o;
    o.z = float(b.g | (b.b << 8) | (b.a << 16));
    o.s = float(b.r);
    return o;
}
uint4 psPackPlanes(float4 pos : SV_Position) : SV_Target {
    int3 p = int3(int2(pos.xy), 0);
    uint z = (uint)zPlane.Load(p), s = (uint)sPlane.Load(p);
    return uint4(s, z & 255u, (z >> 8) & 255u, z >> 16);
}
#endif
)HLSL";

}  // namespace pica

namespace pica {

// Around a translated PICA vertex shader (shader_hlsl.cpp): inputs, uniforms, helpers with the PICA's rules, and the
// output registers mapped to what the fragment stage reads.
inline const char* const kVsPrefix = R"HLSL(
cbuffer Vs : register(b1) {
    float4 c[96];
    int4 iu[4];
    uint4 bools;
    uint4 inRegs[12];
    uint4 outRegs[7];
    uint4 outSem[7];
    uint4 vsMisc;   // x: outputs, y: attributes
    float4 vp;      // x: depth scale, y: depth offset
};
struct VSInP {
    float4 a0 : ATTR0; float4 a1 : ATTR1; float4 a2 : ATTR2; float4 a3 : ATTR3;
    float4 a4 : ATTR4; float4 a5 : ATTR5; float4 a6 : ATTR6; float4 a7 : ATTR7;
    float4 a8 : ATTR8; float4 a9 : ATTR9; float4 a10 : ATTR10; float4 a11 : ATTR11;
};
struct VSOutP {
    float4 pos : SV_Position;
    float4 color : COLOR;
    float4 tc01 : TEXCOORD0;
    float4 tc2w : TEXCOORD1;
    float4 quat : TEXCOORD2;
    float4 view : TEXCOORD3;
    float wdepth : TEXCOORD4;
    float2 clip : SV_ClipDistance0;
};
float4 pmul(float4 a, float4 b) {
    float4 m = a * b;
    return (m != m && a == a && b == b) ? float4(0, 0, 0, 0) : m;
}
float dot3(float4 a, float4 b) { float4 m = pmul(a, b); return m.x + m.y + m.z; }
float dot4(float4 a, float4 b) { float4 m = pmul(a, b); return m.x + m.y + m.z + m.w; }
float4 pmax(float4 a, float4 b) { return (a > b) ? a : b; }
float4 pmin(float4 a, float4 b) { return (a < b) ? a : b; }
void body(float4 v[16], inout float4 r[16], inout float4 o[16], inout int a0x, inout int a0y, inout int aL, inout bool cmpx, inout bool cmpy) {
)HLSL";

inline const char* const kVsSuffix = R"HLSL(
}
VSOutP vsPica(VSInP i) {
    float4 attrs[12] = { i.a0, i.a1, i.a2, i.a3, i.a4, i.a5, i.a6, i.a7, i.a8, i.a9, i.a10, i.a11 };
    float4 v[16];
    float4 r[16];
    float4 o[16];
    [unroll] for (int q = 0; q < 16; q++) { v[q] = float4(0, 0, 0, 1); r[q] = float4(0, 0, 0, 0); o[q] = float4(0, 0, 0, 0); }
    for (uint a = 0; a < 12; a++) if (a < vsMisc.y) v[inRegs[a].x] = attrs[a];
    int a0x = 0, a0y = 0, aL = 0;
    bool cmpx = false, cmpy = false;
    body(v, r, o, a0x, a0y, aL, cmpx, cmpy);
    // Each output component by its meaning (0-3 position, 4-7 quaternion, 8-11 colour, 12-15 texcoords 0 and 1,
    // 16 texcoord 0 w, 18-20 view, 22-23 texcoord 2).
    float m[32];
    [unroll] for (int q2 = 0; q2 < 32; q2++) m[q2] = 0;
    m[3] = 1;
    for (uint k = 0; k < 7; k++) {
        if (k >= vsMisc.x) break;
        float4 val = o[outRegs[k].x];
        uint sem = outSem[k].x;
        m[sem & 0x1F] = val.x;
        m[(sem >> 8) & 0x1F] = val.y;
        m[(sem >> 16) & 0x1F] = val.z;
        m[(sem >> 24) & 0x1F] = val.w;
    }
    float4 pos = float4(m[0], m[1], m[2], m[3]);
    float4 quat = float4(m[4], m[5], m[6], m[7]);
    float4 color = min(abs(float4(m[8], m[9], m[10], m[11])), 1.0);
    float4 tc01 = float4(m[12], m[13], m[14], m[15]);
    float4 tc2w = float4(m[22], m[23], m[16], 0);
    float4 view = float4(m[18], m[19], m[20], 0);
    VSOutP outp;
    outp.pos = float4(pos.x, pos.y, pos.z * vp.x + vp.y * pos.w, pos.w);
    outp.wdepth = outp.pos.z;
    outp.clip = float2(-pos.z, pos.z + pos.w);
    outp.color = color;
    outp.tc01 = tc01;
    outp.tc2w = tc2w;
    outp.quat = quat;
    outp.view = view;
    return outp;
}
)HLSL";

}  // namespace pica
