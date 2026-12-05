#include "analyze.h"

#include "core/arm/decoder.h"

#include <algorithm>
#include <cstdarg>
#include <deque>
#include <set>

namespace recomp {

namespace {

std::vector<u8> readFile(const fs::path& p) {
    std::vector<u8> v;
#ifdef _WIN32
    FILE* f = _wfopen(p.c_str(), L"rb");
#else
    FILE* f = fopen(p.c_str(), "rb");
#endif
    if (!f) return v;
    u8 buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) v.insert(v.end(), buf, buf + n);
    fclose(f);
    return v;
}

std::string fmt(const char* f, ...) __attribute__((format(printf, 1, 2)));
std::string fmt(const char* f, ...) {
    char b[1024];
    va_list ap;
    va_start(ap, f);
    vsnprintf(b, sizeof b, f, ap);
    va_end(ap);
    return b;
}

s32 sext(u32 v, int bits) { return s32(v << (32 - bits)) >> (32 - bits); }
u32 armImmediate(u32 w) {
    const u32 imm = w & 0xFF, rot = ((w >> 8) & 15) * 2;
    return rot ? (imm >> rot) | (imm << (32 - rot)) : imm;
}
u64 key(u32 addr, bool thumb) { return u64(addr) << 1 | (thumb ? 1 : 0); }

// The walk over one image.
struct Walker {
    Analysis& a;
    const Image& im;
    std::set<u64> switchHelpers;  // Thumb functions that read a byte table placed after the call.
    std::deque<u64> pendingFunctions;
    std::deque<u64> blocks;  // Within the current function.
    Function* current = nullptr;
    // A pointer from the data is only a guess. While one is followed, every change is logged, and if the
    // guess does not decode cleanly as code, all of it is undone.
    bool tentative = false, failed = false;
    std::vector<std::pair<u32, u8>> undoMarks;
    std::vector<u64> undoFunctions;
    std::vector<u32> undoSvcs;
    u32 undoTables = 0, undoCases = 0;
    std::vector<u32> literals;  // Words loaded from literal pools, which may be function addresses.
    std::string firstFailure;

    u8& mark(u32 addr) { return a.marks[(addr - im.textAddr) >> 1]; }
    void setMark(u32 addr, u8 m) {
        u8& k = mark(addr);
        if (tentative) undoMarks.push_back({(addr - im.textAddr) >> 1, k});
        k = m;
    }
    void countSvc(u32 n) {
        a.svcs[n]++;
        if (tentative) undoSvcs.push_back(n);
    }
    bool markData(u32 addr, u32 size, Mark m) {
        if (!im.inText(addr)) return im.inImage(addr, size);
        for (u32 i = 0; i < size; i += 2) {
            if (!im.inText(addr + i)) break;
            const u8 k = mark(addr + i);
            if (k == kArm || k == kThumb) return false;
            if (k != m) setMark(addr + i, m);
        }
        return true;
    }
    void problem(const std::string& s) {
        if (tentative) {
            if (!failed) firstFailure = s;
            failed = true;
            return;
        }
        if (a.problems.size() < 400) a.problems.push_back(s);
    }

    void addFunction(u32 addr, bool thumb, bool fromPointer = false) {
        if (!im.inText(addr) || (!thumb && (addr & 3)) || (addr & 1)) {
            if (!fromPointer) problem(fmt("call to 0x%08X (%s) outside the code", addr, thumb ? "Thumb" : "ARM"));
            return;
        }
        auto [it, inserted] = a.functions.try_emplace(key(addr, thumb));
        if (!inserted) return;
        it->second.addr = addr;
        it->second.thumb = thumb;
        it->second.fromPointer = fromPointer || tentative;
        if (tentative) undoFunctions.push_back(key(addr, thumb));
        pendingFunctions.push_back(key(addr, thumb));
    }
    void addBlock(u32 addr, bool thumb) {
        if (!im.inText(addr)) {
            problem(fmt("branch to 0x%08X outside the code", addr));
            return;
        }
        blocks.push_back(key(addr, thumb));
    }

