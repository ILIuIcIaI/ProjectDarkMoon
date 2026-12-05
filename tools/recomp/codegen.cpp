#include "codegen.h"

#include <deque>
#include <set>

#include "core/arm/decoder.h"
#include "core/patches.h"

namespace recomp {

namespace {

using arm::Instr;
using arm::Op;

std::string fmt(const char* f, ...) __attribute__((format(printf, 1, 2)));
std::string fmt(const char* f, ...) {
    char b[2048];
    va_list ap;
    va_start(ap, f);
    vsnprintf(b, sizeof b, f, ap);
    va_end(ap);
    return b;
}

std::string hex(u32 v) { return fmt("0x%08Xu", v); }
std::string fname(u32 key) { return fmt("%c_%08X", (key & 1) ? 't' : 'a', key & ~1u); }

const char* condExpr(u8 c) {
    static const char* const k[14] = {"c.z", "!c.z", "c.c", "!c.c", "c.n", "!c.n", "c.v", "!c.v", "(c.c && !c.z)", "(!c.c || c.z)",
                                      "(c.n == c.v)", "(c.n != c.v)", "(!c.z && c.n == c.v)", "(c.z || c.n != c.v)"};
    return c < 14 ? k[c] : "true";
}

bool isDataProcessing(Op op) { return op >= Op::And && op <= Op::Mvn; }
bool isCompare(Op op) { return op >= Op::Tst && op <= Op::Cmn; }
bool isSingleTransfer(Op op) { return op >= Op::Ldr && op <= Op::Strd; }
bool isLoad(Op op) {
    return op == Op::Ldr || op == Op::Ldrb || op == Op::Ldrt || op == Op::Ldrbt || op == Op::Ldrh || op == Op::Ldrsb || op == Op::Ldrsh || op == Op::Ldrd;
}

bool writesPc(const Instr& i) {
    if (isDataProcessing(i.op)) return i.rd == 15 && !isCompare(i.op);
    if (isSingleTransfer(i.op)) return isLoad(i.op) && i.rd == 15;
    if (i.op == Op::Ldm) return i.regs >> 15 & 1;
    return false;
}

struct Body {
    u32 entry = 0;
    bool thumb = false;
    std::map<u32, Instr> code;
    std::set<u32> labels;
    std::set<u32> switchCalls;  // Thumb calls to a switch helper: the helper returns into a table of cases
};

class Gen {
  public:
    Gen(const Image& im, const Analysis& an) : im(im), an(an) {
        for (const auto& [k, f] : an.functions)
            if (!f.rejected) keys.insert(f.addr | (f.thumb ? 1 : 0));
    }

    const Image& im;
    const Analysis& an;
    std::set<u32> keys;
    CodegenStats stats;

    bool isFn(u32 key) const { return keys.count(key) != 0; }
    u8 mark(u32 a) const { return im.inText(a) ? an.marks[(a - im.textAddr) >> 1] : u8(kUnknown); }
    Instr decodeAt(u32 a, bool thumb) const {
        if (thumb) return arm::decodeThumb(im.r16(a), im.inText(a + 2) ? im.r16(a + 2) : 0, a);
        return arm::decodeArm(im.r32(a), a);
    }

    // The size of an "add pc, pc, rM, lsl #2" branch table: from a "cmp rM, #n" before it, else the run of
    // unconditional branches that follows.
    int branchTableSize(u32 at, u32 rm, u8 cond) const {
        for (u32 back = 4; back <= 64; back += 4) {
            if (!im.inText(at - back)) break;
            const u32 w = im.r32(at - back);
            if ((w & 0x0FF0F000) == 0x03500000 && ((w >> 16) & 15) == rm) {
                const u32 imm = w & 0xFF, rot = ((w >> 8) & 15) * 2;
                const u32 n = rot ? (imm >> rot | imm << (32 - rot)) : imm;
                if (cond == 9) return int(n + 1);
                if (cond == 3) return int(n);
                break;
            }
        }
        int n = 0;
        for (u32 e = at + 8; im.inText(e) && n < 1024; e += 4, n++) {
            const u32 v = im.r32(e);
            if ((v & 0x0F000000) != 0x0A000000 || (v >> 28) != 0xE) break;
        }
        return n;
    }

