// Translates the PICA200 vertex shader program into HLSL, so the graphics card runs it. The PICA's flow control is
// structured enough to map onto HLSL blocks: calls are inlined, ifs and loops become if and for, forward jumps
// become an if around the skipped code. Programs that do anything else (backward jumps, geometry shader
// instructions) are not translated and stay on the CPU.
#include "core/gpu/shader_hlsl.h"

#include <cstdarg>
#include <algorithm>
#include <cstdlib>
#include <vector>

#include "core/gpu/pica.h"

namespace pica {

namespace {

std::string fmt(const char* f, ...) __attribute__((format(printf, 1, 2)));
std::string fmt(const char* f, ...) {
    char b[512];
    va_list ap;
    va_start(ap, f);
    vsnprintf(b, sizeof b, f, ap);
    va_end(ap);
    return b;
}

struct Translator {
    const ShaderState& s = g_vs;
    std::string out;
    bool ok = true;
    std::string why;
    void fail(const std::string& w) {
        if (ok) why = w;
        ok = false;
    }
    int depth = 0, loops = 0;

    std::string reg(u32 r, u32 rel) {
        if (r < 0x10) return fmt("v[%u]", r);
        if (r < 0x20) return fmt("r[%u]", r - 0x10);
        const u32 c = r - 0x20;
        switch (rel) {
            case 1: return fmt("c[clamp(%u + a0x, 0, 95)]", c);
            case 2: return fmt("c[clamp(%u + a0y, 0, 95)]", c);
            case 3: return fmt("c[clamp(%u + aL, 0, 95)]", c);
            default: return fmt("c[%u]", c);
        }
    }
    std::string src(u32 r, u32 rel, u32 sel, bool neg) {
        static const char kComp[4] = {'x', 'y', 'z', 'w'};
        std::string sw = ".";
        for (int k = 0; k < 4; k++) sw += kComp[(sel >> (6 - 2 * k)) & 3];
        return std::string(neg ? "-" : "") + reg(r, rel) + sw;
    }
    void store(u32 dest, u32 mask, const std::string& value) {
        static const char kComp[4] = {'x', 'y', 'z', 'w'};
        std::string m;
        for (int k = 0; k < 4; k++)
            if (mask & (8 >> k)) m += kComp[k];
        if (m.empty()) return;
        const std::string d = dest < 0x10 ? fmt("o[%u]", dest) : fmt("r[%u]", (dest - 0x10) & 15);
        out += fmt("%*s%s.%s = (%s).%s;\n", depth * 2 + 4, "", d.c_str(), m.c_str(), value.c_str(), m.c_str());
    }
    void line(const std::string& l) { out += std::string(size_t(depth * 2 + 4), ' ') + l + "\n"; }
    std::string condition(u32 ins) {
        const bool refX = ins >> 25 & 1, refY = ins >> 24 & 1;
        const std::string x = fmt("(cmpx == %s)", refX ? "true" : "false"), y = fmt("(cmpy == %s)", refY ? "true" : "false");
        switch (ins >> 22 & 3) {
            case 0: return "(" + x + " || " + y + ")";
            case 1: return "(" + x + " && " + y + ")";
            case 2: return x;
            default: return y;
        }
    }
    std::string boolUniform(u32 id) { return fmt("((bools.x >> %u) & 1)", id); }

    // Writes one arithmetic instruction.
    void rangeOne(u32 pc) {
        const int d = depth;
        depth--;  // range() adds one level
        range(pc, pc + 1);
        depth = d;
    }

