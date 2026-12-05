// Decodes the instructions of the 3DS application processor (ARM11 MPCore: ARMv6K, ARM and Thumb, VFPv2) into
// one plain structure. The interpreter and the recompiler both work from it, so they read every instruction the
// same way. mnemonic() names an instruction the way LLVM's disassembler does, which lets a test check the decoder
// against llvm-objdump on the whole game.
#pragma once

#include <string>

#include "common.h"

namespace arm {

enum class Op : u8 {
    Undefined,
    // Data processing, in encoding order (opcode bits 24..21).
    And, Eor, Sub, Rsb, Add, Adc, Sbc, Rsc, Tst, Teq, Cmp, Cmn, Orr, Mov, Bic, Mvn,
    // Multiplies.
    Mul, Mla, Umaal, Umull, Umlal, Smull, Smlal,
    Smlaxy, Smlawy, Smulwy, Smlalxy, Smulxy,    // x = bit 5 (n top), y = bit 6 (m top) in Instr::x / Instr::y
    Smlad, Smlsd, Smuad, Smusd, Smlald, Smlsld, Smmla, Smmls, Smmul, Usad8, Usada8,
    // Saturating arithmetic.
    Qadd, Qsub, Qdadd, Qdsub, Ssat, Usat, Ssat16, Usat16,
    // Media.
    Parallel,                                   // Instr::sub = prefix * 8 + operation, see parallelName()
    Pkhbt, Pkhtb, Sel, Rev, Rev16, Revsh, Clz,
    Sxtab16, Sxtab, Sxtah, Uxtab16, Uxtab, Uxtah, Sxtb16, Sxtb, Sxth, Uxtb16, Uxtb, Uxth,
    // Loads and stores.
    Ldr, Str, Ldrb, Strb, Ldrt, Strt, Ldrbt, Strbt, Ldrh, Strh, Ldrsb, Ldrsh, Ldrd, Strd,
    Ldrex, Strex, Ldrexb, Strexb, Ldrexh, Strexh, Ldrexd, Strexd, Clrex, Swp, Swpb,
    Ldm, Stm,                                   // Instr::mode: 0 DA, 1 IA, 2 DB, 3 IB (bits 24..23)
    Pld,
    // Branches and exceptions.
    B, Bl, Bx, Blx, BlxImm, Bxj, Svc, Bkpt, Udf,
    // System.
    Mrs, Msr, Cps, Setend, Srs, Rfe, Nop, Yield, Wfe, Wfi, Sev,
    // Coprocessors other than the VFP.
    Mrc, Mcr, Mrrc, Mcrr, Cdp, Ldc, Stc,
    // VFP. Instr::dbl says double precision.
    Vmla, Vmls, Vnmla, Vnmls, Vmul, Vnmul, Vadd, Vsub, Vdiv,
    Vmov,                                       // register to register
    Vabs, Vneg, Vsqrt, Vcmp, Vcmpe,             // Instr::zero: compare with 0
    VcvtFF,                                     // single <-> double (dbl = source is double)
    VcvtFI,                                     // integer -> float (sgn = from signed)
    VcvtIF,                                     // float -> integer (sgn = to signed, rz = round toward zero)
    VmovCoreSingle,                             // load bit: to core
    VmovCoreScalar,                             // vmov.32 rt <-> dn[x]
    VmovCore2Single, VmovCore2Double,           // two core registers <-> two singles / one double
    Vmrs, Vmsr,
    Vldr, Vstr, Vldm, Vstm,                     // mode as for Ldm
    Count
};

// Shift types in Instr::shift.
enum Shift : u8 { kLsl, kLsr, kAsr, kRor, kRrx };

// What the operand fields mean depends on op, as in the ARM manual: rd is the destination (rt for loads, rdLo for
// long multiplies), rn the first operand or base (rdHi for long multiplies), rm the second, rs the shift register
// or the accumulator. VFP register numbers are full numbers (S0..S31, D0..D15).
struct Instr {
    Op op = Op::Undefined;
    u8 cond = 14;        // 14 = always; Thumb B<cond> keeps its own
    u8 size = 4;         // 2 or 4 bytes
    bool thumb = false;
    u8 rd = 0, rn = 0, rm = 0, rs = 0;
    bool s = false;      // Sets flags.
    bool imm = false;    // Second operand / offset is the immediate in value.
    bool regShift = false;  // Shift amount comes from rs.
    u8 shift = kLsl, amount = 0;
    bool p = true, u = true, w = false;  // Pre-index, add, write back (loads, stores, ldm/stm).
    bool load = false;   // For coprocessor/VFP transfers: towards the core / memory read.
    bool userRegs = false;  // ldm/stm ^
    u8 mode = 1;
    u8 x = 0, y = 0, sub = 0;
    bool dbl = false, sgn = false, rz = false, zero = false;
    u8 cp = 0, opc1 = 0, opc2 = 0;
    u16 regs = 0;        // Register list (ldm/stm, push/pop); VFP: count in value.
    u32 value = 0;       // Immediate, offset, or branch target (absolute address).
};

Instr decodeArm(u32 word, u32 address);
// first = the halfword at address, second = the one after it (used only by the 32-bit BL/BLX pair).
Instr decodeThumb(u16 first, u16 second, u32 address);

const char* opName(Op op);
std::string mnemonic(const Instr& i);

}  // namespace arm
