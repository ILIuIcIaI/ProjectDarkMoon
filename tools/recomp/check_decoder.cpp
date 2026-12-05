// gmdecodecheck: compares the decoder with llvm-objdump on every instruction the recompiler found in the game.
//   gmdecodecheck <game folder> <marks.bin> <arm listing> <thumb listing>
// The listings are llvm-objdump -d --no-show-raw-insn of the text segment as one raw block at address 0, once with
// --triple=armv6k-none-eabi --mattr=+vfp2 and once with --triple=thumbv6k-none-eabi. Only mnemonics are compared
// (with condition, S and type suffixes). Prints each kind of difference with a count and the first example.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "core/arm/decoder.h"

namespace {

std::vector<u8> readAll(const char* path) {
    std::vector<u8> v;
    FILE* f = fopen(path, "rb");
    if (!f) return v;
    fseek(f, 0, SEEK_END);
    v.resize(size_t(ftell(f)));
    fseek(f, 0, SEEK_SET);
    if (fread(v.data(), 1, v.size(), f) != v.size()) v.clear();
    fclose(f);
    return v;
}

struct Diff {
    u32 count = 0, firstAddr = 0, firstWord = 0;
};

}  // namespace

int main(int argc, char** argv) {
    if (argc < 5) {
        fprintf(stderr, "usage: gmdecodecheck <game folder> <marks.bin> <arm listing> <thumb listing>\n");
        return 2;
    }
    const std::vector<u8> code = readAll((std::string(argv[1]) + "/code.bin").c_str()), marks = readAll(argv[2]);
    if (code.empty() || marks.empty()) {
        fprintf(stderr, "could not read code.bin or marks.bin\n");
        return 1;
    }
    constexpr u32 kBase = 0x100000;
    u32 total = 0, same = 0, conditionalBkpt = 0;
    std::map<std::string, Diff> diffs;
    for (int pass = 0; pass < 2; pass++) {
        const bool thumb = pass == 1;
        FILE* f = fopen(argv[3 + pass], "r");
        if (!f) {
            fprintf(stderr, "could not read %s\n", argv[3 + pass]);
            return 1;
        }
        char line[1024];
        while (fgets(line, sizeof line, f)) {
            unsigned off;
            char name[64];
            if (line[0] != ' ' || sscanf(line, " %x: %63s", &off, name) != 2) continue;
            if (off / 2 >= marks.size() || marks[off / 2] != (thumb ? 2 : 1)) continue;
            if (off + 4 > code.size()) continue;
            arm::Instr in;
            u32 word;
            if (thumb) {
                const u16 a = u16(code[off] | code[off + 1] << 8), b = u16(code[off + 2] | code[off + 3] << 8);
                in = arm::decodeThumb(a, b, kBase + off);
                word = in.size == 4 ? u32(a) << 16 | b : a;
            } else {
                word = u32(code[off] | code[off + 1] << 8 | code[off + 2] << 16 | u32(code[off + 3]) << 24);
                in = arm::decodeArm(word, kBase + off);
            }
            total++;
            const std::string ours = arm::mnemonic(in);
            if (ours == name) {
                same++;
                continue;
            }
            if (!strcmp(name, "<unknown>") && in.op == arm::Op::Bkpt && in.cond != 14) {  // see decoder.cpp
                conditionalBkpt++;
                continue;
            }
            Diff& d = diffs[std::string(thumb ? "thumb " : "arm   ") + name + " | ours " + ours];
            if (d.count++ == 0) d.firstAddr = kBase + off, d.firstWord = word;
        }
        fclose(f);
    }
    std::vector<std::pair<std::string, Diff>> sorted(diffs.begin(), diffs.end());
    std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.second.count > b.second.count; });
    printf("%u instructions, %u the same (%.4f%%), %u conditional bkpt that LLVM does not accept, %zu kinds of difference\n", total,
           same, total ? 100.0 * same / total : 0.0, conditionalBkpt, sorted.size());
    for (const auto& [k, d] : sorted) printf("%8u  %-50s first at %08X: %08X\n", d.count, k.c_str(), d.firstAddr, d.firstWord);
    return 0;
}
