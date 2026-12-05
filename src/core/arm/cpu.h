// The state of one ARM11 core as the game sees it: registers, flags, the VFP registers and the thread's TLS
// pointer. Each game thread has its own copy; the interpreter and the recompiled code both work on it.
#pragma once

#include <cstring>

#include "common.h"

namespace arm {

struct Cpu {
    u32 r[16] = {};
    bool n = false, z = false, c = false, v = false, q = false;
    u8 ge = 0;            // GE[3:0] from the parallel add/subtract instructions
    bool thumb = false;
    u32 s[32] = {};       // VFP: S0..S31; D<n> is S<2n> (low word) and S<2n+1>
    u32 fpscr = 0;
    u32 tls = 0;          // What mrc p15, 0, rX, c13, c0, 3 reads.
    bool exclusive = false;
    u32 exclusiveAddr = 0;

    float f(int i) const {
        float x;
        memcpy(&x, &s[i], 4);
        return x;
    }
    void setF(int i, float x) { memcpy(&s[i], &x, 4); }
    double d(int i) const {
        double x;
        memcpy(&x, &s[i * 2], 8);
        return x;
    }
    void setD(int i, double x) { memcpy(&s[i * 2], &x, 8); }

    u32 cpsr() const {
        return u32(n) << 31 | u32(z) << 30 | u32(c) << 29 | u32(v) << 28 | u32(q) << 27 | u32(ge) << 16 | u32(thumb) << 5 | 0x10;
    }
    void setFlags(u32 value) {
        n = value >> 31 & 1, z = value >> 30 & 1, c = value >> 29 & 1, v = value >> 28 & 1;
    }
};

}  // namespace arm
