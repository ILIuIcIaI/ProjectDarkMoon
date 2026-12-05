#include "core/arm/decoder.h"

namespace arm {
namespace {

constexpr u32 bits(u32 w, int hi, int lo) { return (w >> lo) & ((1u << (hi - lo + 1)) - 1); }
constexpr bool bit(u32 w, int n) { return (w >> n) & 1; }
constexpr s32 sext(u32 v, int n) { return s32(v << (32 - n)) >> (32 - n); }

// The shifter operand of data processing and of register-offset loads and stores.
void shifterReg(Instr& i, u32 w) {
    i.rm = bits(w, 3, 0);
    i.shift = bits(w, 6, 5);
    if (bit(w, 4)) {
        i.regShift = true;
        i.rs = bits(w, 11, 8);
    } else {
        i.amount = bits(w, 11, 7);
        if (i.shift == kRor && i.amount == 0) i.shift = kRrx;
        else if ((i.shift == kLsr || i.shift == kAsr) && i.amount == 0) i.amount = 32;
    }
}

Instr undefined(Instr i) {
    i.op = Op::Undefined;
    return i;
}

// VFP register numbers: single = 4 bits and a low bit, double = a high bit and 4 bits.
u8 vreg(u32 w, int hi4, int extra, bool dbl) {
    const u32 v = bits(w, hi4 + 3, hi4), e = bit(w, extra);
    return u8(dbl ? (e << 4 | v) : (v << 1 | e));
}

// VFPv2 has only 16 double registers (D16..D31 came with VFPv3), so the high bit of a double register is 0.
bool highDouble(u8 r, bool dbl) { return dbl && r >= 16; }

Instr vfpData(Instr i, u32 w) {
    i.dbl = bit(w, 8);
    const u32 opc1 = bits(w, 23, 20) & 0xB, op6 = bit(w, 6);
    i.rd = vreg(w, 12, 22, i.dbl);
    i.rn = vreg(w, 16, 7, i.dbl);
    i.rm = vreg(w, 0, 5, i.dbl);
    if (opc1 != 0xB && (highDouble(i.rd, i.dbl) || highDouble(i.rn, i.dbl) || highDouble(i.rm, i.dbl))) return undefined(i);
    switch (opc1) {
        case 0x0: i.op = op6 ? Op::Vmls : Op::Vmla; return i;
        case 0x1: i.op = op6 ? Op::Vnmla : Op::Vnmls; return i;
        case 0x2: i.op = op6 ? Op::Vnmul : Op::Vmul; return i;
        case 0x3: i.op = op6 ? Op::Vsub : Op::Vadd; return i;
        case 0x8:
            if (op6) return undefined(i);
            i.op = Op::Vdiv;
            return i;
        case 0xB: break;
        default: return undefined(i);
    }
    if (!op6) return undefined(i);  // vmov immediate is VFPv3
    const u32 opc2 = bits(w, 19, 16), op7 = bit(w, 7);
    // (vcvt from an integer reads a single register; to an integer or the other precision writes one.)
    if ((opc2 != 8 && highDouble(i.rm, i.dbl)) || (opc2 != 7 && opc2 != 0xC && opc2 != 0xD && highDouble(i.rd, i.dbl))) return undefined(i);
    switch (opc2) {
        case 0x0: i.op = op7 ? Op::Vabs : Op::Vmov; return i;
        case 0x1: i.op = op7 ? Op::Vsqrt : Op::Vneg; return i;
        case 0x4:
        case 0x5:
            i.op = op7 ? Op::Vcmpe : Op::Vcmp;
            i.zero = opc2 == 5;
            if (i.zero && bits(w, 5, 0) != 0) return undefined(i);
            return i;
        case 0x7:
            if (!op7) return undefined(i);
            i.op = Op::VcvtFF;
            i.rd = vreg(w, 12, 22, !i.dbl);  // the destination has the other precision
            if (highDouble(i.rd, !i.dbl)) return undefined(i);
            return i;
        case 0x8:
            i.op = Op::VcvtFI;
            i.sgn = op7;
            i.rm = vreg(w, 0, 5, false);  // the integer is in a single register
            if (highDouble(i.rd, i.dbl)) return undefined(i);
            return i;
        case 0xC:
        case 0xD:
            i.op = Op::VcvtIF;
            i.sgn = opc2 == 0xD;
            i.rz = op7;
            i.rd = vreg(w, 12, 22, false);
            return i;
        default: return undefined(i);
    }
}

// Coprocessor space: bits 27..25 = 110 or 111 (but not svc).
Instr coprocessor(Instr i, u32 w) {
    i.cp = bits(w, 11, 8);
    const bool vfp = (i.cp & 0xE) == 0xA;
    if (bits(w, 27, 25) == 6) {
        if (bits(w, 24, 21) == 2) {  // two core registers
            i.load = bit(w, 20);
            i.rd = bits(w, 15, 12);
            i.rn = bits(w, 19, 16);
            if (vfp) {
                if ((bits(w, 7, 4) & 0xD) != 1) return undefined(i);
                i.dbl = i.cp == 11;
                i.op = i.dbl ? Op::VmovCore2Double : Op::VmovCore2Single;
                i.rm = vreg(w, 0, 5, i.dbl);
                if (highDouble(i.rm, i.dbl)) return undefined(i);
                return i;
            }
            i.op = i.load ? Op::Mrrc : Op::Mcrr;
            i.opc1 = bits(w, 7, 4);
            i.rm = bits(w, 3, 0);
            return i;
        }
        i.p = bit(w, 24), i.u = bit(w, 23), i.w = bit(w, 21), i.load = bit(w, 20);
        i.rn = bits(w, 19, 16);
        i.value = bits(w, 7, 0) * 4;
        if (!i.p && !i.u && !i.w) return undefined(i);
        if (vfp) {
            i.dbl = i.cp == 11;
            i.rd = vreg(w, 12, 22, i.dbl);
            if (highDouble(i.rd, i.dbl)) return undefined(i);
            if (i.p && !i.w) {
                i.op = i.load ? Op::Vldr : Op::Vstr;
                return i;
            }
            if (i.p == i.u) return undefined(i);  // db needs writeback; ia/db only
            i.op = i.load ? Op::Vldm : Op::Vstm;
            i.mode = i.p ? 2 : 1;
            i.value = bits(w, 7, 0);  // number of words
            i.regs = u16(i.dbl ? i.value / 2 : i.value);
            return i;
        }
        i.op = i.load ? Op::Ldc : Op::Stc;
        i.x = bit(w, 22);  // long
        i.rd = bits(w, 15, 12);
        i.value = bits(w, 7, 0);
        return i;
    }
    // 1110: data processing or register transfers.
    if (vfp) {
        if (!bit(w, 4)) return vfpData(i, w);
        i.load = bit(w, 20);
        i.rd = bits(w, 15, 12);
        const u32 opc = bits(w, 23, 21);
        if (i.cp == 10) {
            if (opc == 0 && bits(w, 6, 5) == 0 && bits(w, 3, 0) == 0) {
                i.op = Op::VmovCoreSingle;
                i.rn = vreg(w, 16, 7, false);
                return i;
            }
            if (opc == 7 && bits(w, 7, 0) == 0x10) {
                i.op = i.load ? Op::Vmrs : Op::Vmsr;
                i.rn = bits(w, 19, 16);  // system register
                return i;
            }
            return undefined(i);
        }
        if ((opc & 6) == 0 && bits(w, 6, 5) == 0 && bits(w, 3, 0) == 0) {  // vmov.32 between core and dn[x]
            i.op = Op::VmovCoreScalar;
            i.rn = vreg(w, 16, 7, true);
            if (highDouble(i.rn, true)) return undefined(i);
            i.x = bit(w, 21);
            return i;
        }
        return undefined(i);
    }
    i.opc1 = bits(w, 23, 21);
    i.opc2 = bits(w, 7, 5);
    i.rd = bits(w, 15, 12);
    i.rn = bits(w, 19, 16);
    i.rm = bits(w, 3, 0);
    if (!bit(w, 4)) {
        i.op = Op::Cdp;
        i.opc1 = bits(w, 23, 20);
        return i;
    }
    i.op = bit(w, 20) ? Op::Mrc : Op::Mcr;
    return i;
}

Instr unconditional(Instr i, u32 w, u32 address) {
    if (bits(w, 27, 25) == 5) {  // blx imm
        i.op = Op::BlxImm;
        i.value = u32(address + 8 + (sext(bits(w, 23, 0), 24) << 2) + (bit(w, 24) << 1));
        return i;
    }
    if ((w & 0x0D70F000) == 0x0550F000) {
        i.op = Op::Pld;
        i.rn = bits(w, 19, 16);
        i.u = bit(w, 23);
        i.imm = !bit(w, 25);
        if (i.imm) i.value = bits(w, 11, 0);
        else {
            shifterReg(i, w);
            if (i.regShift) return undefined(i);
        }
        return i;
    }
    if (w == 0xF57FF01F) {
        i.op = Op::Clrex;
        return i;
    }
    if ((w & 0xFFF1FE20) == 0xF1000000) {
        i.op = Op::Cps;
        i.sub = bits(w, 19, 18);  // imod
        i.x = bits(w, 8, 6);      // a i f
        i.y = bit(w, 17);         // mode given
        i.value = bits(w, 4, 0);
        return i;
    }
    if ((w & 0xFFFFFDFF) == 0xF1010000) {
        i.op = Op::Setend;
        i.x = bit(w, 9);
        return i;
    }
    if ((w & 0xFE5FFFE0) == 0xF84D0500) {
        i.op = Op::Srs;
        i.mode = bits(w, 24, 23);
        i.w = bit(w, 21);
        i.value = bits(w, 4, 0);
        return i;
    }
    if ((w & 0xFE50FFFF) == 0xF8100A00) {
        i.op = Op::Rfe;
        i.mode = bits(w, 24, 23);
        i.w = bit(w, 21);
        i.rn = bits(w, 19, 16);
        return i;
    }
    return undefined(i);
}

Instr media(Instr i, u32 w) {
    i.rd = bits(w, 15, 12);
    i.rn = bits(w, 19, 16);
    i.rm = bits(w, 3, 0);
    i.rs = bits(w, 11, 8);
    const u32 op1 = bits(w, 24, 20), op2 = bits(w, 7, 5);
    if ((op1 & 0x18) == 0x00) {  // parallel add/subtract
        const u32 prefix = op1 & 7;
        if (prefix == 0 || prefix == 4 || op2 == 5 || op2 == 6 || bits(w, 11, 8) != 0xF) return undefined(i);
        i.op = Op::Parallel;
        i.sub = u8(prefix * 8 + op2);
        return i;
    }
    if ((op1 & 0x18) == 0x08) {
        if (op1 == 0x08 && (op2 & 1) == 0) {
            i.op = bit(w, 6) ? Op::Pkhtb : Op::Pkhbt;
            i.amount = bits(w, 11, 7);
            if (i.op == Op::Pkhtb && i.amount == 0) i.amount = 32;
            return i;
        }
        if ((op1 & 0x1A) == 0x0A && (op2 & 1) == 0) {  // ssat / usat
            i.op = bit(w, 22) ? Op::Usat : Op::Ssat;
            i.value = bits(w, 20, 16) + (i.op == Op::Ssat);
            i.shift = bit(w, 6) ? kAsr : kLsl;
            i.amount = bits(w, 11, 7);
            if (i.shift == kAsr && i.amount == 0) i.amount = 32;
            return i;
        }
        if ((op1 == 0x0A || op1 == 0x0E) && op2 == 1 && bits(w, 11, 8) == 0xF) {
            i.op = op1 == 0x0E ? Op::Usat16 : Op::Ssat16;
            i.value = bits(w, 19, 16) + (i.op == Op::Ssat16);
            return i;
        }
        if (op1 == 0x08 && op2 == 5 && bits(w, 11, 8) == 0xF) {
            i.op = Op::Sel;
            return i;
        }
        if (op2 == 3 && bits(w, 9, 8) == 0) {  // extends, with rotation in bits 11..10
            static const Op kWith[8] = {Op::Sxtab16, Op::Undefined, Op::Sxtab, Op::Sxtah, Op::Uxtab16, Op::Undefined, Op::Uxtab, Op::Uxtah};
            static const Op kWithout[8] = {Op::Sxtb16, Op::Undefined, Op::Sxtb, Op::Sxth, Op::Uxtb16, Op::Undefined, Op::Uxtb, Op::Uxth};
            i.op = i.rn == 15 ? kWithout[op1 & 7] : kWith[op1 & 7];
            i.amount = u8(bits(w, 11, 10) * 8);
            return i;
        }
        if (bits(w, 19, 16) == 0xF && bits(w, 11, 8) == 0xF) {
            if (op1 == 0x0B && op2 == 1) i.op = Op::Rev;
            else if (op1 == 0x0B && op2 == 5) i.op = Op::Rev16;
            else if (op1 == 0x0F && op2 == 5) i.op = Op::Revsh;
            else return undefined(i);
            return i;
        }
        return undefined(i);
    }
    if ((op1 & 0x18) == 0x10) {  // signed multiplies; here rd is bits 19..16 and the accumulator bits 15..12
        i.rd = bits(w, 19, 16);
        i.rn = bits(w, 3, 0);
        i.rm = bits(w, 11, 8);
        i.rs = bits(w, 15, 12);
        i.x = bit(w, 5);
        const bool acc = i.rs != 15;
        switch (op1) {
            case 0x10:
                if (op2 >> 1 == 0) i.op = acc ? Op::Smlad : Op::Smuad;
                else if (op2 >> 1 == 1) i.op = acc ? Op::Smlsd : Op::Smusd;
                else return undefined(i);
                return i;
            case 0x14:  // long: rdLo = 15..12, rdHi = 19..16
                if (op2 >> 1 > 1) return undefined(i);
                i.op = op2 >> 1 ? Op::Smlsld : Op::Smlald;
                return i;
            case 0x15:
                if (op2 >> 1 == 0) i.op = acc ? Op::Smmla : Op::Smmul;
                else if (op2 >> 1 == 3) i.op = Op::Smmls;
                else return undefined(i);
                return i;
            case 0x18:
                if (op2 != 0) return undefined(i);
                i.op = acc ? Op::Usada8 : Op::Usad8;
                return i;
            default: return undefined(i);
        }
    }
    return undefined(i);
}

// Bits 27..25 = 000: data processing with a register operand, multiplies, extra loads and stores, misc.
Instr group0(Instr i, u32 w) {
    const u32 op = bits(w, 24, 21);
    const bool s = bit(w, 20);
    if ((w & 0x90) == 0x90) {  // multiplies, swap, exclusive, extra loads and stores
        const u32 sh = bits(w, 6, 5);
        if (sh == 0) {
            if (!bit(w, 24)) {  // multiplies
                static const Op kMul[8] = {Op::Mul, Op::Mla, Op::Umaal, Op::Undefined, Op::Umull, Op::Umlal, Op::Smull, Op::Smlal};
                i.op = kMul[bits(w, 23, 21)];
                i.s = s;
                if (i.op == Op::Umaal && s) return undefined(i);
                i.rm = bits(w, 11, 8);
                i.rn = bits(w, 3, 0);
                if (i.op == Op::Mul || i.op == Op::Mla) {
                    i.rd = bits(w, 19, 16);
                    i.rs = bits(w, 15, 12);
                } else {
                    i.rd = bits(w, 15, 12);  // lo
                    i.rs = bits(w, 19, 16);  // hi
                }
                return i;
            }
            i.rn = bits(w, 19, 16);
            i.rd = bits(w, 15, 12);
            i.rm = bits(w, 3, 0);
            if ((w & 0x0FB00FF0) == 0x01000090) {
                i.op = bit(w, 22) ? Op::Swpb : Op::Swp;
                return i;
            }
            if ((w & 0x0F800FF0) == 0x01800F90 || (w & 0x0F900FFF) == 0x01900F9F) {
                static const Op kEx[8] = {Op::Strex, Op::Ldrex, Op::Strexd, Op::Ldrexd, Op::Strexb, Op::Ldrexb, Op::Strexh, Op::Ldrexh};
                i.op = kEx[bits(w, 22, 20)];
                return i;
            }
            return undefined(i);
        }
        // Extra loads and stores.
        i.p = bit(w, 24), i.u = bit(w, 23), i.w = bit(w, 21);
        if (!i.p && i.w) return undefined(i);  // the T forms are ARMv6T2
        i.w = i.w || !i.p;
        i.rn = bits(w, 19, 16);
        i.rd = bits(w, 15, 12);
        i.imm = bit(w, 22);
        if (i.imm) i.value = bits(w, 11, 8) << 4 | bits(w, 3, 0);
        else {
            if (bits(w, 11, 8)) return undefined(i);
            i.rm = bits(w, 3, 0);
        }
        if (s) i.op = sh == 1 ? Op::Ldrh : sh == 2 ? Op::Ldrsb : Op::Ldrsh;
        else i.op = sh == 1 ? Op::Strh : sh == 2 ? Op::Ldrd : Op::Strd;
        if ((i.op == Op::Ldrd || i.op == Op::Strd) && (i.rd & 1)) return undefined(i);
        return i;
    }
    if ((op & 0xC) == 0x8 && !s) {  // misc instructions in the compare opcodes without S
        if (bit(w, 7) && !bit(w, 4)) {  // signed halfword multiplies
            i.rd = bits(w, 19, 16);
            i.rs = bits(w, 15, 12);
            i.rm = bits(w, 11, 8);
            i.rn = bits(w, 3, 0);
            i.x = bit(w, 5), i.y = bit(w, 6);
            switch (op) {
                case 0x8: i.op = Op::Smlaxy; break;
                case 0x9: i.op = i.x ? Op::Smulwy : Op::Smlawy; break;
                case 0xA: i.op = Op::Smlalxy; i.rd = bits(w, 15, 12); i.rs = bits(w, 19, 16); break;
                case 0xB: i.op = Op::Smulxy; break;
            }
            return i;
        }
        if (bits(w, 7, 4) == 0) {
            if ((w & 0x0FBF0FFF) == 0x010F0000) {
                i.op = Op::Mrs;
                i.rd = bits(w, 15, 12);
                i.x = bit(w, 22);  // spsr
                return i;
            }
            if ((w & 0x0FB0FFF0) == 0x0120F000) {
                i.op = Op::Msr;
                i.x = bit(w, 22);
                i.sub = bits(w, 19, 16);  // field mask
                i.rm = bits(w, 3, 0);
                return i;
            }
            return undefined(i);
        }
        if (bit(w, 7)) return undefined(i);
        i.rm = bits(w, 3, 0);
        if ((w & 0x0FFFFFF0) == 0x012FFF10) i.op = Op::Bx;
        else if ((w & 0x0FFFFFF0) == 0x012FFF20) i.op = Op::Bxj;
        else if ((w & 0x0FFFFFF0) == 0x012FFF30) i.op = Op::Blx;
        else if ((w & 0x0FFF0FF0) == 0x016F0F10) {
            i.op = Op::Clz;
            i.rd = bits(w, 15, 12);
        } else if ((w & 0x0F900FF0) == 0x01000050) {
            static const Op kQ[4] = {Op::Qadd, Op::Qsub, Op::Qdadd, Op::Qdsub};
            i.op = kQ[bits(w, 22, 21)];
            i.rd = bits(w, 15, 12);
            i.rn = bits(w, 19, 16);
        } else if ((w & 0x0FF000F0) == 0x01200070) {
            // The game uses bkpt with a condition as an assertion trap (cmp r0, #0; bkpteq). The manual calls a
            // condition other than always unpredictable and LLVM does not accept it, but the code relies on it.
            i.op = Op::Bkpt;
            i.value = bits(w, 19, 8) << 4 | bits(w, 3, 0);
        } else {
            return undefined(i);
        }
        return i;
    }
    i.op = Op(u8(Op::And) + op);
    i.s = s;
    i.rn = bits(w, 19, 16);
    i.rd = bits(w, 15, 12);
    shifterReg(i, w);
    return i;
}

}  // namespace

Instr decodeArm(u32 w, u32 address) {
    Instr i;
    i.cond = u8(w >> 28);
    if (i.cond == 15) return unconditional(i, w, address);
    switch (bits(w, 27, 25)) {
        case 0: return group0(i, w);
        case 1: {
            const u32 op = bits(w, 24, 21);
            if ((op & 0xC) == 0x8 && !bit(w, 20)) {
                if ((w & 0x0FB0F000) != 0x0320F000) return undefined(i);  // movw/movt are ARMv6T2
                if (bits(w, 19, 16) == 0 && !bit(w, 22)) {  // hints
                    static const Op kHint[5] = {Op::Nop, Op::Yield, Op::Wfe, Op::Wfi, Op::Sev};
                    if (bits(w, 7, 0) > 4) return undefined(i);
                    i.op = kHint[bits(w, 7, 0)];
                    return i;
                }
                i.op = Op::Msr;
                i.imm = true;
                i.x = bit(w, 22);
                i.sub = bits(w, 19, 16);
                const u32 rot = bits(w, 11, 8) * 2, v = bits(w, 7, 0);
                i.value = rot ? (v >> rot | v << (32 - rot)) : v;
                return i;
            }
            i.op = Op(u8(Op::And) + op);
            i.s = bit(w, 20);
            i.rn = bits(w, 19, 16);
            i.rd = bits(w, 15, 12);
            i.imm = true;
            const u32 rot = bits(w, 11, 8) * 2, v = bits(w, 7, 0);
            i.value = rot ? (v >> rot | v << (32 - rot)) : v;
            i.amount = u8(rot);  // kept so a printer can show the encoding LLVM shows
            return i;
        }
        case 2:
        case 3: {
            if (bits(w, 27, 25) == 3 && bit(w, 4)) {
                if ((w & 0x0FF000F0) == 0x07F000F0) {
                    i.op = Op::Udf;
                    i.value = bits(w, 19, 8) << 4 | bits(w, 3, 0);
                    return i;
                }
                return media(i, w);
            }
            i.p = bit(w, 24), i.u = bit(w, 23), i.w = bit(w, 21);
            const bool byte = bit(w, 22), load = bit(w, 20), t = !i.p && i.w;
            i.rn = bits(w, 19, 16);
            i.rd = bits(w, 15, 12);
            i.imm = bits(w, 27, 25) == 2;
            if (i.imm) i.value = bits(w, 11, 0);
            else shifterReg(i, w);
            i.w = i.w || !i.p;  // post-indexing always writes back
            if (t) i.op = load ? (byte ? Op::Ldrbt : Op::Ldrt) : (byte ? Op::Strbt : Op::Strt);
            else i.op = load ? (byte ? Op::Ldrb : Op::Ldr) : (byte ? Op::Strb : Op::Str);
            return i;
        }
        case 4:
            i.op = bit(w, 20) ? Op::Ldm : Op::Stm;
            i.mode = bits(w, 24, 23);
            i.p = bit(w, 24), i.u = bit(w, 23), i.w = bit(w, 21);
            i.userRegs = bit(w, 22);
            i.rn = bits(w, 19, 16);
            i.regs = u16(w);
            return i;
        case 5:
            i.op = bit(w, 24) ? Op::Bl : Op::B;
            i.value = u32(address + 8 + (sext(bits(w, 23, 0), 24) << 2));
            return i;
        default:
            if (bits(w, 27, 24) == 15) {
                i.op = Op::Svc;
                i.value = bits(w, 23, 0);
                return i;
            }
            return coprocessor(i, w);
    }
}

Instr decodeThumb(u16 h, u16 h2, u32 address) {
    Instr i;
    i.thumb = true;
    i.size = 2;
    const u32 pc = address + 4;
    auto lo3 = [&](int at) { return u8(bits(h, at + 2, at)); };
    switch (h >> 11) {
        case 0x00: case 0x01: case 0x02: {  // shift by immediate
            i.s = true;
            i.rd = lo3(0);
            i.rm = lo3(3);
            i.shift = h >> 11;
            i.amount = bits(h, 10, 6);
            if (i.shift != kLsl && i.amount == 0) i.amount = 32;
            i.op = Op::Mov;
            return i;
        }
        case 0x03: {
            i.s = true;
            i.rd = lo3(0);
            i.rn = lo3(3);
            i.op = bit(h, 9) ? Op::Sub : Op::Add;
            i.imm = bit(h, 10);
            if (i.imm) i.value = lo3(6);
            else i.rm = lo3(6);
            return i;
        }
        case 0x04: case 0x05: case 0x06: case 0x07: {
            static const Op kOp[4] = {Op::Mov, Op::Cmp, Op::Add, Op::Sub};
            i.op = kOp[bits(h, 12, 11)];
            i.s = true;
            i.rd = i.rn = lo3(8);
            i.imm = true;
            i.value = bits(h, 7, 0);
            return i;
        }
        case 0x08:
            if (!bit(h, 10)) {  // ALU operations
                static const Op kOp[16] = {Op::And, Op::Eor, Op::Mov, Op::Mov, Op::Mov, Op::Adc, Op::Sbc, Op::Mov,
                                           Op::Tst, Op::Rsb, Op::Cmp, Op::Cmn, Op::Orr, Op::Mul, Op::Bic, Op::Mvn};
                static const u8 kShift[16] = {0, 0, kLsl, kLsr, kAsr, 0, 0, kRor};
                const u32 op = bits(h, 9, 6);
                i.op = kOp[op];
                i.s = true;
                i.rd = i.rn = lo3(0);
                i.rm = lo3(3);
                if ((op >= 2 && op <= 4) || op == 7) {  // shift by register: rd = rd shift rs
                    i.regShift = true;
                    i.rs = lo3(3);
                    i.rm = lo3(0);
                    i.shift = kShift[op];
                } else if (op == 9) {  // neg: rsb rd, rm, #0
                    i.rn = lo3(3);
                    i.imm = true;
                    i.value = 0;
                } else if (op == 13) {  // mul: rd = rm * rd
                    i.rs = 0;
                    i.rn = lo3(0);
                    i.rm = lo3(3);
                }
                return i;
            }
            {
                const u32 op = bits(h, 9, 8);
                const u8 rd = u8(bit(h, 7) << 3 | lo3(0)), rm = u8(bits(h, 6, 3));
                if (op == 3) {
                    if (bits(h, 2, 0)) return undefined(i);
                    i.op = bit(h, 7) ? Op::Blx : Op::Bx;
                    i.rm = rm;
                    return i;
                }
                i.op = op == 0 ? Op::Add : op == 1 ? Op::Cmp : Op::Mov;
                i.rd = i.rn = rd;
                i.rm = rm;
                i.s = op == 1;
                return i;
            }
        case 0x09:
            i.op = Op::Ldr;
            i.rd = lo3(8);
            i.rn = 15;
            i.imm = true;
            i.value = bits(h, 7, 0) * 4;
            return i;
        case 0x0A: case 0x0B: {
            static const Op kOp[8] = {Op::Str, Op::Strh, Op::Strb, Op::Ldrsb, Op::Ldr, Op::Ldrh, Op::Ldrb, Op::Ldrsh};
            i.op = kOp[bits(h, 11, 9)];
            i.rd = lo3(0);
            i.rn = lo3(3);
            i.rm = lo3(6);
            return i;
        }
        case 0x0C: case 0x0D: case 0x0E: case 0x0F: {
            const bool byte = bit(h, 12), load = bit(h, 11);
            i.op = load ? (byte ? Op::Ldrb : Op::Ldr) : (byte ? Op::Strb : Op::Str);
            i.rd = lo3(0);
            i.rn = lo3(3);
            i.imm = true;
            i.value = bits(h, 10, 6) * (byte ? 1 : 4);
            return i;
        }
        case 0x10: case 0x11:
            i.op = bit(h, 11) ? Op::Ldrh : Op::Strh;
            i.rd = lo3(0);
            i.rn = lo3(3);
            i.imm = true;
            i.value = bits(h, 10, 6) * 2;
            return i;
        case 0x12: case 0x13:
            i.op = bit(h, 11) ? Op::Ldr : Op::Str;
            i.rd = lo3(8);
            i.rn = 13;
            i.imm = true;
            i.value = bits(h, 7, 0) * 4;
            return i;
        case 0x14: case 0x15:  // adr / add rd, sp, #imm
            i.op = Op::Add;
            i.rd = lo3(8);
            i.rn = bit(h, 11) ? 13 : 15;
            i.imm = true;
            i.value = bits(h, 7, 0) * 4;
            return i;
        case 0x16: case 0x17: {  // miscellaneous
            const u32 op = bits(h, 11, 8);
            if (op == 0) {
                i.op = bit(h, 7) ? Op::Sub : Op::Add;
                i.rd = i.rn = 13;
                i.imm = true;
                i.value = bits(h, 6, 0) * 4;
                return i;
            }
            if (op == 2) {
                static const Op kOp[4] = {Op::Sxth, Op::Sxtb, Op::Uxth, Op::Uxtb};
                i.op = kOp[bits(h, 7, 6)];
                i.rd = lo3(0);
                i.rm = lo3(3);
                i.rn = 15;
                return i;
            }
            if (op == 4 || op == 5 || op == 0xC || op == 0xD) {  // push / pop
                const bool pop = bit(h, 11);
                i.op = pop ? Op::Ldm : Op::Stm;
                i.rn = 13;
                i.w = true;
                i.mode = pop ? 1 : 2;
                i.p = !pop, i.u = pop;
                i.regs = u16(bits(h, 7, 0) | (bit(h, 8) << (pop ? 15 : 14)));
                return i;
            }
            if (op == 6) {
                if ((h & 0xFFF7) == 0xB650) {
                    i.op = Op::Setend;
                    i.x = bit(h, 3);
                    return i;
                }
                if ((h & 0xFFE8) == 0xB660) {
                    i.op = Op::Cps;
                    i.sub = bit(h, 4) ? 3 : 2;
                    i.x = bits(h, 2, 0);
                    return i;
                }
                return undefined(i);
            }
            if (op == 0xA) {
                static const Op kOp[4] = {Op::Rev, Op::Rev16, Op::Undefined, Op::Revsh};
                i.op = kOp[bits(h, 7, 6)];
                i.rd = lo3(0);
                i.rm = lo3(3);
                return i;
            }
            if (op == 0xE) {
                i.op = Op::Bkpt;
                i.value = bits(h, 7, 0);
                return i;
            }
            return undefined(i);
        }
        case 0x18: case 0x19:
            i.op = bit(h, 11) ? Op::Ldm : Op::Stm;
            i.rn = lo3(8);
            i.regs = bits(h, 7, 0);
            i.w = !(bit(h, 11) && (i.regs >> i.rn & 1));  // ldm with rn in the list does not write back
            return i;
        case 0x1A: case 0x1B: {
            const u32 c = bits(h, 11, 8);
            if (c == 14) {
                i.op = Op::Udf;
                i.value = bits(h, 7, 0);
                return i;
            }
            if (c == 15) {
                i.op = Op::Svc;
                i.value = bits(h, 7, 0);
                return i;
            }
            i.op = Op::B;
            i.cond = u8(c);
            i.value = u32(pc + (sext(bits(h, 7, 0), 8) << 1));
            return i;
        }
        case 0x1C:
            i.op = Op::B;
            i.value = u32(pc + (sext(bits(h, 10, 0), 11) << 1));
            return i;
        case 0x1E: {  // bl / blx prefix: the pair is one instruction
            if ((h2 >> 11) != 0x1F && (h2 >> 11) != 0x1D) return undefined(i);
            const s32 high = sext(bits(h, 10, 0), 11) << 12;
            const u32 low = bits(h2, 10, 0) << 1;
            i.size = 4;
            if ((h2 >> 11) == 0x1F) {
                i.op = Op::Bl;
                i.value = u32(pc + high + low);
            } else {
                if (h2 & 1) return undefined(i);
                i.op = Op::BlxImm;
                i.value = u32((pc + high + low) & ~3u);
            }
            return i;
        }
        default: return undefined(i);  // a lone suffix
    }
}

const char* opName(Op op) {
    static const char* const kNames[] = {
        "undefined",
        "and", "eor", "sub", "rsb", "add", "adc", "sbc", "rsc", "tst", "teq", "cmp", "cmn", "orr", "mov", "bic", "mvn",
        "mul", "mla", "umaal", "umull", "umlal", "smull", "smlal",
        "smla", "smlaw", "smulw", "smlal", "smul",
        "smlad", "smlsd", "smuad", "smusd", "smlald", "smlsld", "smmla", "smmls", "smmul", "usad8", "usada8",
        "qadd", "qsub", "qdadd", "qdsub", "ssat", "usat", "ssat16", "usat16",
        "parallel",
        "pkhbt", "pkhtb", "sel", "rev", "rev16", "revsh", "clz",
        "sxtab16", "sxtab", "sxtah", "uxtab16", "uxtab", "uxtah", "sxtb16", "sxtb", "sxth", "uxtb16", "uxtb", "uxth",
        "ldr", "str", "ldrb", "strb", "ldrt", "strt", "ldrbt", "strbt", "ldrh", "strh", "ldrsb", "ldrsh", "ldrd", "strd",
        "ldrex", "strex", "ldrexb", "strexb", "ldrexh", "strexh", "ldrexd", "strexd", "clrex", "swp", "swpb",
        "ldm", "stm",
        "pld",
        "b", "bl", "bx", "blx", "blx", "bxj", "svc", "bkpt", "udf",
        "mrs", "msr", "cps", "setend", "srs", "rfe", "nop", "yield", "wfe", "wfi", "sev",
        "mrc", "mcr", "mrrc", "mcrr", "cdp", "ldc", "stc",
        "vmla", "vmls", "vnmla", "vnmls", "vmul", "vnmul", "vadd", "vsub", "vdiv",
        "vmov",
        "vabs", "vneg", "vsqrt", "vcmp", "vcmpe",
        "vcvt", "vcvt", "vcvt",
        "vmov", "vmov", "vmov", "vmov",
        "vmrs", "vmsr",
        "vldr", "vstr", "vldm", "vstm",
    };
    static_assert(sizeof kNames / sizeof *kNames == size_t(Op::Count));
    return kNames[size_t(op)];
}

namespace {

const char* const kConds[16] = {"eq", "ne", "hs", "lo", "mi", "pl", "vs", "vc", "hi", "ls", "ge", "lt", "gt", "le", "", ""};
const char* const kModes[4] = {"da", "", "db", "ib"};

std::string parallelName(u8 sub) {
    static const char* const kPrefix[8] = {"", "s", "q", "sh", "", "u", "uq", "uh"};
    static const char* const kOp[8] = {"add16", "asx", "sax", "sub16", "add8", "", "", "sub8"};
    return std::string(kPrefix[sub >> 3]) + kOp[sub & 7];
}

int popcount(u32 v) {
    int n = 0;
    for (; v; v &= v - 1) n++;
    return n;
}

}  // namespace

std::string mnemonic(const Instr& i) {
    const std::string c = kConds[i.cond & 15];
    std::string n = opName(i.op);
    const bool dp = i.op >= Op::And && i.op <= Op::Mvn;
    if (i.op == Op::Undefined) return "<unknown>";
    if (dp) {
        const bool compare = i.op >= Op::Tst && i.op <= Op::Cmn;
        if (i.op == Op::Mov && !i.imm && (i.regShift || i.shift != kLsl || i.amount != 0)) {
            static const char* const kShift[5] = {"lsl", "lsr", "asr", "ror", "rrx"};
            n = kShift[i.shift];
        }
        if (i.thumb) {
            if (i.op == Op::Rsb && i.imm) n = "rsb";  // neg prints as rsbs
            if (i.op == Op::Mov && i.s && !i.imm && !i.regShift && i.shift == kLsl && i.amount == 0 && i.rd < 8 && i.rm < 8) return "movs";
            if (i.op == Op::Add && i.imm && i.rn == 15) return "adr";
            if (i.op == Op::Add && !i.s && !i.imm) return "add";
            if (i.op == Op::Mov && !i.s) return "mov";
            if (i.op == Op::Cmp && !i.imm && (i.rd > 7 || i.rm > 7)) return "cmp";
            if (i.op == Op::Add || i.op == Op::Sub) {
                if (i.rn == 13 && i.imm) return n;
            }
            return compare ? n : n + "s";
        }
        if (i.s && !compare) n += "s";
        return n + c;
    }
    switch (i.op) {
        case Op::Mul: case Op::Mla: case Op::Umull: case Op::Umlal: case Op::Smull: case Op::Smlal:
            if (i.thumb) return "muls";
            return n + (i.s ? "s" : "") + c;
        case Op::Smlaxy: case Op::Smlalxy: case Op::Smulxy:
            return n + (i.x ? "t" : "b") + (i.y ? "t" : "b") + c;
        case Op::Smlawy: case Op::Smulwy:
            return n + (i.y ? "t" : "b") + c;
        case Op::Smlad: case Op::Smlsd: case Op::Smuad: case Op::Smusd: case Op::Smlald: case Op::Smlsld:
            return n + (i.x ? "x" : "") + c;
        case Op::Smmla: case Op::Smmls: case Op::Smmul:
            return n + (i.x ? "r" : "") + c;
        case Op::Parallel: return parallelName(i.sub) + c;
        case Op::Ldm: case Op::Stm: {
            const bool pop = i.op == Op::Ldm && i.mode == 1, push = i.op == Op::Stm && i.mode == 2;
            if (i.rn == 13 && i.w && (pop || push) && !i.userRegs && (i.thumb || popcount(i.regs) > 1)) return (pop ? "pop" : "push") + c;
            return n + kModes[i.mode] + c;
        }
        case Op::Ldc: case Op::Stc: return n + (i.x ? "l" : "") + c;
        case Op::Cps: return i.sub == 2 ? "cpsie" : i.sub == 3 ? "cpsid" : "cps";
        case Op::Srs: case Op::Rfe: return n + (i.mode == 1 ? std::string("ia") : kModes[i.mode]);
        case Op::Vmla: case Op::Vmls: case Op::Vnmla: case Op::Vnmls: case Op::Vmul: case Op::Vnmul:
        case Op::Vadd: case Op::Vsub: case Op::Vdiv: case Op::Vmov: case Op::Vabs: case Op::Vneg: case Op::Vsqrt:
        case Op::Vcmp: case Op::Vcmpe:
            return n + c + (i.dbl ? ".f64" : ".f32");
        case Op::VcvtFF: return n + c + (i.dbl ? ".f32.f64" : ".f64.f32");
        case Op::VcvtFI: return n + c + (i.dbl ? ".f64" : ".f32") + (i.sgn ? ".s32" : ".u32");
        case Op::VcvtIF: return std::string(i.rz ? "vcvt" : "vcvtr") + c + (i.sgn ? ".s32" : ".u32") + (i.dbl ? ".f64" : ".f32");
        case Op::VmovCoreScalar: return n + c + ".32";
        case Op::Vldm: case Op::Vstm:
            if (i.rn == 13 && i.w && ((i.op == Op::Vldm && i.mode == 1) || (i.op == Op::Vstm && i.mode == 2)))
                return (i.op == Op::Vldm ? "vpop" : "vpush") + c;
            return n + (i.mode == 1 ? "ia" : "db") + c;
        default: return n + c;
    }
}

}  // namespace arm