    // A preceding "cmp rM, #n" gives the size of a jump table indexed by rM. The compiler may schedule
    // other instructions in between, but none that write rM or branch.
    int armTableCount(u32 at, u32 rm, u32 cond) {
        for (u32 back = 4; back <= 64; back += 4) {
            if (!im.inText(at - back)) break;
            const u32 w = im.r32(at - back);
            if ((w & 0x0FF0F000) == 0x03500000 && ((w >> 16) & 15) == rm) {
                const u32 n = armImmediate(w);
                if (cond == 9) return int(n + 1);  // ls: index <= n
                if (cond == 3) return int(n);      // cc: index < n
                return -1;
            }
            if ((w & 0x0E000000) == 0x0A000000 || (w & 0x0FFFFFD0) == 0x012FFF10) break;  // a branch
            // Data processing or a load that writes rM ends the search.
            const bool dataProcessing = (w & 0x0C000000) == 0 && !((w & 0x0E000090) == 0x00000090);
            const bool load = (w & 0x0C100000) == 0x04100000;
            if ((dataProcessing && ((w >> 21) & 15) != 10 && ((w >> 21) & 15) != 11 && ((w >> 21) & 15) != 8 && ((w >> 21) & 15) != 9 &&
                 ((w >> 12) & 15) == rm) ||
                (load && ((w >> 12) & 15) == rm))
                break;
        }
        return -1;
    }
    // Without a cmp: the table runs as long as its entries are code addresses close to it.
    int tableByContent(u32 table, bool addresses) {
        int n = 0;
        for (u32 e = table; im.inText(e) && n < 1024; e += 4, n++) {
            const u32 v = im.r32(e);
            if (addresses) {
                if ((v & 3) || !im.inText(v) || v < table || v - table > 0x10000) break;
            } else if ((v & 0x0F000000) != 0x0A000000 || (v >> 28) != 0xE) {
                break;  // A branch table holds unconditional branches.
            }
        }
        return n;
    }