    Body walk(u32 entry, bool thumb) {
        Body b;
        b.entry = entry;
        b.thumb = thumb;
        const u32 mode = thumb ? 1 : 0;
        std::deque<u32> work{entry};
        b.labels.insert(entry);
        auto target = [&](u32 t) {
            b.labels.insert(t);
            work.push_back(t);
        };
        while (!work.empty()) {
            u32 a = work.front();
            work.pop_front();
            for (;;) {
                if (b.code.count(a) || !im.inText(a)) break;
                if (a != entry && isFn(a | mode)) break;  // runs into another function: a tail call
                const u8 m = mark(a);
                if (m == kLiteral || m == kTable) break;
                const Instr i = decodeAt(a, thumb);
                b.code[a] = i;
                if (i.op == Op::Undefined) break;
                const u32 next = a + i.size;
                const bool always = i.cond == 14;
                bool cont = true;
                switch (i.op) {
                    case Op::B:
                        if (!((i.value | mode) != (entry | mode) && isFn(i.value | mode))) target(i.value);
                        cont = !always;
                        break;
                    case Op::Bl:
                    case Op::BlxImm:
                        if (thumb && i.op == Op::Bl && mark(next) == kTable) {
                            // ARMCC's Thumb switch helper: a count, then count + 1 halfword offsets.
                            const u32 n = im.bytes[next - im.textAddr];
                            for (u32 k = 0; k <= n; k++) target(next + 2 * im.bytes[next + 1 + k - im.textAddr]);
                            b.switchCalls.insert(a);
                            cont = false;
                        } else {
                            b.labels.insert(next);
                        }
                        break;
                    case Op::Blx:
                        b.labels.insert(next);
                        break;
                    case Op::Bx:
                    case Op::Bkpt:
                    case Op::Udf:
                        cont = !always;
                        break;
                    default:
                        if (writesPc(i)) {
                            if (!thumb && i.op == Op::Ldr && i.rn == 15 && !i.imm && i.p && i.shift == arm::kLsl && i.amount == 2) {
                                for (u32 e = a + 8; mark(e) == kTable; e += 4) {
                                    const u32 t = im.r32(e);
                                    if (!(t & 1)) target(t);
                                }
                                stats.jumpTables++;
                            } else if (!thumb && i.op == Op::Add && i.rn == 15 && !i.imm && !i.regShift && i.shift == arm::kLsl && i.amount == 2) {
                                const int n = branchTableSize(a, i.rm, i.cond);
                                for (int k = 0; k < n; k++) target(a + 8 + 4 * u32(k));
                                stats.jumpTables++;
                            }
                            cont = !always;
                        }
                }
                if (!cont) break;
                a = next;
            }
        }
        return b;
    }

    // ---- Emitting one instruction ----

    struct Ctx {
        const Body* b;
        u32 addr, next, pcv;
        bool thumb;
        std::set<u32>* externs;
    };

    std::string reg(const Ctx& x, u8 n) const { return n == 15 ? hex(x.pcv) : fmt("c.r[%u]", n); }
    std::string baseReg(const Ctx& x, u8 n) const { return n == 15 ? hex(x.thumb ? x.pcv & ~3u : x.pcv) : fmt("c.r[%u]", n); }
    u32 nextKey(const Ctx& x) const { return x.next | (x.thumb ? 1 : 0); }

    std::string shifted(const Ctx& x, const Instr& i) const {
        const std::string m = reg(x, i.rm);
        if (i.regShift) {
            static const char* const kFn[4] = {"rt::lslR", "rt::lsrR", "rt::asrR", "rt::rorR"};
            return fmt("%s(%s, c.r[%u] & 0xFF)", kFn[i.shift & 3], m.c_str(), i.rs);
        }
        switch (i.shift) {
            case arm::kLsl: return i.amount ? fmt("(%s << %u)", m.c_str(), i.amount) : m;
            case arm::kLsr: return i.amount >= 32 ? "0u" : fmt("(%s >> %u)", m.c_str(), i.amount);
            case arm::kAsr: return fmt("u32(s32(%s) >> %u)", m.c_str(), i.amount >= 32 ? 31 : i.amount);
            case arm::kRor: return fmt("rt::ror(%s, %u)", m.c_str(), i.amount);
            default: return fmt("(u32(c.c) << 31 | %s >> 1)", m.c_str());
        }
    }

    std::string generic(const Ctx& x, const Instr& i) {
        stats.generic++;
        return fmt("{ static constexpr arm::Instr I{arm::Op(%d), %u, %u, %s, %u, %u, %u, %u, %s, %s, %s, %u, %u, %s, %s, %s, %s, %s, %u, %u, %u, %u, "
                   "%s, %s, %s, %s, %u, %u, %u, %u, %uu}; c.r[15] = %s; arm::execute(c, I, %s); }",
                   int(i.op), i.cond, i.size, i.thumb ? "true" : "false", i.rd, i.rn, i.rm, i.rs, i.s ? "true" : "false", i.imm ? "true" : "false",
                   i.regShift ? "true" : "false", i.shift, i.amount, i.p ? "true" : "false", i.u ? "true" : "false", i.w ? "true" : "false",
                   i.load ? "true" : "false", i.userRegs ? "true" : "false", i.mode, i.x, i.y, i.sub, i.dbl ? "true" : "false", i.sgn ? "true" : "false",
                   i.rz ? "true" : "false", i.zero ? "true" : "false", i.cp, i.opc1, i.opc2, i.regs, i.value, hex(x.next).c_str(), hex(x.addr).c_str());
    }

