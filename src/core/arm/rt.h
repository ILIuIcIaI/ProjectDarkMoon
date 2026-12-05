// Helpers the recompiled code and the interpreter share, so both compute every flag and shift the same way.
#pragma once

#include <cmath>

#include "core/arm/cpu.h"
#include "core/arm/engine.h"
#include "core/arm/interpreter.h"
#include "core/memory.h"

namespace rt {

using arm::Cpu;

inline u32 ld32(u32 a) {
    u32 v;
    memcpy(&v, memory::g_base + a, 4);
    return v;
}
inline u32 ld16(u32 a) {
    u16 v;
    memcpy(&v, memory::g_base + a, 2);
    return v;
}
inline u32 ld8(u32 a) { return memory::g_base[a]; }
inline u32 lds16(u32 a) { return u32(s32(s16(ld16(a)))); }
inline u32 lds8(u32 a) { return u32(s32(s8(ld8(a)))); }
inline void st32(u32 a, u32 v) { memcpy(memory::g_base + a, &v, 4); }
inline void st16(u32 a, u32 v) {
    const u16 h = u16(v);
    memcpy(memory::g_base + a, &h, 2);
}
inline void st8(u32 a, u32 v) { memory::g_base[a] = u8(v); }

inline u32 ror(u32 v, u32 n) {
    n &= 31;
    return n ? (v >> n | v << (32 - n)) : v;
}
// Shifts by a register amount (0..255).
inline u32 lslR(u32 v, u32 n) { return n >= 32 ? 0 : v << n; }
inline u32 lsrR(u32 v, u32 n) { return n >= 32 ? 0 : v >> n; }
inline u32 asrR(u32 v, u32 n) { return u32(s32(v) >> (n >= 32 ? 31 : n)); }
inline u32 rorR(u32 v, u32 n) { return ror(v, n); }

// Shifter with carry out. type: 0 lsl, 1 lsr, 2 asr, 3 ror, 4 rrx; amt as the decoder normalizes it.
inline u32 shiftImmC(u32 v, u32 type, u32 amt, bool& carry) {
    switch (type) {
        case 0:
            if (amt == 0) return v;
            carry = v >> (32 - amt) & 1;
            return v << amt;
        case 1:
            if (amt >= 32) {
                carry = v >> 31;
                return 0;
            }
            carry = v >> (amt - 1) & 1;
            return v >> amt;
        case 2:
            if (amt >= 32) {
                carry = v >> 31;
                return u32(s32(v) >> 31);
            }
            carry = v >> (amt - 1) & 1;
            return u32(s32(v) >> amt);
        case 3:
            carry = v >> (amt - 1) & 1;
            return ror(v, amt);
        default: {
            const bool in = carry;
            carry = v & 1;
            return u32(in) << 31 | v >> 1;
        }
    }
}
inline u32 shiftRegC(u32 v, u32 type, u32 amt, bool& carry) {
    if (amt == 0) return v;
    switch (type) {
        case 0:
            if (amt < 32) {
                carry = v >> (32 - amt) & 1;
                return v << amt;
            }
            carry = amt == 32 ? (v & 1) : 0;
            return 0;
        case 1:
            if (amt < 32) {
                carry = v >> (amt - 1) & 1;
                return v >> amt;
            }
            carry = amt == 32 ? v >> 31 : 0;
            return 0;
        case 2:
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

inline void nz(Cpu& c, u32 r) {
    c.n = r >> 31;
    c.z = r == 0;
}
// a + b + carry with all four flags.
inline u32 adds(Cpu& c, u32 a, u32 b, bool cin) {
    const u64 r = u64(a) + b + cin;
    const u32 res = u32(r);
    c.n = res >> 31;
    c.z = res == 0;
    c.c = r >> 32;
    c.v = ((~(a ^ b)) & (a ^ res)) >> 31;
    return res;
}

// bx and loads into the pc: bit 0 chooses Thumb.
inline void interwork(Cpu& c, u32 v) {
    c.thumb = v & 1;
    c.r[15] = c.thumb ? v & ~1u : v & ~3u;
}

// The code jumped to r15, which is neither a label of the current function nor its return address. A jump to
// the start of another function is a tail call: run it (it returns to our caller). Anything else is code the
// caller knows better (a switch helper returning into a case, say): return and let it carry on from there.
inline void jumpOut(Cpu& c, u32 ret) {
    for (;;) {
        const u32 k = arm::pcKey(c);
        if (k == ret) return;
        arm::Fn f = arm::lookup(k);
        if (!f) return;
        f(c);
    }
}

// A direct call from compiled code. While the function table is limited (for finding a wrongly compiled
// function) it goes through the engine, which interprets what is excluded.
inline void callf(Cpu& c, u32 key, arm::Fn f) {
    if (arm::g_limited) {
        arm::call(c, key);
        return;
    }
    f(c);
}

inline void vcmp(Cpu& c, double a, double b) {
    u32 nzcv;
    if (std::isnan(a) || std::isnan(b)) nzcv = 0x3;
    else if (a == b) nzcv = 0x6;
    else if (a < b) nzcv = 0x8;
    else nzcv = 0x2;
    c.fpscr = (c.fpscr & 0x0FFFFFFF) | nzcv << 28;
}
inline u32 toInt(double x, bool sgn, bool roundZero) {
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

}  // namespace rt