    void range(u32 pc, u32 end) {
        if (++depth > 24) {
            fail("nested too deep");
            return;
        }
        while (ok && pc < end && pc < 4096) {
            const u32 ins = s.code[pc];
            const u32 op = ins >> 26;
            if (op >= 0x30) {  // mad, madi
                const bool inverted = op < 0x38;
                const u32 sw = s.swizzle[ins & 0x1F], rel = ins >> 22 & 3;
                const u32 s1 = ins >> 17 & 0x1F;
                u32 s2, s3, r2 = 0, r3 = 0;
                if (inverted) s2 = ins >> 12 & 0x1F, s3 = ins >> 5 & 0x7F, r3 = rel;
                else s2 = ins >> 10 & 0x7F, s3 = ins >> 5 & 0x1F, r2 = rel;
                store(ins >> 24 & 0x1F, sw & 15,
                      "pmul(" + src(s1, 0, sw >> 5 & 0xFF, sw >> 4 & 1) + ", " + src(s2, r2, sw >> 14 & 0xFF, sw >> 13 & 1) + ") + " +
                          src(s3, r3, sw >> 23 & 0xFF, sw >> 22 & 1));
                pc++;
                continue;
            }
            if (op < 0x20 || op == 0x2E || op == 0x2F) {
                const u32 sw = s.swizzle[ins & 0x7F], rel = ins >> 19 & 3;
                const bool inverted = op >= 0x18 && op <= 0x1B;
                u32 s1, s2, r1 = 0, r2 = 0;
                if (inverted) s1 = ins >> 14 & 0x1F, s2 = ins >> 7 & 0x7F, r2 = rel;
                else s1 = ins >> 12 & 0x7F, s2 = ins >> 7 & 0x1F, r1 = rel;
                const std::string a = src(s1, r1, sw >> 5 & 0xFF, sw >> 4 & 1), b = src(s2, r2, sw >> 14 & 0xFF, sw >> 13 & 1);
                const u32 dest = ins >> 21 & 0x1F, mask = sw & 15;
                switch (op) {
                    case 0x00: store(dest, mask, a + " + " + b); break;
                    case 0x01: store(dest, mask, "dot3(" + a + ", " + b + ").xxxx"); break;
                    case 0x02: store(dest, mask, "dot4(" + a + ", " + b + ").xxxx"); break;
                    case 0x03: case 0x18: store(dest, mask, "(dot3(" + a + ", " + b + ") + (" + b + ").w).xxxx"); break;
                    case 0x04: case 0x19: store(dest, mask, "float4(1.0, (" + a + ").y * (" + b + ").y, (" + a + ").z, (" + b + ").w)"); break;
                    case 0x05: store(dest, mask, "exp2((" + a + ").x).xxxx"); break;
                    case 0x06: store(dest, mask, "log2((" + a + ").x).xxxx"); break;
                    case 0x07:
                        line("{ float4 t = " + a + "; cmpx = t.x >= 0; cmpy = t.w >= 0;");
                        store(dest, mask, "float4(max(t.x, 0), clamp(t.y, -127.9961, 127.9961), max(t.z, 0), max(t.w, 0))");
                        line("}");
                        break;
                    case 0x08: store(dest, mask, "pmul(" + a + ", " + b + ")"); break;
                    case 0x09: case 0x1A: store(dest, mask, "float4((" + a + ") >= (" + b + "))"); break;
                    case 0x0A: case 0x1B: store(dest, mask, "float4((" + a + ") < (" + b + "))"); break;
                    case 0x0B: store(dest, mask, "floor(" + a + ")"); break;
                    case 0x0C: store(dest, mask, "pmax(" + a + ", " + b + ")"); break;
                    case 0x0D: store(dest, mask, "pmin(" + a + ", " + b + ")"); break;
                    case 0x0E: store(dest, mask, "(1.0 / (" + a + ").x).xxxx"); break;
                    case 0x0F: store(dest, mask, "rsqrt((" + a + ").x).xxxx"); break;
                    case 0x12:
                        if (mask & 8) line("a0x = (int)(" + a + ").x;");
                        if (mask & 4) line("a0y = (int)(" + a + ").y;");
                        break;
                    case 0x13: store(dest, mask, a); break;
                    case 0x2E: case 0x2F: {
                        static const char* const kOp[8] = {"==", "!=", "<", "<=", ">", ">=", "==", "=="};
                        const u32 ox = ins >> 24 & 7, oy = ins >> 21 & 7;
                        line(fmt("cmpx = %s(%s).x %s (%s).x;", ox >= 6 ? "true || " : "", a.c_str(), kOp[ox], b.c_str()));
                        line(fmt("cmpy = %s(%s).y %s (%s).y;", oy >= 6 ? "true || " : "", a.c_str(), kOp[oy], b.c_str()));
                        break;
                    }
                    default: break;
                }
                pc++;
                continue;
            }
            const u32 dst = ins >> 10 & 0xFFF, num = ins & 0xFF;
            switch (op) {
                case 0x21: pc++; break;
                case 0x22:
                    line("return;");
                    pc++;
                    if (depth == 1) {  // the end of the main program
                        depth--;
                        return;
                    }
                    break;
                case 0x20: case 0x23:
                    if (!loops) {
                        fail(fmt("break outside a loop at %u", pc));
                        return;
                    }
                    line(op == 0x20 ? std::string("break;") : "if (" + condition(ins) + ") break;");
                    pc++;
                    break;
                case 0x24: case 0x25: case 0x26:
                    if (op == 0x25) line("if (" + condition(ins) + ") {");
                    else if (op == 0x26) line("if (" + boolUniform(ins >> 22 & 15) + ") {");
                    else line("{");
                    range(dst, dst + num);
                    line("}");
                    pc++;
                    break;
                case 0x27: case 0x28: {
                    const std::string c = op == 0x27 ? boolUniform(ins >> 22 & 15) : condition(ins);
                    if (dst <= pc) {
                        fail(fmt("if backwards at %u", pc));
                        return;
                    }
                    line("if (" + c + ") {");
                    range(pc + 1, dst);
                    line("} else {");
                    range(dst, dst + num);
                    line("}");
                    pc = dst + num;
                    break;
                }
                case 0x29: {
                    const u32 k = ins >> 22 & 3;
                    if (dst < pc) {
                        fail(fmt("loop backwards at %u", pc));
                        return;
                    }
                    line(fmt("aL = iu[%u].y; [loop] for (int it%d = 0; it%d <= iu[%u].x; it%d++) {", k, depth, depth, k, depth));
                    loops++;
                    range(pc + 1, dst + 1);
                    loops--;
                    line(fmt("    aL += iu[%u].z;", k));
                    line("}");
                    pc = dst + 1;
                    break;
                }
                case 0x2C: case 0x2D: {
                    // A forward jump inside the current block: an if around the code it skips.
                    if (dst <= pc || dst > end) {
                        fail(fmt("jump at %u to %u outside the block %u", pc, dst, end));
                        return;
                    }
                    const std::string jump = op == 0x2C ? condition(ins) : fmt("(%s == %u)", boolUniform(ins >> 22 & 15).c_str(), (num & 1) ? 0u : 1u);
                    line("if (!" + jump + ") {");
                    range(pc + 1, dst);
                    line("}");
                    pc = dst;
                    break;
                }
                default:  // emit, setemit: geometry shaders
                    fail(fmt("instruction %02X at %u", op, pc));
                    return;
            }
        }
        depth--;
    }
};

// The general translation: the program in basic blocks, run by a loop over a program counter with the PICA's call
// stack (calls, ifs and loops are frames that end at an address). Handles every jump; the entry point is a uniform,
// so one translation serves all of a program's entry points.
struct BlockTranslator : Translator {
    std::string run(u32 codeEnd) {
        std::vector<bool> leader(codeEnd + 2, false);
        auto mark = [&](u32 a) {
            if (a <= codeEnd) leader[a] = true;
        };
        mark(0);
        for (u32 pc = 0; pc < codeEnd; pc++) {
            const u32 ins = s.code[pc], op = ins >> 26;
            if (op < 0x20 || op >= 0x2E || op == 0x21) continue;
            const u32 dst = ins >> 10 & 0xFFF, num = ins & 0xFF;
            mark(pc + 1);
            switch (op) {
                case 0x24: case 0x25: case 0x26: case 0x27: case 0x28: mark(dst), mark(dst + num); break;
                case 0x29: mark(dst + 1); break;
                case 0x2C: case 0x2D: mark(dst); break;
                default: break;
            }
        }
        out.clear();
        line("int ip = iu[0].w;");
        line("int sp = 0;");
        line("bool done = false;");
        line("int fEnd[8], fRet[8], fStart[8];");
        line("int fRep[8], fInc[8];");
        line("int fLoop[8];");
        line("[unroll] for (int fi = 0; fi < 8; fi++) { fEnd[fi] = -1; fRet[fi] = 0; fStart[fi] = 0; fRep[fi] = 0; fInc[fi] = 0; fLoop[fi] = 0; }");
        line("[loop] for (int guard = 0; guard < 4096; guard++) {");
        line("    [unroll] for (int fr = 0; fr < 3; fr++) {  // frames that end here (several can end at once)");
        line("        int top = max(sp - 1, 0);");
        line("        if (sp > 0 && ip == fEnd[top]) {");
        line("            bool again = false;");
        line("            if (fLoop[top] != 0) {");
        line("                aL += fInc[top];");
        line("                if (fRep[top] != 0) { fRep[top] = fRep[top] - 1; ip = fStart[top]; again = true; }");
        line("            }");
        line("            if (!again) { ip = fRet[top]; sp = sp - 1; }");
        line("        }");
        line("    }");
        line("    switch (ip) {");
        depth += 2;
        u32 start = 0;
        for (u32 pc = 1; pc <= codeEnd; pc++) {
            if (pc != codeEnd && !leader[pc]) continue;
            block(start, pc);
            start = pc;
        }
        depth -= 2;
        line("    default: done = true; break;");
        line("    }");
        line("    if (done) break;");
        line("}");
        return out;
    }