    // A call to a known function, then back to the dispatcher if it did not return here.
    std::string callKnown(const Ctx& x, u32 key) {
        x.externs->insert(key);
        return fmt("c.r[14] = %s; c.thumb = %s; rt::callf(c, %s, %s); if (arm::pcKey(c) != %s) goto dispatch;", hex(nextKey(x)).c_str(),
                   (key & 1) ? "true" : "false", hex(key).c_str(), fname(key).c_str(), hex(nextKey(x)).c_str());
    }
    // A jump to another function: it returns to our caller.
    std::string tailCall(const Ctx& x, u32 key) {
        x.externs->insert(key);
        return fmt("{ c.thumb = %s; rt::callf(c, %s, %s); if (arm::pcKey(c) != ret) rt::jumpOut(c, ret); return; }", (key & 1) ? "true" : "false",
                   hex(key).c_str(), fname(key).c_str());
    }

    std::string dataProcessing(const Ctx& x, const Instr& i) {
        const Op op = i.op;
        const bool logical = op == Op::And || op == Op::Eor || op == Op::Tst || op == Op::Teq || op == Op::Orr || op == Op::Mov || op == Op::Bic || op == Op::Mvn;
        const bool compare = isCompare(op), usesA = op != Op::Mov && op != Op::Mvn;
        std::string s = "{ ";
        if (usesA) s += "const u32 a = " + (i.imm ? baseReg(x, i.rn) : reg(x, i.rn)) + "; ";
        bool carry = false;
        if (i.s && logical && i.rd != 15) {
            if (i.imm) {
                s += "const u32 b = " + hex(i.value) + "; ";
                if (i.amount) s += fmt("c.c = %s; ", (i.value >> 31) ? "true" : "false");
            } else if (i.regShift) {
                s += fmt("bool cy = c.c; const u32 b = rt::shiftRegC(%s, %u, c.r[%u] & 0xFF, cy); ", reg(x, i.rm).c_str(), i.shift, i.rs);
                carry = true;
            } else if (i.shift == arm::kLsl && i.amount == 0) {
                s += "const u32 b = " + reg(x, i.rm) + "; ";
            } else {
                s += fmt("bool cy = c.c; const u32 b = rt::shiftImmC(%s, %u, %u, cy); ", reg(x, i.rm).c_str(), i.shift, i.amount);
                carry = true;
            }
        } else {
            s += "const u32 b = " + (i.imm ? hex(i.value) : shifted(x, i)) + "; ";
        }
        std::string e;
        const bool flags = i.s && i.rd != 15;
        if (flags && !logical) {
            switch (op) {
                case Op::Add: case Op::Cmn: e = "rt::adds(c, a, b, 0)"; break;
                case Op::Sub: case Op::Cmp: e = "rt::adds(c, a, ~b, 1)"; break;
                case Op::Rsb: e = "rt::adds(c, b, ~a, 1)"; break;
                case Op::Adc: e = "rt::adds(c, a, b, c.c)"; break;
                case Op::Sbc: e = "rt::adds(c, a, ~b, c.c)"; break;
                default: e = "rt::adds(c, b, ~a, c.c)"; break;  // rsc
            }
        } else {
            switch (op) {
                case Op::And: case Op::Tst: e = "a & b"; break;
                case Op::Eor: case Op::Teq: e = "a ^ b"; break;
                case Op::Sub: case Op::Cmp: e = "a - b"; break;
                case Op::Rsb: e = "b - a"; break;
                case Op::Add: case Op::Cmn: e = "a + b"; break;
                case Op::Adc: e = "a + b + u32(c.c)"; break;
                case Op::Sbc: e = "a - b - u32(!c.c)"; break;
                case Op::Rsc: e = "b - a - u32(!c.c)"; break;
                case Op::Orr: e = "a | b"; break;
                case Op::Mov: e = "b"; break;
                case Op::Bic: e = "a & ~b"; break;
                default: e = "~b"; break;
            }
        }
        if (compare) {
            if (logical) s += "const u32 r = " + e + "; rt::nz(c, r); " + (carry ? "c.c = cy; " : "");
            else s += e + "; ";
            return s + "}";
        }
        s += "const u32 r = " + e + "; ";
        if (flags && logical) s += std::string("rt::nz(c, r); ") + (carry ? "c.c = cy; " : "");
        if (i.rd == 15) return s + fmt("c.r[15] = r & ~%uu; goto dispatch; }", x.thumb ? 1 : 3);
        return s + fmt("c.r[%u] = r; }", i.rd);
    }