    // Decodes one ARM instruction. Returns false when the block ends here.
    bool stepArm(u32 at) {
        const u32 w = im.r32(at), cond = w >> 28, pc = at + 8;
        current->instructions++;
        if (arm::decodeArm(w, at).op == arm::Op::Undefined) {  // not a valid ARMv6K instruction: data, not code
            problem(fmt("0x%08X: undefined ARM instruction 0x%08X", at, w));
            return false;
        }
        if (cond == 0xF) {
            if ((w & 0x0E000000) == 0x0A000000) {  // blx imm
                addFunction(u32(pc + (sext(w & 0xFFFFFF, 24) << 2) + ((w >> 23) & 2)), true);
            }
            return true;
        }
        const bool always = cond == 0xE;
        if ((w & 0x0F000000) == 0x0F000000) {  // svc: the 3DS kernel only looks at the low byte, the SDK leaves the rest zero
            if (w & 0xFFFF00) {
                problem(fmt("0x%08X: svc 0x%06X", at, w & 0xFFFFFF));
                return false;
            }
            countSvc(w & 0xFF);
            return true;
        }
        if ((w & 0x0E000000) == 0x0A000000) {  // b, bl
            const u32 target = u32(pc + (sext(w & 0xFFFFFF, 24) << 2));
            if (w & 0x01000000) {
                addFunction(target, false);
                return true;
            }
            addBlock(target, false);
            return !always;
        }
        if ((w & 0x0FFFFFD0) == 0x012FFF10) {  // bx / blx register
            if (w & 0x20) return true;
            return !always;
        }
        if ((w & 0x0E100000) == 0x08100000 && (w & 0x8000)) return !always;  // ldm with pc
        if ((w & 0x0C100000) == 0x04100000) {  // ldr / ldrb
            const u32 rd = (w >> 12) & 15, rn = (w >> 16) & 15;
            const bool reg = w & 0x02000000, byte = w & 0x00400000, up = w & 0x00800000, pre = w & 0x01000000;
            if (rn == 15 && !reg && pre) {
                const u32 lit = up ? pc + (w & 0xFFF) : pc - (w & 0xFFF);
                if (!markData(lit & ~1u, byte ? 2 : 4, kLiteral)) problem(fmt("0x%08X: literal 0x%08X lies in code", at, lit));
                else if (!byte && !(lit & 3) && im.inImage(lit, 4)) literals.push_back(lit);
                if (rd == 15) {  // ldr pc, =target: a long jump
                    if (im.inImage(lit, 4)) {
                        const u32 t = im.r32(lit);
                        addFunction(t & ~1u, t & 1);
                    }
                    return !always;
                }
                return true;
            }
            if (rd == 15) {
                if (rn == 15 && reg && pre && ((w >> 4) & 0xFF) == 0x10 && ((w >> 5) & 3) == 0) {
                    // ldr pc, [pc, rM, lsl #2]: a table of addresses follows.
                    int n = armTableCount(at, w & 15, cond);
                    if (n <= 0) n = tableByContent(pc, true);
                    if (n <= 0 || n > 4096) {
                        current->indirectJumps = true;
                        problem(fmt("0x%08X: jump table of unknown size", at));
                        return !always;
                    }
                    a.switchTables++;
                    for (int i = 0; i < n; i++) {
                        const u32 e = pc + 4 * i;
                        if (!markData(e, 4, kTable)) break;
                        const u32 t = im.r32(e);
                        a.switchCases++;
                        if (t & 1) addFunction(t & ~1u, true);
                        else addBlock(t, false);
                    }
                    return !always;
                }
                if (!(rn == 13)) current->indirectJumps = true;  // ldr pc, [sp], #4 is a return
                return !always;
            }
            return true;
        }
        if ((w & 0x0E000090) == 0x00000090 && (w & 0x60) && (w & 0x00400000) && ((w >> 16) & 15) == 15 && (w & 0x01000000)) {
            // ldrh / ldrsh / ldrsb / ldrd from a literal
            const u32 off = ((w >> 4) & 0xF0) | (w & 15);
            const u32 lit = (w & 0x00800000) ? pc + off : pc - off;
            const bool dbl = !(w & 0x00100000) && (w & 0x60) == 0x40;
            markData(lit & ~1u, dbl ? 8 : 4, kLiteral);
            return true;
        }
        if ((w & 0x0E100E00) == 0x0C100A00 && ((w >> 16) & 15) == 15) {  // vldr from a literal
            const u32 off = (w & 0xFF) * 4;
            const u32 lit = (w & 0x00800000) ? pc + off : pc - off;
            markData(lit, (w & 0x100) ? 8 : 4, kLiteral);
            return true;
        }
        if ((w & 0x0C000000) == 0 && ((w >> 12) & 15) == 15 && !((w & 0x02000090) == 0x90)) {
            const u32 op = (w >> 21) & 15;
            if (op >= 8 && op <= 11) return true;  // tst/teq/cmp/cmn
            const u32 rn = (w >> 16) & 15;
            if (op == 4 && rn == 15 && !(w & 0x02000000) && (w & 0xFF0) == 0x100) {
                // add pc, pc, rM, lsl #2: a table of branches follows.
                int n = armTableCount(at, w & 15, cond);
                if (n <= 0) n = tableByContent(pc, false);
                if (n <= 0 || n > 4096) {
                    current->indirectJumps = true;
                    problem(fmt("0x%08X: branch table of unknown size", at));
                    return !always;
                }
                a.switchTables++;
                for (int i = 0; i < n; i++) {
                    addBlock(pc + 4 * i, false);
                    a.switchCases++;
                }
                return !always;
            }
            // mov pc, lr and the like: returns or computed jumps.
            if (!(op == 13 && (w & 0x0200000F) == 14)) current->indirectJumps = true;
            return !always;
        }
        if ((w & 0x0FF000F0) == 0x07F000F0) {  // permanently undefined
            problem(fmt("0x%08X: undefined ARM instruction 0x%08X", at, w));
            return false;
        }
        return true;
    }

