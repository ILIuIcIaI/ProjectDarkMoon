// The PICA200 vertex shader unit: 16 inputs, 16 temporaries, 96 float uniforms, address registers, two condition
// flags, calls, ifs and loops. Multiplication follows the GPU's rule that 0 times anything is 0.
#include <algorithm>
#include <map>
#include <string>
#include <cmath>

#include "core/gpu/pica.h"

namespace pica {

namespace {

inline float mul(float a, float b) {
    const float r = a * b;
    if (r != r && !(a != a) && !(b != b)) return 0.0f;  // 0 * inf on the PICA gives 0
    return r;
}

struct Frame {
    u32 end, ret, repeat, loopStart;
    s32 increment;
    bool loop;
};

// An instruction taken apart once: register numbers, address register, swizzles and negation of each source.
struct Decoded {
    u8 op;
    u8 dest, mask;
    u8 src[3];
    u8 rel[3];
    u8 sel[3][4];
    bool neg[3];
};

struct Program {
    u64 version = ~0ull;
    Decoded ins[4096];
};
Program g_program;

void decode(u32 pc, Decoded& d) {
    const ShaderState& s = g_vs;
    const u32 ins = s.code[pc];
    const u32 op = ins >> 26;
    d = Decoded{};
    d.op = u8(op);
    auto sels = [&](u32 sw) {
        const u32 bits[3] = {sw >> 5 & 0xFF, sw >> 14 & 0xFF, sw >> 23 & 0xFF};
        for (int k = 0; k < 3; k++)
            for (int c = 0; c < 4; c++) d.sel[k][c] = u8(bits[k] >> (6 - 2 * c) & 3);
        d.neg[0] = sw >> 4 & 1, d.neg[1] = sw >> 13 & 1, d.neg[2] = sw >> 22 & 1;
        d.mask = u8(sw & 15);
    };
    if (op >= 0x30) {
        const bool inverted = op < 0x38;
        sels(s.swizzle[ins & 0x1F]);
        d.dest = u8(ins >> 24 & 0x1F);
        const u8 rel = u8(ins >> 22 & 3);
        d.src[0] = u8(ins >> 17 & 0x1F);
        if (inverted) d.src[1] = u8(ins >> 12 & 0x1F), d.src[2] = u8(ins >> 5 & 0x7F), d.rel[2] = rel;
        else d.src[1] = u8(ins >> 10 & 0x7F), d.src[2] = u8(ins >> 5 & 0x1F), d.rel[1] = rel;
    } else if (op < 0x20 || op == 0x2E || op == 0x2F) {
        sels(s.swizzle[ins & 0x7F]);
        const bool inverted = op >= 0x18 && op <= 0x1B;
        const u8 rel = u8(ins >> 19 & 3);
        if (inverted) d.src[0] = u8(ins >> 14 & 0x1F), d.src[1] = u8(ins >> 7 & 0x7F), d.rel[1] = rel;
        else d.src[0] = u8(ins >> 12 & 0x7F), d.src[1] = u8(ins >> 7 & 0x1F), d.rel[0] = rel;
        d.dest = u8(ins >> 21 & 0x1F);
    }
}

}  // namespace

u64 g_shaderVersion = 1;
u32 g_codeLo = 0, g_codeHi = 4095, g_codeMax = 0;
bool g_swizzleDirty = true;

u32 shaderCodeEnd() { return g_codeMax; }

void markShaderCode(u32 index) {
    g_codeLo = std::min(g_codeLo, index), g_codeHi = std::max(g_codeHi, index), g_codeMax = std::max(g_codeMax, index);
    g_shaderVersion++;
}
void markShaderSwizzle() {
    g_swizzleDirty = true;
    g_shaderVersion++;
}

// Takes apart only what changed: the written instructions, or all used ones when an operand pattern changed.
std::map<u64, std::string> g_programInfo;

std::string shaderReport() {
    std::string r;
    for (auto& [h, info] : g_programInfo) r += info + '\n';
    return r;
}

void prepareShader() {
    if (g_program.version == g_shaderVersion) return;
    g_program.version = g_shaderVersion;
    u32 lo = g_codeLo, hi = g_codeHi;
    if (g_swizzleDirty) lo = 0, hi = std::max(hi, g_codeMax);
    for (u32 pc = lo; pc <= hi && pc < 4096; pc++) decode(pc, g_program.ins[pc]);
    g_codeLo = 4096, g_codeHi = 0, g_swizzleDirty = false;
    // Statistics: which flow control each program uses (for the GPU translation).
    const u32 entry = g_regs[0x2BA] & 0xFFFF;
    u64 h = 1469598103934665603ull;
    for (u32 pc = 0; pc <= g_codeMax && pc < 4096; pc++) h = (h ^ g_vs.code[pc]) * 1099511628211ull;
    h ^= entry;
    if (!g_programInfo.count(h)) {
        static const char* const kNames[0x40] = {};
        int counts[0x40] = {};
        u32 end = entry;
        for (u32 pc = entry; pc <= g_codeMax && pc < 4096; pc++) {
            const u32 op = g_vs.code[pc] >> 26;
            counts[op]++;
            if (op == 0x22) { end = pc; break; }
        }
        (void)kNames;
        char b[256];
        snprintf(b, sizeof b, "program %016llX entry %u length %u: call %d callc %d callu %d ifu %d ifc %d loop %d jmpc %d jmpu %d break %d breakc %d cmp %d",
                 (unsigned long long)h, entry, end - entry, counts[0x24], counts[0x25], counts[0x26], counts[0x27], counts[0x28], counts[0x29], counts[0x2C],
                 counts[0x2D], counts[0x20], counts[0x23], counts[0x2E] + counts[0x2F]);
        g_programInfo[h] = b;
    }
}

void runVertexShader(const Vec4* inputs, Vec4* out) {
    const ShaderState& s = g_vs;
    Vec4 r[16]{};
    s32 a0x = 0, a0y = 0, aL = 0;
    bool cmpX = false, cmpY = false;
    Frame stack[16];
    int depth = 0;
    u32 pc = g_regs[0x2BA] & 0xFFFF;

    auto src = [&](u32 reg, int rel) -> const Vec4& {
        if (reg < 0x10) return inputs[reg];
        if (reg < 0x20) return r[reg - 0x10];
        s32 idx = s32(reg - 0x20);
        if (rel == 1) idx += a0x;
        else if (rel == 2) idx += a0y;
        else if (rel == 3) idx += aL;
        static const Vec4 kZero{};
        return idx >= 0 && idx < 96 ? s.f[idx] : kZero;
    };
    auto store = [&](u32 dest, u32 mask, const Vec4& v) {
        Vec4* d = dest < 0x10 ? &out[dest] : &r[(dest - 0x10) & 15];
        for (int k = 0; k < 4; k++)
            if (mask & (8 >> k)) (*d)[size_t(k)] = v[size_t(k)];
    };
    auto condition = [&](u32 ins) {
        const bool refX = ins >> 25 & 1, refY = ins >> 24 & 1;
        switch (ins >> 22 & 3) {
            case 0: return (cmpX == refX) || (cmpY == refY);
            case 1: return (cmpX == refX) && (cmpY == refY);
            case 2: return cmpX == refX;
            default: return cmpY == refY;
        }
    };
    auto call = [&](u32 offset, u32 num, u32 ret, u32 repeat, s32 inc, bool loop) {
        if (depth < 16) stack[depth++] = {offset + num, ret, repeat, offset, inc, loop};
        pc = offset;
    };

    for (int guard = 0; guard < 100000; guard++) {
        if (depth) {
            Frame& f = stack[depth - 1];
            if (pc == f.end) {
                if (f.loop) aL += f.increment;
                if (f.loop && f.repeat-- != 0) {
                    pc = f.loopStart;
                } else {
                    pc = f.ret;
                    depth--;
                }
                continue;
            }
        }
        if (pc >= 4096) return;
        const u32 ins = s.code[pc];
        const u32 op = ins >> 26;
        u32 next = pc + 1;
        const Decoded& d = g_program.ins[pc];
        auto operand = [&](int k) {
            const Vec4& v = src(d.src[k], d.rel[k]);
            Vec4 o;
            for (int c = 0; c < 4; c++) o[size_t(c)] = d.neg[k] ? -v[d.sel[k][c]] : v[d.sel[k][c]];
            return o;
        };
        if (op >= 0x30) {  // mad, madi
            const Vec4 x = operand(0), y = operand(1), z = operand(2);
            Vec4 v;
            for (int k = 0; k < 4; k++) v[size_t(k)] = mul(x[size_t(k)], y[size_t(k)]) + z[size_t(k)];
            store(d.dest, d.mask, v);
            pc = next;
            continue;
        }
        if (op < 0x20 || op == 0x2E || op == 0x2F) {
            const Vec4 x = operand(0), y = operand(1);
            const u32 dest = d.dest, mask = d.mask;
            Vec4 v{};
            switch (op) {
                case 0x00: for (int k = 0; k < 4; k++) v[size_t(k)] = x[size_t(k)] + y[size_t(k)]; break;
                case 0x01: v.fill(mul(x[0], y[0]) + mul(x[1], y[1]) + mul(x[2], y[2])); break;
                case 0x02: v.fill(mul(x[0], y[0]) + mul(x[1], y[1]) + mul(x[2], y[2]) + mul(x[3], y[3])); break;
                case 0x03: case 0x18: v.fill(mul(x[0], y[0]) + mul(x[1], y[1]) + mul(x[2], y[2]) + y[3]); break;
                case 0x04: case 0x19: v = {1.0f, mul(x[1], y[1]), x[2], y[3]}; break;
                case 0x05: v.fill(std::exp2(x[0])); break;
                case 0x06: v.fill(std::log2(x[0])); break;
                case 0x07: {  // litp
                    v[0] = std::fmax(x[0], 0.0f);
                    v[1] = std::fmin(std::fmax(x[1], -127.9961f), 127.9961f);
                    v[2] = std::fmax(x[2], 0.0f);
                    v[3] = std::fmax(x[3], 0.0f);
                    cmpX = x[0] >= 0.0f;
                    cmpY = x[3] >= 0.0f;
                    break;
                }
                case 0x08: for (int k = 0; k < 4; k++) v[size_t(k)] = mul(x[size_t(k)], y[size_t(k)]); break;
                case 0x09: case 0x1A: for (int k = 0; k < 4; k++) v[size_t(k)] = x[size_t(k)] >= y[size_t(k)] ? 1.0f : 0.0f; break;
                case 0x0A: case 0x1B: for (int k = 0; k < 4; k++) v[size_t(k)] = x[size_t(k)] < y[size_t(k)] ? 1.0f : 0.0f; break;
                case 0x0B: for (int k = 0; k < 4; k++) v[size_t(k)] = std::floor(x[size_t(k)]); break;
                case 0x0C: for (int k = 0; k < 4; k++) v[size_t(k)] = x[size_t(k)] > y[size_t(k)] ? x[size_t(k)] : y[size_t(k)]; break;
                case 0x0D: for (int k = 0; k < 4; k++) v[size_t(k)] = x[size_t(k)] < y[size_t(k)] ? x[size_t(k)] : y[size_t(k)]; break;
                case 0x0E: v.fill(1.0f / x[0]); break;
                case 0x0F: v.fill(1.0f / std::sqrt(x[0])); break;
                case 0x12:  // mova
                    if (mask & 8) a0x = s32(x[0]);
                    if (mask & 4) a0y = s32(x[1]);
                    pc = next;
                    continue;
                case 0x13: v = x; break;
                case 0x2E: case 0x2F: {  // cmp
                    auto cmp = [](u32 o, float p, float q) {
                        switch (o) {
                            case 0: return p == q;
                            case 1: return p != q;
                            case 2: return p < q;
                            case 3: return p <= q;
                            case 4: return p > q;
                            case 5: return p >= q;
                            default: return true;
                        }
                    };
                    cmpX = cmp(ins >> 24 & 7, x[0], y[0]);
                    cmpY = cmp(ins >> 21 & 7, x[1], y[1]);
                    pc = next;
                    continue;
                }
                default: pc = next; continue;
            }
            store(dest, mask, v);
            pc = next;
            continue;
        }
        const u32 dst = ins >> 10 & 0xFFF, num = ins & 0xFF;
        switch (op) {
            case 0x21: break;           // nop
            case 0x22: return;          // end
            case 0x20: case 0x23:       // break, breakc
                if (op == 0x20 || condition(ins)) {
                    while (depth && !stack[depth - 1].loop) depth--;
                    if (depth) {
                        next = stack[depth - 1].ret;
                        depth--;
                    }
                }
                break;
            case 0x24: call(dst, num, next, 0, 0, false); continue;
            case 0x25: if (condition(ins)) { call(dst, num, next, 0, 0, false); continue; } break;
            case 0x26: if (s.b[ins >> 22 & 15]) { call(dst, num, next, 0, 0, false); continue; } break;
            case 0x27: case 0x28: {  // ifu, ifc
                const bool c = op == 0x27 ? s.b[ins >> 22 & 15] : condition(ins);
                if (c) call(next, dst - next, dst + num, 0, 0, false);
                else call(dst, num, dst + num, 0, 0, false);
                continue;
            }
            case 0x29: {  // loop
                const u8* iu = s.i[ins >> 22 & 3];
                aL = iu[1];
                call(next, dst - pc, dst + 1, iu[0], s8(iu[2]), true);
                continue;
            }
            case 0x2C: if (condition(ins)) next = dst; break;
            case 0x2D: if (s.b[ins >> 22 & 15] == !(num & 1)) next = dst; break;
            default: break;  // emit / setemit: geometry shaders only
        }
        pc = next;
    }
}

}  // namespace pica