    std::string transfer(const Ctx& x, const Instr& i) {
        const Op op = i.op;
        const bool load = isLoad(op);
        std::string off = i.imm ? hex(i.value) : shifted(x, i);
        // A literal in the read-only part of the image is a constant.
        if (i.rn == 15 && i.imm && i.p && load && op != Op::Ldrd) {
            const u32 base = x.thumb ? x.pcv & ~3u : x.pcv, a = i.u ? base + i.value : base - i.value;
            if (im.inImage(a, 4) && a < im.dataAddr) {
                u32 v = 0;
                switch (op) {
                    case Op::Ldr: case Op::Ldrt: v = im.r32(a); break;
                    case Op::Ldrb: case Op::Ldrbt: v = im.bytes[a - im.textAddr]; break;
                    case Op::Ldrh: v = im.r16(a); break;
                    case Op::Ldrsb: v = u32(s32(s8(im.bytes[a - im.textAddr]))); break;
                    default: v = u32(s32(s16(im.r16(a)))); break;
                }
                if (i.rd == 15) return fmt("{ rt::interwork(c, %s); goto dispatch; }", hex(v).c_str());
                return fmt("c.r[%u] = %s;", i.rd, hex(v).c_str());
            }
        }
        std::string s = "{ const u32 b = " + baseReg(x, i.rn) + "; const u32 t = b " + (i.u ? "+ " : "- ") + off + "; ";
        const std::string ad = i.p ? "t" : "b";
        const bool wb = i.w && i.rn != 15;
        const std::string wbs = wb ? fmt("c.r[%u] = t; ", i.rn) : "";
        switch (op) {
            case Op::Str: case Op::Strt: return s + "const u32 v = " + reg(x, i.rd) + "; " + wbs + "rt::st32(" + ad + ", v); }";
            case Op::Strb: case Op::Strbt: return s + "const u32 v = " + reg(x, i.rd) + "; " + wbs + "rt::st8(" + ad + ", v); }";
            case Op::Strh: return s + "const u32 v = " + reg(x, i.rd) + "; " + wbs + "rt::st16(" + ad + ", v); }";
            case Op::Strd:
                return s + "const u32 v0 = " + reg(x, i.rd) + ", v1 = " + reg(x, u8(i.rd + 1)) + "; " + wbs + "rt::st32(" + ad + ", v0); rt::st32(" + ad +
                       " + 4, v1); }";
            case Op::Ldrd:
                return s + "const u32 v0 = rt::ld32(" + ad + "), v1 = rt::ld32(" + ad + " + 4); " + wbs + fmt("c.r[%u] = v0; c.r[%u] = v1; }", i.rd, i.rd + 1);
            default: break;
        }
        const char* fn = op == Op::Ldr || op == Op::Ldrt ? "rt::ld32" : op == Op::Ldrb || op == Op::Ldrbt ? "rt::ld8" : op == Op::Ldrh ? "rt::ld16" : op == Op::Ldrsb ? "rt::lds8" : "rt::lds16";
        s += std::string("const u32 v = ") + fn + "(" + ad + "); " + wbs;
        if (i.rd == 15) return s + "rt::interwork(c, v); goto dispatch; }";
        return s + fmt("c.r[%u] = v; }", i.rd);
    }

    std::string multiple(const Ctx& x, const Instr& i) {
        if (i.userRegs) return generic(x, i);
        const u32 n = u32(__builtin_popcount(i.regs));
        if (!n) return "";
        s32 start;
        s32 wbDelta;
        switch (i.mode) {
            case 0: start = -s32(4 * n) + 4, wbDelta = -s32(4 * n); break;
            case 1: start = 0, wbDelta = s32(4 * n); break;
            case 2: start = -s32(4 * n), wbDelta = -s32(4 * n); break;
            default: start = 4, wbDelta = s32(4 * n); break;
        }
        std::string s = fmt("{ const u32 b = c.r[%u]; ", i.rn);
        auto at = [&](s32 o) { return o == 0 ? std::string("b") : o > 0 ? fmt("b + %d", o) : fmt("b - %d", -o); };
        const std::string wb = wbDelta > 0 ? fmt("c.r[%u] = b + %d; ", i.rn, wbDelta) : fmt("c.r[%u] = b - %d; ", i.rn, -wbDelta);
        s32 o = start;
        if (i.op == Op::Stm) {
            for (int r = 0; r < 16; r++)
                if (i.regs >> r & 1) s += "rt::st32(" + at(o) + ", " + reg(x, u8(r)) + "); ", o += 4;
            if (i.w) s += wb;
            return s + "}";
        }
        if (i.w && !(i.regs >> i.rn & 1)) s += wb;
        bool pc = false;
        for (int r = 0; r < 16; r++) {
            if (!(i.regs >> r & 1)) continue;
            if (r == 15) {
                s += "rt::interwork(c, rt::ld32(" + at(o) + ")); ";
                pc = true;
            } else {
                s += fmt("c.r[%d] = rt::ld32(%s); ", r, at(o).c_str());
            }
            o += 4;
        }
        return s + (pc ? "goto dispatch; }" : "}");
    }