    // Decodes one Thumb instruction (ARMv6: Thumb-1 plus the bl/blx pair). Returns the size, or 0 when the
    // block ends here.
    int stepThumb(u32 at) {
        const u16 h = im.r16(at);
        const u32 pc = at + 4;
        current->instructions++;
        if (arm::decodeThumb(h, im.inText(at + 2) ? im.r16(at + 2) : 0, at).op == arm::Op::Undefined) {
            problem(fmt("0x%08X: undefined Thumb instruction 0x%04X", at, h));
            return 0;
        }
        if ((h & 0xF800) == 0xF000) {
            if (!im.inText(at + 2)) return 0;
            const u16 h2 = im.r16(at + 2);
            const s32 off = sext(h & 0x7FF, 11) * 4096 + (h2 & 0x7FF) * 2;
            if ((h2 & 0xF800) == 0xF800) {
                const u32 target = u32(pc + off);
                addFunction(target, true);
                if (switchHelpers.count(key(target, true))) {
                    // The byte table after the call: count, then count + 1 offsets in halfwords (the last is the default).
                    const u32 table = at + 4;
                    const u32 n = im.r16(table) & 0xFF;
                    if (!markData(table & ~1u, ((n + 2) + 1) & ~1u, kTable)) problem(fmt("0x%08X: switch table overlaps code", at));
                    a.switchTables++;
                    for (u32 i = 0; i <= n; i++) {
                        const u32 off8 = im.bytes[table + 1 + i - im.textAddr];
                        addBlock(table + 2 * off8, true);
                        a.switchCases++;
                    }
                    return 0;
                }
                return 4;
            }
            if ((h2 & 0xF800) == 0xE800 && !(h2 & 1)) {
                addFunction(u32(pc + off) & ~3u, false);
                return 4;
            }
            problem(fmt("0x%08X: broken Thumb bl", at));
            return 0;
        }
        if ((h & 0xF000) == 0xD000) {
            const u32 cond = (h >> 8) & 15;
            if (cond == 15) {
                countSvc(h & 0xFF);
                return 2;
            }
            if (cond == 14) {
                problem(fmt("0x%08X: undefined Thumb instruction 0x%04X", at, h));
                return 0;
            }
            addBlock(u32(pc + sext(h & 0xFF, 8) * 2), true);
            return 2;
        }
        if ((h & 0xF800) == 0xE000) {
            addBlock(u32(pc + sext(h & 0x7FF, 11) * 2), true);
            return 0;
        }
        if ((h & 0xF800) == 0xE800) {
            problem(fmt("0x%08X: Thumb blx suffix without prefix", at));
            return 0;
        }
        if ((h & 0xFF87) == 0x4700) {  // bx rM
            if (((h >> 3) & 15) == 15) addBlock((at + 4) & ~3u, false);  // bx pc: on to ARM code
            return 0;
        }
        if ((h & 0xFF00) == 0xBD00) return 0;  // pop {..., pc}
        if ((h & 0xF800) == 0x4800) {           // ldr rD, [pc, #imm]
            const u32 lit = (pc & ~3u) + (h & 0xFF) * 4;
            if (!markData(lit, 4, kLiteral)) problem(fmt("0x%08X: literal 0x%08X lies in code", at, lit));
            else if (im.inImage(lit, 4)) literals.push_back(lit);
            return 2;
        }
        if (((h & 0xFF00) == 0x4600 || (h & 0xFF00) == 0x4400) && (h & 0x87) == 0x87) {  // mov/add pc, rM
            current->indirectJumps = true;
            problem(fmt("0x%08X: Thumb computed jump", at));
            return 0;
        }
        return 2;
    }

    void walkFunction(u64 k) {
        current = &a.functions[k];
        blocks.clear();
        blocks.push_back(k);
        while (!blocks.empty() && !failed) {
            const u64 b = blocks.front();
            blocks.pop_front();
            u32 at = u32(b >> 1);
            const bool thumb = b & 1;
            while (im.inText(at) && !failed) {
                const u8 m = mark(at);
                if (m == kArm || m == kThumb) {
                    if ((m == kThumb) != thumb) problem(fmt("0x%08X: reached as %s and as %s", at, thumb ? "Thumb" : "ARM", thumb ? "ARM" : "Thumb"));
                    break;
                }
                if (m == kLiteral || m == kTable) {
                    problem(fmt("0x%08X: code runs into data", at));
                    break;
                }
                if (thumb) {
                    setMark(at, kThumb);
                    const int size = stepThumb(at);
                    if (size == 4 && im.inText(at + 2)) {
                        if (mark(at + 2) != kUnknown) problem(fmt("0x%08X: Thumb bl overlaps", at));
                        setMark(at + 2, kThumb);
                    }
                    if (size == 0) break;
                    at += size;
                } else {
                    if (at & 3) break;
                    if (im.inText(at + 2) && mark(at + 2) != kUnknown) {
                        problem(fmt("0x%08X: ARM instruction overlaps", at));
                        break;
                    }
                    setMark(at, kArm);
                    if (im.inText(at + 2)) setMark(at + 2, kArm);
                    if (!stepArm(at)) break;
                    at += 4;
                }
            }
        }
    }