    void push(const std::string& end, const std::string& ret, bool loop, const std::string& start = "0", const std::string& rep = "0",
              const std::string& inc = "0") {
        line("if (sp < 8) { int at = min(sp, 7); fEnd[at] = " + end + "; fRet[at] = " + ret + "; fLoop[at] = " + (loop ? "1" : "0") +
             "; fStart[at] = " + start + "; fRep[at] = " + rep + "; fInc[at] = " + inc + "; sp = sp + 1; }");
    }

    void block(u32 from, u32 to) {
        line(fmt("case %u: {", from));
        depth++;
        bool flowed = false;
        for (u32 pc = from; pc < to; pc++) {
            const u32 ins = s.code[pc], op = ins >> 26;
            if (op < 0x20 || op >= 0x2E || op == 0x21) {
                if (op != 0x21) rangeOne(pc);
                continue;
            }
            const u32 dst = ins >> 10 & 0xFFF, num = ins & 0xFF;
            const std::string next = fmt("%u", pc + 1);
            flowed = true;
            switch (op) {
                case 0x22: line("done = true;"); break;
                case 0x20: case 0x23:
                    line(op == 0x23 ? "if (" + condition(ins) + ") {" : std::string("{"));
                    line("    [unroll] for (int fb = 0; fb < 8; fb++) if (sp > 0 && fLoop[max(sp - 1, 0)] == 0) sp = sp - 1;");
                    line("    if (sp > 0) { ip = fRet[max(sp - 1, 0)]; sp = sp - 1; } else done = true;");
                    line("} else ip = " + next + ";");
                    break;
                case 0x24:
                    push(fmt("%u", dst + num), next, false);
                    line(fmt("ip = %u;", dst));
                    break;
                case 0x25: case 0x26: {
                    const std::string c = op == 0x25 ? condition(ins) : boolUniform(ins >> 22 & 15);
                    line("if (" + c + ") {");
                    depth++;
                    push(fmt("%u", dst + num), next, false);
                    line(fmt("ip = %u;", dst));
                    depth--;
                    line("} else ip = " + next + ";");
                    break;
                }
                case 0x27: case 0x28: {
                    const std::string c = op == 0x27 ? boolUniform(ins >> 22 & 15) : condition(ins);
                    line("if (" + c + ") {");
                    depth++;
                    push(fmt("%u", dst), fmt("%u", dst + num), false);
                    line("ip = " + next + ";");
                    depth--;
                    line("} else {");
                    depth++;
                    push(fmt("%u", dst + num), fmt("%u", dst + num), false);
                    line(fmt("ip = %u;", dst));
                    depth--;
                    line("}");
                    break;
                }
                case 0x29: {
                    const u32 k = ins >> 22 & 3;
                    line(fmt("aL = iu[%u].y;", k));
                    push(fmt("%u", dst + 1), fmt("%u", dst + 1), true, next, fmt("iu[%u].x", k), fmt("iu[%u].z", k));
                    line("ip = " + next + ";");
                    break;
                }
                case 0x2C: line("ip = " + condition(ins) + fmt(" ? %u : ", dst) + next + ";"); break;
                case 0x2D: line(fmt("ip = (%s == %u) ? %u : ", boolUniform(ins >> 22 & 15).c_str(), (num & 1) ? 0u : 1u, dst) + next + ";"); break;
                default: line("done = true;"); break;  // geometry shader instructions
            }
            break;
        }
        if (!flowed) line(fmt("ip = %u;", to));
        depth--;
        line("} break;");
    }
};

}  // namespace

bool translateVertexShader(std::string& body) {
    BlockTranslator t;
    body = t.run(std::min<u32>(shaderCodeEnd() + 1, 4096));
    if (!t.ok) logf("gpu: vertex shader translation: %s", t.why.c_str());
    return t.ok;
}

u64 vertexShaderKey() {
    u64 h = 1469598103934665603ull;
    const u32 end = std::min<u32>(shaderCodeEnd() + 1, 4096);
    for (u32 pc = 0; pc < end; pc++) h = (h ^ g_vs.code[pc]) * 1099511628211ull;
    for (u32 k = 0; k < 128; k++) h = (h ^ g_vs.swizzle[k]) * 1099511628211ull;
    return h;
}

}  // namespace pica