    std::string vfp(const Ctx& x, const Instr& i) {
        const bool d = i.dbl;
        auto get = [&](u8 r) { return d ? fmt("c.d(%u)", r) : fmt("c.f(%u)", r); };
        auto set = [&](u8 r, const std::string& v) { return d ? fmt("c.setD(%u, %s);", r, v.c_str()) : fmt("c.setF(%u, %s);", r, v.c_str()); };
        const std::string D = get(i.rd), N = get(i.rn), M = get(i.rm);
        switch (i.op) {
            case Op::Vmla: return set(i.rd, D + " + " + N + " * " + M);
            case Op::Vmls: return set(i.rd, D + " - " + N + " * " + M);
            case Op::Vnmla: return set(i.rd, "-" + D + " - " + N + " * " + M);
            case Op::Vnmls: return set(i.rd, "-" + D + " + " + N + " * " + M);
            case Op::Vmul: return set(i.rd, N + " * " + M);
            case Op::Vnmul: return set(i.rd, "-(" + N + " * " + M + ")");
            case Op::Vadd: return set(i.rd, N + " + " + M);
            case Op::Vsub: return set(i.rd, N + " - " + M);
            case Op::Vdiv: return set(i.rd, N + " / " + M);
            case Op::Vsqrt: return set(i.rd, "std::sqrt(" + M + ")");
            case Op::Vmov:
                return d ? fmt("c.s[%u] = c.s[%u]; c.s[%u] = c.s[%u];", i.rd * 2, i.rm * 2, i.rd * 2 + 1, i.rm * 2 + 1) : fmt("c.s[%u] = c.s[%u];", i.rd, i.rm);
            case Op::Vabs:
                return d ? fmt("c.s[%u] = c.s[%u]; c.s[%u] = c.s[%u] & 0x7FFFFFFFu;", i.rd * 2, i.rm * 2, i.rd * 2 + 1, i.rm * 2 + 1)
                         : fmt("c.s[%u] = c.s[%u] & 0x7FFFFFFFu;", i.rd, i.rm);
            case Op::Vneg:
                return d ? fmt("c.s[%u] = c.s[%u]; c.s[%u] = c.s[%u] ^ 0x80000000u;", i.rd * 2, i.rm * 2, i.rd * 2 + 1, i.rm * 2 + 1)
                         : fmt("c.s[%u] = c.s[%u] ^ 0x80000000u;", i.rd, i.rm);
            case Op::Vcmp: case Op::Vcmpe:
                return fmt("rt::vcmp(c, double(%s), %s);", D.c_str(), i.zero ? "0.0" : ("double(" + M + ")").c_str());
            case Op::VcvtFF: return d ? fmt("c.setF(%u, float(c.d(%u)));", i.rd, i.rm) : fmt("c.setD(%u, double(c.f(%u)));", i.rd, i.rm);
            case Op::VcvtFI: return set(i.rd, fmt("%s(%s(c.s[%u]))", d ? "double" : "float", i.sgn ? "s32" : "u32", i.rm));
            case Op::VcvtIF:
                return fmt("c.s[%u] = rt::toInt(double(%s), %s, %s);", i.rd, M.c_str(), i.sgn ? "true" : "false",
                           i.rz ? "true" : "(c.fpscr >> 22 & 3) == 3");
            default: return generic(x, i);
        }
    }