    void drain() {
        while (!pendingFunctions.empty() && !failed) {
            const u64 k = pendingFunctions.front();
            pendingFunctions.pop_front();
            walkFunction(k);
        }
    }
};

// ARMCC's Thumb switch helper: it takes the return address as the table that follows the call.
//   push {r4, r5}; mov r4, lr; subs r4, #1; ldrb r5, [r4]   (and close variants)
bool looksLikeSwitchHelper(const Image& im, u32 addr) {
    if (!im.inText(addr + 8)) return false;
    const u16 h0 = im.r16(addr), h1 = im.r16(addr + 2), h2 = im.r16(addr + 4);
    const bool pushes = (h0 & 0xFF00) == 0xB400;
    const bool movLr = (h1 & 0xFF78) == 0x4670;  // mov rD, lr
    const bool movLr0 = (h0 & 0xFF78) == 0x4670;
    if (pushes && movLr && ((h2 & 0xFF00) == 0x3800 || (h2 & 0xF800) == 0x0800 || (h2 & 0xFFC0) == 0x1E40)) return true;
    if (movLr0 && ((h1 & 0xFF00) == 0x3800 || (h1 & 0xF800) == 0x0800 || (h1 & 0xFFC0) == 0x1E40)) return true;
    return false;
}

}  // namespace

bool Image::load(const fs::path& code, const fs::path& exheader, std::string& error) {
    const std::vector<u8> c = readFile(code), x = readFile(exheader);
    if (c.empty() || x.size() < 0x40) {
        error = "code.bin or exheader.bin is missing. Import the game first.";
        return false;
    }
    textAddr = rd32(&x[0x10]);
    const u32 textPages = rd32(&x[0x14]);
    textSize = rd32(&x[0x18]);
    roAddr = rd32(&x[0x20]);
    const u32 roPages = rd32(&x[0x24]);
    roSize = rd32(&x[0x28]);
    dataAddr = rd32(&x[0x30]);
    dataSize = rd32(&x[0x38]);
    if (roAddr != textAddr + textPages * 0x1000 || dataAddr != roAddr + roPages * 0x1000) {
        error = "The segments are not laid out one after the other.";
        return false;
    }
    bytes.assign(c.begin(), c.end());
    codeHash = 1469598103934665603ull;
    for (u8 b : c) codeHash = (codeHash ^ b) * 1099511628211ull;
    bytes.resize(size_t(dataAddr - textAddr) + dataSize, 0);
    return true;
}

