#include "core/arm/interpreter.h"

#include <cmath>

#include "core/memory.h"

namespace arm {

Env g_env;

namespace {

inline u32 ld32(u32 a) { return memory::read<u32>(a); }
inline u16 ld16(u32 a) { return memory::read<u16>(a); }
inline u8 ld8(u32 a) { return memory::read<u8>(a); }
inline void st32(u32 a, u32 v) { memory::write<u32>(a, v); }
inline void st16(u32 a, u16 v) { memory::write<u16>(a, v); }
inline void st8(u32 a, u8 v) { memory::write<u8>(a, v); }

inline u32 ror(u32 v, u32 n) {
    n &= 31;
    return n ? (v >> n | v << (32 - n)) : v;
}

int popcount(u32 v) { return __builtin_popcount(v); }

// Immediate shifts, with the amount as the decoder left it (lsr/asr #32, rrx as its own type).
u32 shiftImm(u32 v, u8 type, u32 amt, bool& carry) {
    switch (type) {
        case kLsl:
            if (amt == 0) return v;
            carry = v >> (32 - amt) & 1;
            return v << amt;
        case kLsr:
            if (amt >= 32) {
                carry = v >> 31;
                return 0;
            }
            carry = v >> (amt - 1) & 1;
            return v >> amt;
        case kAsr:
            if (amt >= 32) {
                carry = v >> 31;
                return u32(s32(v) >> 31);
            }
            carry = v >> (amt - 1) & 1;
            return u32(s32(v) >> amt);
        case kRor:
            carry = v >> (amt - 1) & 1;
            return ror(v, amt);
        default: {  // rrx
            const bool in = carry;
            carry = v & 1;
            return u32(in) << 31 | v >> 1;
        }
    }
}

// Shifts by the bottom byte of a register.
u32 shiftReg(u32 v, u8 type, u32 amt, bool& carry) {
    if (amt == 0) return v;
    switch (type) {
        case kLsl:
            if (amt < 32) {
                carry = v >> (32 - amt) & 1;
                return v << amt;
            }
            carry = amt == 32 ? (v & 1) : 0;
            return 0;
        case kLsr:
            if (amt < 32) {
                carry = v >> (amt - 1) & 1;
                return v >> amt;
            }
            carry = amt == 32 ? v >> 31 : 0;
            return 0;
        case kAsr:
            if (amt < 32) {
                carry = v >> (amt - 1) & 1;
                return u32(s32(v) >> amt);
            }
            carry = v >> 31;
            return u32(s32(v) >> 31);
        default: {
            const u32 a = amt & 31;
            if (a == 0) {
                carry = v >> 31;
                return v;
            }
            carry = v >> (a - 1) & 1;
            return ror(v, a);
        }
    }
}

inline u32 addWithCarry(u32 a, u32 b, bool cin, bool& cout, bool& vout) {
    const u64 r = u64(a) + b + cin;
    const u32 res = u32(r);
    cout = r >> 32;
    vout = ((~(a ^ b)) & (a ^ res)) >> 31;
    return res;
}

inline void branchTo(Cpu& c, u32 target) { c.r[15] = c.thumb ? target & ~1u : target & ~3u; }
// bx, and loads into the pc (ARMv5 and later): bit 0 chooses Thumb.
inline void interwork(Cpu& c, u32 target) {
    c.thumb = target & 1;
    c.r[15] = c.thumb ? target & ~1u : target & ~3u;
}

inline s32 half(u32 v, bool top) { return top ? s32(v) >> 16 : s16(v); }

inline s32 saturate(s64 v, bool& sat) {
    if (v > INT32_MAX) {
        sat = true;
        return INT32_MAX;
    }
    if (v < INT32_MIN) {
        sat = true;
        return INT32_MIN;
    }
    return s32(v);
}

inline s32 signedSat(s64 v, int bits, bool& sat) {
    const s64 hi = (s64(1) << (bits - 1)) - 1, lo = -(s64(1) << (bits - 1));
    if (v > hi) {
        sat = true;
        return s32(hi);
    }
    if (v < lo) {
        sat = true;
        return s32(lo);
    }
    return s32(v);
}

inline u32 unsignedSat(s64 v, int bits, bool& sat) {
    const s64 hi = (s64(1) << bits) - 1;
    if (v > hi) {
        sat = true;
        return u32(hi);
    }
    if (v < 0) {
        sat = true;
        return 0;
    }
    return u32(v);
}

// The parallel add/subtract family (sadd16, uqsub8, shasx, ...).
u32 parallel(Cpu& c, u8 sub, u32 a, u32 b) {
    const int prefix = sub >> 3, op = sub & 7;
    const bool sgn = prefix <= 3;
    const bool setGe = prefix == 1 || prefix == 5, sat = prefix == 2 || prefix == 6, halve = prefix == 3 || prefix == 7;
    u32 result = 0;
    u8 ge = 0;
    auto lane = [&](s64 x, int bits, int index, int geBits) {
        // x is the exact result of the lane.
        if (setGe) {
            const bool flag = sgn ? x >= 0 : (op == 0 || op == 4 || (op == 1 && index == 1) || (op == 2 && index == 0)) ? x >= (s64(1) << bits) : x >= 0;
            if (flag) ge |= u8(((1 << geBits) - 1) << (index * geBits));
        }
        s64 v = x;
        if (halve) v = x >> 1;
        else if (sat) {
            const s64 hi = sgn ? (s64(1) << (bits - 1)) - 1 : (s64(1) << bits) - 1, lo = sgn ? -(s64(1) << (bits - 1)) : 0;
            v = v > hi ? hi : v < lo ? lo : v;
        }
        result |= (u32(v) & ((1u << bits) - 1)) << (index * bits);
    };
    if (op == 4 || op == 7) {  // 8-bit lanes
        for (int k = 0; k < 4; k++) {
            const s64 x = sgn ? s8(a >> (8 * k)) : u8(a >> (8 * k)), y = sgn ? s8(b >> (8 * k)) : u8(b >> (8 * k));
            lane(op == 4 ? x + y : x - y, 8, k, 1);
        }
    } else {
        const s64 alo = sgn ? s16(a) : u16(a), ahi = sgn ? s16(a >> 16) : u16(a >> 16);
        const s64 blo = sgn ? s16(b) : u16(b), bhi = sgn ? s16(b >> 16) : u16(b >> 16);
        s64 lo, hi;
        switch (op) {
            case 0: lo = alo + blo, hi = ahi + bhi; break;  // add16
            case 1: lo = alo - bhi, hi = ahi + blo; break;  // asx
            case 2: lo = alo + bhi, hi = ahi - blo; break;  // sax
            default: lo = alo - blo, hi = ahi - bhi; break; // sub16
        }
        // For unsigned add lanes GE means a carry out; for subtract lanes no borrow.
        if (setGe && !sgn) {
            const bool loAdd = op == 0 || op == 2, hiAdd = op == 0 || op == 1;
            if (loAdd ? lo >= 0x10000 : lo >= 0) ge |= 3;
            if (hiAdd ? hi >= 0x10000 : hi >= 0) ge |= 12;
            result = (u32(lo) & 0xFFFF) | (u32(hi) & 0xFFFF) << 16;
            c.ge = ge;
            return result;
        }
        lane(lo, 16, 0, 2);
        lane(hi, 16, 1, 2);
    }
    if (setGe) c.ge = ge;
    return result;
}

void vfpCompare(Cpu& c, double a, double b) {
    u32 nzcv;
    if (std::isnan(a) || std::isnan(b)) nzcv = 0x3;
    else if (a == b) nzcv = 0x6;
    else if (a < b) nzcv = 0x8;
    else nzcv = 0x2;
    c.fpscr = (c.fpscr & 0x0FFFFFFF) | nzcv << 28;
}

// Float to integer with the ARM rules: NaN gives 0, out of range saturates.
u32 toInt(double x, bool sgn, bool roundZero) {
    if (std::isnan(x)) return 0;
    x = roundZero ? std::trunc(x) : std::nearbyint(x);
    if (sgn) {
        if (x >= 2147483647.0) return 0x7FFFFFFF;
        if (x <= -2147483648.0) return 0x80000000;
        return u32(s32(x));
    }
    if (x >= 4294967295.0) return 0xFFFFFFFF;
    if (x <= 0) return 0;
    return u32(x);
}

void vfp(Cpu& c, const Instr& i) {
    if (i.dbl) {
        const double d = c.d(i.rd), n = c.d(i.rn), m = c.d(i.rm);
        switch (i.op) {
            case Op::Vmla: c.setD(i.rd, d + n * m); return;
            case Op::Vmls: c.setD(i.rd, d - n * m); return;
            case Op::Vnmla: c.setD(i.rd, -d - n * m); return;
            case Op::Vnmls: c.setD(i.rd, -d + n * m); return;
            case Op::Vmul: c.setD(i.rd, n * m); return;
            case Op::Vnmul: c.setD(i.rd, -(n * m)); return;
            case Op::Vadd: c.setD(i.rd, n + m); return;
            case Op::Vsub: c.setD(i.rd, n - m); return;
            case Op::Vdiv: c.setD(i.rd, n / m); return;
            case Op::Vmov: c.s[i.rd * 2] = c.s[i.rm * 2], c.s[i.rd * 2 + 1] = c.s[i.rm * 2 + 1]; return;
            case Op::Vabs: c.s[i.rd * 2] = c.s[i.rm * 2], c.s[i.rd * 2 + 1] = c.s[i.rm * 2 + 1] & 0x7FFFFFFF; return;
            case Op::Vneg: c.s[i.rd * 2] = c.s[i.rm * 2], c.s[i.rd * 2 + 1] = c.s[i.rm * 2 + 1] ^ 0x80000000; return;
            case Op::Vsqrt: c.setD(i.rd, std::sqrt(m)); return;
            case Op::Vcmp: case Op::Vcmpe: vfpCompare(c, d, i.zero ? 0.0 : m); return;
            case Op::VcvtFF: c.setF(i.rd, float(m)); return;
            case Op::VcvtFI: c.setD(i.rd, i.sgn ? double(s32(c.s[i.rm])) : double(c.s[i.rm])); return;
            case Op::VcvtIF: c.s[i.rd] = toInt(m, i.sgn, i.rz || (c.fpscr >> 22 & 3) == 3); return;
            default: return;
        }
    }
    const float d = c.f(i.rd), n = c.f(i.rn), m = c.f(i.rm);
    switch (i.op) {
        case Op::Vmla: c.setF(i.rd, d + n * m); return;
        case Op::Vmls: c.setF(i.rd, d - n * m); return;
        case Op::Vnmla: c.setF(i.rd, -d - n * m); return;
        case Op::Vnmls: c.setF(i.rd, -d + n * m); return;
        case Op::Vmul: c.setF(i.rd, n * m); return;
        case Op::Vnmul: c.setF(i.rd, -(n * m)); return;
        case Op::Vadd: c.setF(i.rd, n + m); return;
        case Op::Vsub: c.setF(i.rd, n - m); return;
        case Op::Vdiv: c.setF(i.rd, n / m); return;
        case Op::Vmov: c.s[i.rd] = c.s[i.rm]; return;
        case Op::Vabs: c.s[i.rd] = c.s[i.rm] & 0x7FFFFFFF; return;
        case Op::Vneg: c.s[i.rd] = c.s[i.rm] ^ 0x80000000; return;
        case Op::Vsqrt: c.setF(i.rd, std::sqrt(m)); return;
        case Op::Vcmp: case Op::Vcmpe: vfpCompare(c, d, i.zero ? 0.0 : m); return;
        case Op::VcvtFF: c.setD(i.rd, double(m)); return;
        case Op::VcvtFI: c.setF(i.rd, i.sgn ? float(s32(c.s[i.rm])) : float(c.s[i.rm])); return;
        case Op::VcvtIF: c.s[i.rd] = toInt(m, i.sgn, i.rz || (c.fpscr >> 22 & 3) == 3); return;
        default: return;
    }
}

}  // namespace

bool conditionPassed(const Cpu& c, u8 cond) {
    switch (cond) {
        case 0: return c.z;
        case 1: return !c.z;
        case 2: return c.c;
        case 3: return !c.c;
        case 4: return c.n;
        case 5: return !c.n;
        case 6: return c.v;
        case 7: return !c.v;
        case 8: return c.c && !c.z;
        case 9: return !c.c || c.z;
        case 10: return c.n == c.v;
        case 11: return c.n != c.v;
        case 12: return !c.z && c.n == c.v;
        case 13: return c.z || c.n != c.v;
        default: return true;
    }
}

void execute(Cpu& c, const Instr& i, u32 addr) {
    if (!conditionPassed(c, i.cond)) return;
    const u32 pcv = addr + (c.thumb ? 4 : 8);
    auto R = [&](u8 n) -> u32 { return n == 15 ? pcv : c.r[n]; };
    // The base of pc-relative loads and adr: in Thumb the pc is rounded down to a word.
    auto base = [&](u8 n) -> u32 { return n == 15 ? (c.thumb ? pcv & ~3u : pcv) : c.r[n]; };
    auto fault = [&](const char* why) {
        c.r[15] = addr;
        if (g_env.fault) g_env.fault(c, i, addr, why);
    };

    const Op op = i.op;
    if (op >= Op::And && op <= Op::Mvn) {
        bool carry = c.c, overflow = c.v;
        u32 b;
        if (i.imm) {
            b = i.value;
            if (i.amount) carry = b >> 31;
        } else if (i.regShift) {
            b = shiftReg(R(i.rm), i.shift, c.r[i.rs] & 0xFF, carry);
        } else {
            b = shiftImm(R(i.rm), i.shift, i.amount, carry);
        }
        const u32 a = i.imm ? base(i.rn) : R(i.rn);  // (Thumb add rd, pc reads the pc unrounded)
        u32 r = 0;
        bool write = true, arith = true;
        switch (op) {
            case Op::And: r = a & b, arith = false; break;
            case Op::Eor: r = a ^ b, arith = false; break;
            case Op::Sub: r = addWithCarry(a, ~b, true, carry, overflow); break;
            case Op::Rsb: r = addWithCarry(b, ~a, true, carry, overflow); break;
            case Op::Add: r = addWithCarry(a, b, false, carry, overflow); break;
            case Op::Adc: r = addWithCarry(a, b, c.c, carry, overflow); break;
            case Op::Sbc: r = addWithCarry(a, ~b, c.c, carry, overflow); break;
            case Op::Rsc: r = addWithCarry(b, ~a, c.c, carry, overflow); break;
            case Op::Tst: r = a & b, arith = false, write = false; break;
            case Op::Teq: r = a ^ b, arith = false, write = false; break;
            case Op::Cmp: r = addWithCarry(a, ~b, true, carry, overflow), write = false; break;
            case Op::Cmn: r = addWithCarry(a, b, false, carry, overflow), write = false; break;
            case Op::Orr: r = a | b, arith = false; break;
            case Op::Mov: r = b, arith = false; break;
            case Op::Bic: r = a & ~b, arith = false; break;
            default: r = ~b, arith = false; break;  // mvn
        }
        if (write && i.rd == 15) {
            branchTo(c, r);
            return;
        }
        if (i.s) {
            c.n = r >> 31, c.z = r == 0, c.c = carry;
            if (arith) c.v = overflow;
        }
        if (write) c.r[i.rd] = r;
        return;
    }

    switch (op) {
        // Multiplies.
        case Op::Mul:
        case Op::Mla: {
            const u32 r = R(i.rn) * R(i.rm) + (op == Op::Mla ? R(i.rs) : 0);
            c.r[i.rd] = r;
            if (i.s) c.n = r >> 31, c.z = r == 0;
            return;
        }
        case Op::Umull: case Op::Umlal: case Op::Smull: case Op::Smlal: {
            u64 r = (op == Op::Umull || op == Op::Umlal) ? u64(R(i.rn)) * R(i.rm) : u64(s64(s32(R(i.rn))) * s32(R(i.rm)));
            if (op == Op::Umlal || op == Op::Smlal) r += u64(c.r[i.rs]) << 32 | c.r[i.rd];
            c.r[i.rd] = u32(r), c.r[i.rs] = u32(r >> 32);
            if (i.s) c.n = r >> 63, c.z = r == 0;
            return;
        }
        case Op::Umaal: {
            const u64 r = u64(R(i.rn)) * R(i.rm) + c.r[i.rd] + c.r[i.rs];
            c.r[i.rd] = u32(r), c.r[i.rs] = u32(r >> 32);
            return;
        }
        case Op::Smulxy: c.r[i.rd] = u32(half(R(i.rn), i.x) * half(R(i.rm), i.y)); return;
        case Op::Smlaxy: {
            const s64 r = s64(half(R(i.rn), i.x) * half(R(i.rm), i.y)) + s32(R(i.rs));
            if (r != s32(r)) c.q = true;
            c.r[i.rd] = u32(r);
            return;
        }
        case Op::Smulwy: c.r[i.rd] = u32((s64(s32(R(i.rn))) * half(R(i.rm), i.y)) >> 16); return;
        case Op::Smlawy: {
            const s64 r = ((s64(s32(R(i.rn))) * half(R(i.rm), i.y)) >> 16) + s32(R(i.rs));
            if (r != s32(r)) c.q = true;
            c.r[i.rd] = u32(r);
            return;
        }
        case Op::Smlalxy: {
            const s64 r = s64(u64(c.r[i.rs]) << 32 | c.r[i.rd]) + s64(half(R(i.rn), i.x)) * half(R(i.rm), i.y);
            c.r[i.rd] = u32(r), c.r[i.rs] = u32(u64(r) >> 32);
            return;
        }
        case Op::Smlad: case Op::Smlsd: case Op::Smuad: case Op::Smusd: {
            const u32 n = R(i.rn), m = i.x ? ror(R(i.rm), 16) : R(i.rm);
            const s64 p1 = s64(s16(n)) * s16(m), p2 = s64(s32(n) >> 16) * (s32(m) >> 16);
            s64 r = (op == Op::Smlad || op == Op::Smuad) ? p1 + p2 : p1 - p2;
            if (op == Op::Smlad || op == Op::Smlsd) r += s32(R(i.rs));
            if (r != s32(r)) c.q = true;
            c.r[i.rd] = u32(r);
            return;
        }
        case Op::Smlald: case Op::Smlsld: {
            const u32 n = R(i.rn), m = i.x ? ror(R(i.rm), 16) : R(i.rm);
            const s64 p1 = s64(s16(n)) * s16(m), p2 = s64(s32(n) >> 16) * (s32(m) >> 16);
            const s64 r = s64(u64(c.r[i.rd]) << 32 | c.r[i.rs]) + (op == Op::Smlald ? p1 + p2 : p1 - p2);
            c.r[i.rs] = u32(r), c.r[i.rd] = u32(u64(r) >> 32);
            return;
        }
        case Op::Smmla: case Op::Smmls: case Op::Smmul: {
            const s64 p = s64(s32(R(i.rn))) * s32(R(i.rm));
            s64 r = op == Op::Smmul ? p : op == Op::Smmla ? (s64(u64(R(i.rs)) << 32)) + p : (s64(u64(R(i.rs)) << 32)) - p;
            if (i.x) r += 0x80000000;
            c.r[i.rd] = u32(u64(r) >> 32);
            return;
        }
        case Op::Usad8: case Op::Usada8: {
            const u32 n = R(i.rn), m = R(i.rm);
            u32 sum = op == Op::Usada8 ? R(i.rs) : 0;
            for (int k = 0; k < 32; k += 8) {
                const int d = int((n >> k) & 0xFF) - int((m >> k) & 0xFF);
                sum += u32(d < 0 ? -d : d);
            }
            c.r[i.rd] = sum;
            return;
        }

        // Saturating arithmetic.
        case Op::Qadd: case Op::Qsub: case Op::Qdadd: case Op::Qdsub: {
            bool sat = false;
            s64 n = s32(R(i.rn));
            if (op == Op::Qdadd || op == Op::Qdsub) n = saturate(n * 2, sat);
            const s32 r = saturate(op == Op::Qadd || op == Op::Qdadd ? s64(s32(R(i.rm))) + n : s64(s32(R(i.rm))) - n, sat);
            if (sat) c.q = true;
            c.r[i.rd] = u32(r);
            return;
        }
        case Op::Ssat: case Op::Usat: {
            bool carry = false, sat = false;
            const s32 v = s32(i.shift == kAsr ? shiftImm(R(i.rm), kAsr, i.amount, carry) : R(i.rm) << i.amount);
            c.r[i.rd] = op == Op::Ssat ? u32(signedSat(v, i.value, sat)) : unsignedSat(v, i.value, sat);
            if (sat) c.q = true;
            return;
        }
        case Op::Ssat16: case Op::Usat16: {
            bool sat = false;
            const u32 m = R(i.rm);
            u32 lo, hi;
            if (op == Op::Ssat16) lo = u32(signedSat(s16(m), i.value, sat)), hi = u32(signedSat(s16(m >> 16), i.value, sat));
            else lo = unsignedSat(s16(m), i.value, sat), hi = unsignedSat(s16(m >> 16), i.value, sat);
            c.r[i.rd] = (lo & 0xFFFF) | hi << 16;
            if (sat) c.q = true;
            return;
        }

        // Media.
        case Op::Parallel: c.r[i.rd] = parallel(c, i.sub, R(i.rn), R(i.rm)); return;
        case Op::Pkhbt: c.r[i.rd] = (R(i.rn) & 0xFFFF) | (R(i.rm) << i.amount & 0xFFFF0000); return;
        case Op::Pkhtb: c.r[i.rd] = (R(i.rn) & 0xFFFF0000) | (u32(s32(R(i.rm)) >> (i.amount >= 32 ? 31 : i.amount)) & 0xFFFF); return;
        case Op::Sel: {
            const u32 n = R(i.rn), m = R(i.rm);
            u32 r = 0;
            for (int k = 0; k < 4; k++) r |= ((c.ge >> k & 1) ? n : m) & (0xFFu << (8 * k));
            c.r[i.rd] = r;
            return;
        }
        case Op::Rev: c.r[i.rd] = __builtin_bswap32(R(i.rm)); return;
        case Op::Rev16: {
            const u32 m = R(i.rm);
            c.r[i.rd] = (m & 0xFF00FF00) >> 8 | (m & 0x00FF00FF) << 8;
            return;
        }
        case Op::Revsh: c.r[i.rd] = u32(s32(s16(__builtin_bswap16(u16(R(i.rm)))))); return;
        case Op::Clz: {
            const u32 m = R(i.rm);
            c.r[i.rd] = m ? u32(__builtin_clz(m)) : 32;
            return;
        }
        case Op::Sxtb: case Op::Sxtab: c.r[i.rd] = u32(s8(ror(R(i.rm), i.amount))) + (op == Op::Sxtab ? R(i.rn) : 0); return;
        case Op::Sxth: case Op::Sxtah: c.r[i.rd] = u32(s16(ror(R(i.rm), i.amount))) + (op == Op::Sxtah ? R(i.rn) : 0); return;
        case Op::Uxtb: case Op::Uxtab: c.r[i.rd] = u32(u8(ror(R(i.rm), i.amount))) + (op == Op::Uxtab ? R(i.rn) : 0); return;
        case Op::Uxth: case Op::Uxtah: c.r[i.rd] = u32(u16(ror(R(i.rm), i.amount))) + (op == Op::Uxtah ? R(i.rn) : 0); return;
        case Op::Sxtb16: case Op::Sxtab16: case Op::Uxtb16: case Op::Uxtab16: {
            const u32 m = ror(R(i.rm), i.amount);
            const bool sgn = op == Op::Sxtb16 || op == Op::Sxtab16, add = op == Op::Sxtab16 || op == Op::Uxtab16;
            u32 lo = sgn ? u32(s8(m)) : (m & 0xFF), hi = sgn ? u32(s8(m >> 16)) : (m >> 16 & 0xFF);
            if (add) lo += R(i.rn), hi += R(i.rn) >> 16;
            c.r[i.rd] = (lo & 0xFFFF) | hi << 16;
            return;
        }

        // Loads and stores.
        case Op::Ldr: case Op::Str: case Op::Ldrb: case Op::Strb: case Op::Ldrt: case Op::Strt: case Op::Ldrbt: case Op::Strbt:
        case Op::Ldrh: case Op::Strh: case Op::Ldrsb: case Op::Ldrsh: case Op::Ldrd: case Op::Strd: {
            u32 off;
            if (i.imm) off = i.value;
            else {
                bool carry = c.c;
                off = shiftImm(R(i.rm), i.shift, i.amount, carry);
            }
            const u32 b = base(i.rn), target = i.u ? b + off : b - off, a = i.p ? target : b;
            const bool wb = i.w && i.rn != 15;
            switch (op) {
                case Op::Str: case Op::Strt: {
                    const u32 v = R(i.rd);
                    if (wb) c.r[i.rn] = target;
                    st32(a, v);
                    return;
                }
                case Op::Strb: case Op::Strbt: {
                    const u32 v = R(i.rd);
                    if (wb) c.r[i.rn] = target;
                    st8(a, u8(v));
                    return;
                }
                case Op::Strh: {
                    const u32 v = R(i.rd);
                    if (wb) c.r[i.rn] = target;
                    st16(a, u16(v));
                    return;
                }
                case Op::Strd: {
                    const u32 v0 = R(i.rd), v1 = R(i.rd + 1);
                    if (wb) c.r[i.rn] = target;
                    st32(a, v0), st32(a + 4, v1);
                    return;
                }
                case Op::Ldrd: {
                    const u32 v0 = ld32(a), v1 = ld32(a + 4);
                    if (wb) c.r[i.rn] = target;
                    c.r[i.rd] = v0, c.r[i.rd + 1] = v1;
                    return;
                }
                default: break;
            }
            u32 v;
            switch (op) {
                case Op::Ldr: case Op::Ldrt: v = ld32(a); break;
                case Op::Ldrb: case Op::Ldrbt: v = ld8(a); break;
                case Op::Ldrh: v = ld16(a); break;
                case Op::Ldrsb: v = u32(s32(s8(ld8(a)))); break;
                default: v = u32(s32(s16(ld16(a)))); break;
            }
            if (wb) c.r[i.rn] = target;
            if (i.rd == 15) interwork(c, v);
            else c.r[i.rd] = v;
            return;
        }
        case Op::Ldrex: case Op::Ldrexb: case Op::Ldrexh: case Op::Ldrexd: {
            const u32 a = c.r[i.rn];
            c.exclusive = true, c.exclusiveAddr = a;
            if (op == Op::Ldrex) c.r[i.rd] = ld32(a);
            else if (op == Op::Ldrexb) c.r[i.rd] = ld8(a);
            else if (op == Op::Ldrexh) c.r[i.rd] = ld16(a);
            else c.r[i.rd] = ld32(a), c.r[i.rd + 1] = ld32(a + 4);
            return;
        }
        case Op::Strex: case Op::Strexb: case Op::Strexh: case Op::Strexd: {
            const u32 a = c.r[i.rn];
            if (!c.exclusive || c.exclusiveAddr != a) {
                c.r[i.rd] = 1;
                return;
            }
            if (op == Op::Strex) st32(a, c.r[i.rm]);
            else if (op == Op::Strexb) st8(a, u8(c.r[i.rm]));
            else if (op == Op::Strexh) st16(a, u16(c.r[i.rm]));
            else st32(a, c.r[i.rm]), st32(a + 4, c.r[i.rm + 1]);
            c.exclusive = false;
            c.r[i.rd] = 0;
            return;
        }
        case Op::Clrex: c.exclusive = false; return;
        case Op::Swp: case Op::Swpb: {
            const u32 a = c.r[i.rn], v = c.r[i.rm];
            if (op == Op::Swp) {
                c.r[i.rd] = ld32(a);
                st32(a, v);
            } else {
                c.r[i.rd] = ld8(a);
                st8(a, u8(v));
            }
            return;
        }
        case Op::Ldm: case Op::Stm: {
            if (i.userRegs) return fault("ldm/stm with ^ (not usable in a game program)");
            const u32 n = u32(popcount(i.regs)), b = c.r[i.rn];
            if (!n) return;
            u32 a, wbValue;
            switch (i.mode) {
                case 0: a = b - 4 * n + 4, wbValue = b - 4 * n; break;
                case 1: a = b, wbValue = b + 4 * n; break;
                case 2: a = b - 4 * n, wbValue = b - 4 * n; break;
                default: a = b + 4, wbValue = b + 4 * n; break;
            }
            if (op == Op::Stm) {
                for (int r = 0; r < 16; r++)
                    if (i.regs >> r & 1) st32(a, r == 15 ? pcv : c.r[r]), a += 4;
                if (i.w) c.r[i.rn] = wbValue;
                return;
            }
            if (i.w && !(i.regs >> i.rn & 1)) c.r[i.rn] = wbValue;
            for (int r = 0; r < 16; r++) {
                if (!(i.regs >> r & 1)) continue;
                const u32 v = ld32(a);
                a += 4;
                if (r == 15) interwork(c, v);
                else c.r[r] = v;
            }
            return;
        }
        case Op::Pld: return;

        // Branches.
        case Op::B: c.r[15] = i.value; return;
        case Op::Bl:
            c.r[14] = c.thumb ? (addr + i.size) | 1 : addr + 4;
            c.r[15] = i.value;
            return;
        case Op::BlxImm:
            c.r[14] = c.thumb ? (addr + i.size) | 1 : addr + 4;
            c.thumb = !c.thumb;
            c.r[15] = i.value;
            return;
        case Op::Bx: interwork(c, R(i.rm)); return;
        case Op::Blx: {
            const u32 target = R(i.rm);
            c.r[14] = c.thumb ? (addr + i.size) | 1 : addr + 4;
            interwork(c, target);
            return;
        }
        case Op::Svc:
            if (g_env.svc) g_env.svc(c, i.value);
            return;
        case Op::Bkpt: return fault("bkpt (the game's assertion trap)");
        case Op::Udf: case Op::Undefined: return fault("undefined instruction");
        case Op::Bxj: return fault("bxj");

        // System.
        case Op::Mrs: c.r[i.rd] = i.x ? 0 : c.cpsr(); return;
        case Op::Msr: {
            if (i.x) return;  // spsr does not exist in user mode
            const u32 v = i.imm ? i.value : R(i.rm);
            if (i.sub & 8) c.setFlags(v), c.q = v >> 27 & 1;
            if (i.sub & 4) c.ge = u8(v >> 16 & 15);
            return;
        }
        case Op::Nop: case Op::Yield: case Op::Wfe: case Op::Wfi: case Op::Sev: return;
        case Op::Cps: case Op::Setend: case Op::Srs: case Op::Rfe: return fault("privileged instruction");
        case Op::Mrc:
            if (i.cp == 15 && i.rn == 13 && i.rm == 0 && i.opc2 == 3) {
                c.r[i.rd] = c.tls;
                return;
            }
            if (i.cp == 15 && i.rn == 0 && i.rm == 0 && i.opc2 == 5) {
                c.r[i.rd] = 0;  // CPU id: the application core
                return;
            }
            return fault("mrc from an unknown coprocessor register");
        case Op::Mcr:
            if (i.cp == 15 && i.rn == 7) return;  // cache maintenance and barriers
            return fault("mcr to an unknown coprocessor register");
        case Op::Mrrc: case Op::Mcrr: case Op::Cdp: case Op::Ldc: case Op::Stc: return fault("coprocessor instruction");

        // VFP.
        case Op::Vmla: case Op::Vmls: case Op::Vnmla: case Op::Vnmls: case Op::Vmul: case Op::Vnmul: case Op::Vadd:
        case Op::Vsub: case Op::Vdiv: case Op::Vmov: case Op::Vabs: case Op::Vneg: case Op::Vsqrt: case Op::Vcmp:
        case Op::Vcmpe: case Op::VcvtFF: case Op::VcvtFI: case Op::VcvtIF:
            vfp(c, i);
            return;
        case Op::VmovCoreSingle:
            if (i.load) c.r[i.rd] = c.s[i.rn];
            else c.s[i.rn] = R(i.rd);
            return;
        case Op::VmovCoreScalar:
            if (i.load) c.r[i.rd] = c.s[i.rn * 2 + i.x];
            else c.s[i.rn * 2 + i.x] = R(i.rd);
            return;
        case Op::VmovCore2Single: case Op::VmovCore2Double: {
            const int s = op == Op::VmovCore2Double ? i.rm * 2 : i.rm;
            if (i.load) c.r[i.rd] = c.s[s], c.r[i.rn] = c.s[s + 1];
            else c.s[s] = R(i.rd), c.s[s + 1] = R(i.rn);
            return;
        }
        case Op::Vmrs:
            if (i.rn == 1) {
                if (i.rd == 15) c.setFlags(c.fpscr);
                else c.r[i.rd] = c.fpscr;
            } else if (i.rn == 0) {
                c.r[i.rd] = 0x410120B4;  // FPSID of the ARM11 MPCore VFP
            } else if (i.rn == 8) {
                c.r[i.rd] = 0x40000000;  // FPEXC: enabled
            }
            return;
        case Op::Vmsr:
            if (i.rn == 1) c.fpscr = R(i.rd);
            return;
        case Op::Vldr: case Op::Vstr: {
            const u32 b = base(i.rn) & (i.rn == 15 ? ~3u : ~0u), a = i.u ? b + i.value : b - i.value;
            const int s = i.dbl ? i.rd * 2 : i.rd, words = i.dbl ? 2 : 1;
            for (int k = 0; k < words; k++) {
                if (op == Op::Vldr) c.s[s + k] = ld32(a + 4 * k);
                else st32(a + 4 * k, c.s[s + k]);
            }
            return;
        }
        case Op::Vldm: case Op::Vstm: {
            const u32 b = c.r[i.rn];
            u32 a = i.mode == 1 ? b : b - i.value * 4;
            const int s = i.dbl ? i.rd * 2 : i.rd, words = i.dbl ? i.regs * 2 : i.regs;
            for (int k = 0; k < words && s + k < 32; k++, a += 4) {
                if (op == Op::Vldm) c.s[s + k] = ld32(a);
                else st32(a, c.s[s + k]);
            }
            if (i.w) c.r[i.rn] = i.mode == 1 ? b + i.value * 4 : b - i.value * 4;
            return;
        }
        default: return fault("instruction the interpreter does not know");
    }
}

bool step(Cpu& c) {
    const u32 pc = c.r[15];
    Instr i;
    if (c.thumb) i = decodeThumb(ld16(pc), ld16(pc + 2), pc);
    else i = decodeArm(ld32(pc), pc);
    c.r[15] = pc + i.size;
    execute(c, i, pc);
    return (i.op == Op::Bl || i.op == Op::BlxImm || i.op == Op::Blx) && conditionPassed(c, i.cond);
}

}  // namespace arm