    std::string vfpTransfer(const Ctx& x, const Instr& i) {
        switch (i.op) {
            case Op::Vldr: case Op::Vstr: {
                const u32 s = i.dbl ? i.rd * 2u : i.rd;
                std::string a;
                if (i.rn == 15) a = hex(i.u ? (x.pcv & ~3u) + i.value : (x.pcv & ~3u) - i.value);
                else a = fmt("c.r[%u] %c %uu", i.rn, i.u ? '+' : '-', i.value);
                std::string out = "{ const u32 a = " + a + "; ";
                for (u32 k = 0; k < (i.dbl ? 2u : 1u); k++)
                    out += i.op == Op::Vldr ? fmt("c.s[%u] = rt::ld32(a + %u); ", s + k, 4 * k) : fmt("rt::st32(a + %u, c.s[%u]); ", 4 * k, s + k);
                return out + "}";
            }
            case Op::Vldm: case Op::Vstm: {
                const u32 s = i.dbl ? i.rd * 2u : i.rd, words = i.dbl ? i.regs * 2u : i.regs;
                std::string out = fmt("{ const u32 b = c.r[%u]; const u32 a = %s; ", i.rn, i.mode == 1 ? "b" : fmt("b - %u", i.value * 4).c_str());
                for (u32 k = 0; k < words && s + k < 32; k++)
                    out += i.op == Op::Vldm ? fmt("c.s[%u] = rt::ld32(a + %u); ", s + k, 4 * k) : fmt("rt::st32(a + %u, c.s[%u]); ", 4 * k, s + k);
                if (i.w) out += fmt("c.r[%u] = b %c %u; ", i.rn, i.mode == 1 ? '+' : '-', i.value * 4);
                return out + "}";
            }
            case Op::VmovCoreSingle: return i.load ? fmt("c.r[%u] = c.s[%u];", i.rd, i.rn) : fmt("c.s[%u] = %s;", i.rn, reg(x, i.rd).c_str());
            case Op::VmovCoreScalar:
                return i.load ? fmt("c.r[%u] = c.s[%u];", i.rd, i.rn * 2 + i.x) : fmt("c.s[%u] = %s;", i.rn * 2 + i.x, reg(x, i.rd).c_str());
            case Op::VmovCore2Single: case Op::VmovCore2Double: {
                const u32 s = i.op == Op::VmovCore2Double ? i.rm * 2u : i.rm;
                return i.load ? fmt("c.r[%u] = c.s[%u]; c.r[%u] = c.s[%u];", i.rd, s, i.rn, s + 1)
                              : fmt("c.s[%u] = %s; c.s[%u] = %s;", s, reg(x, i.rd).c_str(), s + 1, reg(x, i.rn).c_str());
            }
            case Op::Vmrs:
                if (i.rn != 1) return generic(x, i);
                return i.rd == 15 ? std::string("c.setFlags(c.fpscr);") : fmt("c.r[%u] = c.fpscr;", i.rd);
            case Op::Vmsr:
                if (i.rn != 1) return generic(x, i);
                return "c.fpscr = " + reg(x, i.rd) + ";";
            default: return generic(x, i);
        }
    }

    std::string instruction(const Ctx& x, const Instr& i) {
        const Op op = i.op;
        const u32 mode = x.thumb ? 1 : 0;
        if (isDataProcessing(op)) return dataProcessing(x, i);
        if (isSingleTransfer(op)) return transfer(x, i);
        switch (op) {
            case Op::Ldm: case Op::Stm: return multiple(x, i);
            case Op::Mul: case Op::Mla: {
                std::string s = fmt("{ const u32 r = %s * %s", reg(x, i.rn).c_str(), reg(x, i.rm).c_str());
                if (op == Op::Mla) s += " + " + reg(x, i.rs);
                s += fmt("; c.r[%u] = r; ", i.rd);
                if (i.s) s += "rt::nz(c, r); ";
                return s + "}";
            }
            case Op::Umull: case Op::Umlal: case Op::Smull: case Op::Smlal: {
                const bool sgn = op == Op::Smull || op == Op::Smlal, acc = op == Op::Umlal || op == Op::Smlal;
                std::string s = sgn ? fmt("{ u64 r = u64(s64(s32(%s)) * s32(%s)); ", reg(x, i.rn).c_str(), reg(x, i.rm).c_str())
                                    : fmt("{ u64 r = u64(%s) * %s; ", reg(x, i.rn).c_str(), reg(x, i.rm).c_str());
                if (acc) s += fmt("r += u64(c.r[%u]) << 32 | c.r[%u]; ", i.rs, i.rd);
                s += fmt("c.r[%u] = u32(r); c.r[%u] = u32(r >> 32); ", i.rd, i.rs);
                if (i.s) s += "c.n = r >> 63; c.z = r == 0; ";
                return s + "}";
            }
            case Op::B: {
                const u32 key = i.value | mode;
                if (x.b->code.count(i.value) && !(key != (x.b->entry | mode) && isFn(key))) return fmt("goto L_%08X;", i.value);
                if (isFn(key)) return tailCall(x, key);
                return fmt("{ c.r[15] = %s; goto dispatch; }", hex(i.value).c_str());
            }
            case Op::Bl: case Op::BlxImm: {
                const u32 key = op == Op::Bl ? (i.value | mode) : (i.value | (mode ^ 1));
                if (x.b->switchCalls.count(x.addr)) {
                    x.externs->insert(key);
                    return fmt("{ c.r[14] = %s; rt::callf(c, %s, %s); goto dispatch; }", hex(nextKey(x)).c_str(), hex(key).c_str(), fname(key).c_str());
                }
                if (isFn(key)) return callKnown(x, key);
                return fmt("{ c.r[14] = %s; arm::call(c, %s); if (arm::pcKey(c) != %s) goto dispatch; }", hex(nextKey(x)).c_str(), hex(key).c_str(),
                           hex(nextKey(x)).c_str());
            }
            case Op::Bx: return fmt("{ rt::interwork(c, %s); goto dispatch; }", reg(x, i.rm).c_str());
            case Op::Blx:
                return fmt("{ const u32 t = %s; c.r[14] = %s; arm::call(c, t); if (arm::pcKey(c) != %s) goto dispatch; }", reg(x, i.rm).c_str(),
                           hex(nextKey(x)).c_str(), hex(nextKey(x)).c_str());
            case Op::Svc: return fmt("{ c.r[15] = %s; arm::g_env.svc(c, %uu); }", hex(x.next).c_str(), i.value);
            case Op::Nop: case Op::Yield: case Op::Wfe: case Op::Wfi: case Op::Sev: case Op::Pld: return ";";
            case Op::Clz: return fmt("{ const u32 m = %s; c.r[%u] = m ? u32(__builtin_clz(m)) : 32u; }", reg(x, i.rm).c_str(), i.rd);
            case Op::Uxtb: return fmt("c.r[%u] = u8(rt::ror(%s, %u));", i.rd, reg(x, i.rm).c_str(), i.amount);
            case Op::Uxth: return fmt("c.r[%u] = u16(rt::ror(%s, %u));", i.rd, reg(x, i.rm).c_str(), i.amount);
            case Op::Sxtb: return fmt("c.r[%u] = u32(s32(s8(rt::ror(%s, %u))));", i.rd, reg(x, i.rm).c_str(), i.amount);
            case Op::Sxth: return fmt("c.r[%u] = u32(s32(s16(rt::ror(%s, %u))));", i.rd, reg(x, i.rm).c_str(), i.amount);
            case Op::Uxtab: return fmt("c.r[%u] = %s + u8(rt::ror(%s, %u));", i.rd, reg(x, i.rn).c_str(), reg(x, i.rm).c_str(), i.amount);
            case Op::Uxtah: return fmt("c.r[%u] = %s + u16(rt::ror(%s, %u));", i.rd, reg(x, i.rn).c_str(), reg(x, i.rm).c_str(), i.amount);
            case Op::Rev: return fmt("c.r[%u] = __builtin_bswap32(%s);", i.rd, reg(x, i.rm).c_str());
            case Op::Mrc:
                if (i.cp == 15 && i.rn == 13 && i.rm == 0 && i.opc2 == 3) return fmt("c.r[%u] = c.tls;", i.rd);
                return generic(x, i);
            case Op::Mcr:
                if (i.cp == 15 && i.rn == 7) return ";";
                return generic(x, i);
            case Op::Vmla: case Op::Vmls: case Op::Vnmla: case Op::Vnmls: case Op::Vmul: case Op::Vnmul: case Op::Vadd: case Op::Vsub:
            case Op::Vdiv: case Op::Vmov: case Op::Vabs: case Op::Vneg: case Op::Vsqrt: case Op::Vcmp: case Op::Vcmpe: case Op::VcvtFF:
            case Op::VcvtFI: case Op::VcvtIF:
                return vfp(x, i);
            case Op::Vldr: case Op::Vstr: case Op::Vldm: case Op::Vstm: case Op::VmovCoreSingle: case Op::VmovCoreScalar:
            case Op::VmovCore2Single: case Op::VmovCore2Double: case Op::Vmrs: case Op::Vmsr:
                return vfpTransfer(x, i);
            default: return generic(x, i);
        }
    }