void Analysis::run(const Image& im) {
    image = &im;
    std::set<u64> helpers;
    // Two rounds: the first finds the Thumb switch helpers, the second knows the tables after their calls.
    for (int round = 0; round < 3; round++) {
        marks.assign((im.textSize + 1) / 2, kUnknown);
        functions.clear();
        svcs.clear();
        problems.clear();
        switchTables = switchCases = 0;
        acceptedSeeds = rejectedSeeds = 0;
        std::set<u64> rejected;
        Walker w{*this, im, {}, {}, {}};
        w.switchHelpers = helpers;
        w.addFunction(im.textAddr, false);
        w.drain();
        knownEntriesUsed = 0;
        for (u32 e : knownEntries) {
            const u32 addr = e & ~1u;
            const bool thumb = e & 1;
            if (!im.inText(addr) || (!thumb && (addr & 3))) continue;
            const u8 m = marks[(addr - im.textAddr) >> 1];
            if (m != kUnknown && m != (thumb ? kThumb : kArm)) continue;  // data, or code of the other mode
            w.addFunction(addr, thumb, true);
            knownEntriesUsed++;
        }
        w.drain();
        std::map<std::string, u32> failures;
        auto seed = [&](u32 p) {
            if (!im.inText(p & ~1u)) return;
            const bool thumb = p & 1;
            const u32 addr = p & ~1u;
            if (!thumb && (addr & 3)) return;
            const u8 m = marks[(addr - im.textAddr) >> 1];
            if (m != kUnknown) return;  // Already code (or data).
            if (rejected.count(key(addr, thumb))) return;
            w.tentative = true;
            w.failed = false;
            w.undoMarks.clear();
            w.undoFunctions.clear();
            w.undoSvcs.clear();
            const size_t literalsBefore = w.literals.size();
            w.undoTables = switchTables;
            w.undoCases = switchCases;
            w.addFunction(addr, thumb, true);
            w.drain();
            if (w.failed) {
                for (auto it = w.undoMarks.rbegin(); it != w.undoMarks.rend(); ++it) marks[it->first] = it->second;
                for (u64 k : w.undoFunctions) functions.erase(k);
                for (u32 n : w.undoSvcs)
                    if (--svcs[n] == 0) svcs.erase(n);
                switchTables = w.undoTables;
                switchCases = w.undoCases;
                w.pendingFunctions.clear();
                w.literals.resize(literalsBefore);
                rejected.insert(key(addr, thumb));
                rejectedSeeds++;
                // Group the reasons by kind, without the addresses.
                std::string kind = w.firstFailure;
                const size_t colon = kind.find(": ");
                if (colon != std::string::npos && kind.rfind("0x", 0) == 0) kind = kind.substr(colon + 2);
                for (size_t at = kind.find("0x"); at != std::string::npos; at = kind.find("0x", at + 2))
                    for (size_t k = at + 2; k < kind.size() && isxdigit((unsigned char)kind[k]); k++) kind[k] = 'x';
                failures[kind.substr(0, 40)]++;
            } else {
                acceptedSeeds++;
            }
            w.tentative = false;
            w.failed = false;
        };
        // Function pointers in the read-only data and the data: vtables, callbacks, tables of handlers.
        for (u32 at = im.roAddr; at + 4 <= im.dataAddr + im.dataSize; at += 4)
            if (im.inImage(at, 4)) seed(im.r32(at));
        // Addresses loaded from the literal pools of the code found so far, until nothing new turns up.
        for (size_t i = 0; i < w.literals.size(); i++) seed(im.r32(w.literals[i]));
        // Addresses in the data that lives inside the code segment (tables, constructor lists).
        for (u32 at = im.textAddr; at + 4 <= im.textAddr + im.textSize; at += 4)
            if (marks[(at - im.textAddr) >> 1] == kUnknown) seed(im.r32(at));
        for (size_t i = 0; i < w.literals.size(); i++) seed(im.r32(w.literals[i]));
        // Functions that nothing found yet: the compiler places them back to back, so code that follows
        // the end of a function and decodes cleanly is tried as one.
        acceptedGapSeeds = 0;
        for (bool progress = true; progress;) {
            progress = false;
            for (u32 at = im.textAddr; at + 4 <= im.textAddr + im.textSize; at += 4) {
                const size_t i = (at - im.textAddr) >> 1;
                if (marks[i] != kUnknown) continue;
                // At the start of a gap, or anywhere at "push {..., lr}", the usual first instruction.
                const bool gapStart = i == 0 || marks[i - 1] != kUnknown;
                if (!gapStart && (im.r32(at) & 0xFFFF4000) != 0xE92D4000) continue;
                const u32 before = acceptedSeeds;
                seed(at);
                if (acceptedSeeds != before) {
                    acceptedGapSeeds++;
                    progress = true;
                    for (size_t j = 0; j < w.literals.size(); j++) seed(im.r32(w.literals[j]));
                }
            }
        }
        failureKinds.assign(failures.begin(), failures.end());
        std::set<u64> found;
        for (const auto& [k, f] : functions)
            if (f.thumb && looksLikeSwitchHelper(im, f.addr)) found.insert(k);
        thumbSwitchHelpers = u32(found.size());
        if (found == helpers) break;
        helpers = found;
    }
}