    // Does this instruction end straight-line flow (no fall through)?
    bool ends(const Body& b, u32 addr, const Instr& i) const {
        if (i.op == Op::Undefined) return true;
        if (b.switchCalls.count(addr)) return true;
        if (i.cond != 14) return false;
        return i.op == Op::B || i.op == Op::Bx || i.op == Op::Bkpt || i.op == Op::Udf || writesPc(i);
    }

    std::string function(const Body& b, std::set<u32>& externs) {
        const u32 mode = b.thumb ? 1 : 0, key = b.entry | mode;
        // Every place where the straight-line order is broken needs a label.
        std::set<u32> labels = b.labels;
        for (auto it = b.code.begin(); it != b.code.end(); ++it) {
            const u32 next = it->first + it->second.size;
            auto n = std::next(it);
            if (!ends(b, it->first, it->second) && b.code.count(next) && (n == b.code.end() || n->first != next)) labels.insert(next);
        }
        for (auto it = labels.begin(); it != labels.end();) it = b.code.count(*it) ? std::next(it) : labels.erase(it);

        std::string s = "void " + fname(key) + "(arm::Cpu& c) {\n    const u32 ret = c.r[14];\n";
        // The code is written in address order; blocks below the entry (branch targets) come first.
        if (!b.code.empty() && b.code.begin()->first != b.entry) s += fmt("    goto L_%08X;\n", b.entry);
        for (auto it = b.code.begin(); it != b.code.end(); ++it) {
            const u32 addr = it->first;
            const Instr& i = it->second;
            if (labels.count(addr)) {
                u32 n = 0;
                for (auto j = it; j != b.code.end() && (j == it || !labels.count(j->first)); ++j) n++;
                s += fmt("L_%08X: arm::tick(c, %u);\n", addr, n);
            }
            Ctx x{&b, addr, addr + i.size, addr + (b.thumb ? 4 : 8), b.thumb, &externs};
            std::string body = instruction(x, i);
            stats.instructions++;
            if (i.cond != 14) body = std::string("if (") + condExpr(i.cond) + ") { " + body + " }";
            // A patched instruction: both versions, picked by the patch's switch while the game runs.
            int patchId = -1;
            if (!b.thumb)
                if (const patches::Word* pw = patches::wordAt(im.bytes.data(), im.textAddr, im.bytes.size(), addr, patchId)) {
                    const Instr alt = arm::decodeArm(pw->replacement, addr);
                    std::string other = instruction(x, alt);
                    if (alt.cond != 14) other = std::string("if (") + condExpr(alt.cond) + ") { " + other + " }";
                    body = "if (patches::g_on[" + std::to_string(patchId) + "].load(std::memory_order_relaxed)) { " + other + " } else { " + body + " }";
                }
            s += "    " + body + "\n";
            if (ends(b, addr, i)) continue;
            // Falls through: to the next instruction of this function, into another function, or out of the code.
            const u32 next = addr + i.size;
            auto n = std::next(it);
            if (n != b.code.end() && n->first == next) continue;
            if (b.code.count(next)) s += fmt("    goto L_%08X;\n", next);
            else if (isFn(next | mode)) s += "    " + tailCall(x, next | mode) + "\n";
            else s += fmt("    c.r[15] = %s; goto dispatch;\n", hex(next).c_str());
        }
        s += "dispatch:\n    {\n        const u32 k = arm::pcKey(c);\n        if (k == ret) return;\n        switch (k) {\n";
        for (u32 l : labels) s += fmt("            case %s: goto L_%08X;\n", hex(l | mode).c_str(), l);
        s += "            default: break;\n        }\n        rt::jumpOut(c, ret);\n    }\n}\n\n";
        return s;
    }
};

bool writeFile(const fs::path& p, const std::string& s) {
#ifdef _WIN32
    FILE* f = _wfopen(p.c_str(), L"wb");
#else
    FILE* f = fopen(p.c_str(), "wb");
#endif
    if (!f) return false;
    const bool ok = fwrite(s.data(), 1, s.size(), f) == s.size();
    return fclose(f) == 0 && ok;
}

}  // namespace

bool generate(const Image& im, const Analysis& an, const fs::path& dir, CodegenStats& stats, std::string& error) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    for (auto& e : fs::directory_iterator(dir, ec))
        if (e.path().extension() == ".cpp") fs::remove(e.path(), ec);
    Gen g(im, an);
    const char* header =
        "// Made by gmrecomp from the player's own copy of the game. Not part of the source code; never commit or share.\n"
        "#include \"core/arm/rt.h\"\n#include \"core/patches.h\"\n\n";
    std::string body;
    std::set<u32> externs, defined;
    std::vector<u32> all;
    u32 file = 0, inFile = 0;
    auto flush = [&]() -> bool {
        if (body.empty()) return true;
        std::string decl;
        for (u32 k : externs) decl += "void " + fname(k) + "(arm::Cpu& c);\n";
        const bool ok = writeFile(dir / fmt("game_%03u.cpp", file).c_str(), header + decl + "\n" + body);
        body.clear();
        externs.clear();
        defined.clear();
        file++;
        inFile = 0;
        return ok;
    };
    for (const auto& [k, f] : an.functions) {
        if (f.rejected) continue;
        const u32 key = f.addr | (f.thumb ? 1 : 0);
        const Body b = g.walk(f.addr, f.thumb);
        defined.insert(key);
        body += g.function(b, externs);
        all.push_back(key);
        g.stats.functions++;
        inFile += u32(b.code.size());
        if (inFile >= 40000 && !flush()) {
            error = "Could not write the generated code.";
            return false;
        }
    }
    if (!flush()) {
        error = "Could not write the generated code.";
        return false;
    }
    // The table the engine looks functions up in, which the module hands to the program (module.h).
    std::string t = std::string("// Made by gmrecomp from the player's own copy of the game. Not part of the source code; never commit or share.\n") +
                    "#include \"core/arm/module.h\"\n\n";
    for (u32 k : all) t += "void " + fname(k) + "(arm::Cpu& c);\n";
    t += "\nextern const arm::FnEntry gm_table[] = {\n";
    for (u32 k : all) t += fmt("    {0x%08Xu, %s},\n", k, fname(k).c_str());
    t += fmt("};\nextern const size_t gm_tableCount = sizeof gm_table / sizeof *gm_table;\nextern const u64 gm_madeFrom = 0x%016llXull;\n",
             (unsigned long long)(im.codeHash ^ patches::tableId()));  // (with the patch table: older code is not used)
    if (!writeFile(dir / "functions.cpp", t)) {
        error = "Could not write the function table.";
        return false;
    }
    stats = g.stats;
    stats.files = file;
    return true;
}

}  // namespace recomp