std::string Analysis::report() const {
    const Image& im = *image;
    std::string r;
    u32 arm = 0, thumb = 0, pointerOnly = 0, indirect = 0;
    u64 armInstr = 0, thumbInstr = 0;
    for (const auto& [k, f] : functions) {
        (f.thumb ? thumb : arm)++;
        (f.thumb ? thumbInstr : armInstr) += f.instructions;
        pointerOnly += f.fromPointer;
        indirect += f.indirectJumps;
    }
    u64 count[5] = {};
    for (u8 m : marks) count[m] += 2;
    // Unknown bytes that are only zero or padding are not missing code.
    u64 zero = 0;
    std::vector<std::pair<u32, u32>> gaps;
    for (size_t i = 0; i < marks.size();) {
        if (marks[i] != kUnknown) {
            i++;
            continue;
        }
        size_t j = i;
        bool allZero = true;
        while (j < marks.size() && marks[j] == kUnknown) {
            allZero &= im.r16(im.textAddr + u32(j) * 2) == 0;
            j++;
        }
        const u32 size = u32(j - i) * 2;
        if (allZero) zero += size;
        else gaps.push_back({im.textAddr + u32(i) * 2, size});
        i = j;
    }
    const double total = im.textSize;
    r += fmt("text 0x%08X %u KB, rodata 0x%08X %u KB, data 0x%08X %u KB\n", im.textAddr, im.textSize / 1024, im.roAddr,
             im.roSize / 1024, im.dataAddr, im.dataSize / 1024);
    r += fmt("functions: %u ARM (%llu instructions), %u Thumb (%llu instructions); %u found only through pointers\n", arm,
             (unsigned long long)armInstr, thumb, (unsigned long long)thumbInstr, pointerOnly);
    r += fmt("text: ARM %.2f%%, Thumb %.2f%%, literals %.2f%%, tables %.2f%%, zero %.2f%%, unknown %.2f%% in %zu gaps\n",
             100 * count[kArm] / total, 100 * count[kThumb] / total, 100 * count[kLiteral] / total, 100 * count[kTable] / total,
             100 * zero / total, 100 * (count[kUnknown] - zero) / total, gaps.size());
    r += fmt("pointer candidates: %u accepted as code (%u of them where other code ends or a push starts), %u rejected\n", acceptedSeeds,
             acceptedGapSeeds, rejectedSeeds);
    for (const auto& [kind, n] : failureKinds) r += fmt("  rejected for %s: %u\n", kind.c_str(), n);
    r += fmt("switch tables: %u with %u cases; Thumb switch helpers: %u; functions with computed jumps: %u\n", switchTables,
             switchCases, thumbSwitchHelpers, indirect);
    r += "system calls:";
    for (const auto& [n, c] : svcs) r += fmt(" %02X(%u)", n, c);
    r += "\n";
    std::sort(gaps.begin(), gaps.end(), [](auto& x, auto& y) { return x.second > y.second; });
    r += "largest unknown gaps:\n";
    for (size_t i = 0; i < gaps.size() && i < 25; i++) r += fmt("  0x%08X %6u bytes\n", gaps[i].first, gaps[i].second);
    r += fmt("problems (%zu):\n", problems.size());
    for (size_t i = 0; i < problems.size() && i < 40; i++) r += "  " + problems[i] + "\n";
    return r;
}

bool Analysis::writeFunctions(const fs::path& path) const {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
#ifdef _WIN32
    FILE* f = _wfopen(path.c_str(), L"wb");
#else
    FILE* f = fopen(path.c_str(), "wb");
#endif
    if (!f) return false;
    for (const auto& [k, fn] : functions)
        fprintf(f, "%08X %s %u%s%s\n", fn.addr, fn.thumb ? "thumb" : "arm", fn.instructions, fn.fromPointer ? " pointer" : "",
                fn.indirectJumps ? " indirect" : "");
    return fclose(f) == 0;
}

bool Analysis::writeMarks(const fs::path& path) const {
#ifdef _WIN32
    FILE* f = _wfopen(path.c_str(), L"wb");
#else
    FILE* f = fopen(path.c_str(), "wb");
#endif
    if (!f) return false;
    fwrite(marks.data(), 1, marks.size(), f);
    return fclose(f) == 0;
}

std::vector<u32> foundEntries(const fs::path& recompFolder, u64 codeHash) {
    const std::vector<u32> builtIn = builtInEntries(codeHash);
    std::set<u32> entries(builtIn.begin(), builtIn.end());
    const fs::path file = recompFolder / fmt("entries-%016llX.txt", (unsigned long long)codeHash);
#ifdef _WIN32
    FILE* f = _wfopen(file.c_str(), L"r");
#else
    FILE* f = fopen(file.c_str(), "r");
#endif
    if (f) {
        unsigned a = 0;
        unsigned long long n = 0;
        while (fscanf(f, "%x %llu", &a, &n) == 2) entries.insert(a);
        fclose(f);
    }
    return {entries.begin(), entries.end()};
}

}  // namespace recomp
