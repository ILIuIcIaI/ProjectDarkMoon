#include "core/patches.h"

#include <array>
#include <cstring>

#include "core/crypto.h"

namespace patches {

std::atomic<bool> g_on[kCount] = {true};

namespace {

constexpr int kWords = 2;      // words each patch replaces
constexpr u32 kMaxCheck = 16;  // checked words at most

struct Patch {
    const char* name;
    u32 checkAddr;     // the checked words start here
    u32 checkCount;    // how many words are checked; the replaced words are among them
    u8 checkHash[32];  // SHA-256 of the checked words as the game has them (European and American versions alike)
    Word words[kWords];
};

// The present function (0x117B8C) stores the VSync count it read before waiting instead of the one after, so
// the next frame never waits: the game draws two frames per VBlank with uneven time steps (about 5 and 12 ms) and
// only every second one is shown. Fixed: "cmp r1, r0" then "adc r4, r0, #0" stores count + 1 after a wait. The 12
// words from 0x117C88 are recognised by their SHA-256; the program holds no copy of them.
const Patch kPatches[kCount] = {
    {"60 FPS frame limiter",
     0x00117C88,
     12,
     {0x60, 0xCC, 0xD5, 0xB1, 0x04, 0xEC, 0xD4, 0xE5, 0xF1, 0x93, 0x87, 0xC6, 0xC1, 0x4A, 0x62, 0x3D,
      0x7B, 0x62, 0xB1, 0x2A, 0xBD, 0x54, 0x4F, 0x2C, 0xF5, 0xEB, 0xB0, 0x3D, 0x47, 0xD0, 0xF7, 0x15},
     {{0x00117CA0, 0xE1510000}, {0x00117CA4, 0xE2A04000}}},
};

// The game's own words that each patch replaces, kept from the first check in applyToMemory that passes (only the
// game's thread calls it) for the rest of the run, so switching a patch off can write them back.
u32 g_original[kCount][kWords];
bool g_haveOriginal[kCount];

// Whether the code has the patch's checked words, by their SHA-256. With the game's own words known (original), a
// word the patch has already replaced counts as the word it replaced; without them it does not, and the check fails.
bool matches(const Patch& p, const u8* text, u32 textAddr, size_t size, const u32* original) {
    if (p.checkCount > kMaxCheck || p.checkAddr < textAddr || p.checkAddr - textAddr + 4 * size_t(p.checkCount) > size) return false;
    u32 w[kMaxCheck];
    memcpy(w, text + (p.checkAddr - textAddr), 4 * size_t(p.checkCount));
    if (original)
        for (int j = 0; j < kWords; j++) {
            const u32 k = (p.words[j].addr - p.checkAddr) / 4;
            if (k < p.checkCount && w[k] == p.words[j].replacement) w[k] = original[j];
        }
    const std::array<u8, 32> h = crypto::sha256(w, 4 * size_t(p.checkCount));
    return memcmp(h.data(), p.checkHash, sizeof p.checkHash) == 0;
}

}  // namespace

const Word* wordAt(const u8* text, u32 textAddr, size_t size, u32 addr, int& id) {
    for (int i = 0; i < kCount; i++)
        for (const Word& w : kPatches[i].words)
            if (w.addr == addr && matches(kPatches[i], text, textAddr, size, nullptr)) {
                id = i;
                return &w;
            }
    return nullptr;
}

void applyToMemory(u8* text, u32 textAddr, size_t size) {
    for (int i = 0; i < kCount; i++) {
        const Patch& p = kPatches[i];
        if (!matches(p, text, textAddr, size, g_haveOriginal[i] ? g_original[i] : nullptr)) continue;
        if (!g_haveOriginal[i]) {
            // The first check passed with the game's own words in place: keep them. (Any later code that passes the
            // check has the same words there, as the SHA-256 covers them.)
            for (int j = 0; j < kWords; j++) memcpy(&g_original[i][j], text + (p.words[j].addr - textAddr), 4);
            g_haveOriginal[i] = true;
        }
        for (int j = 0; j < kWords; j++) {
            const u32 v = g_on[i] ? p.words[j].replacement : g_original[i][j];
            memcpy(text + (p.words[j].addr - textAddr), &v, 4);
        }
        logf("patch: %s %s", p.name, g_on[i] ? "on" : "off");
    }
}

void set(int id, bool on, u8* text, u32 textAddr, size_t size) {
    if (id < 0 || id >= kCount) return;
    g_on[id] = on;
    if (text) applyToMemory(text, textAddr, size);
}

// FNV-1a (64 bits) over the table, each value as four bytes, lowest first, in this order: the number of patches, then
// for each patch in table order its index (the generated code picks the switch by it), check address, number of
// checked words, the check hash (eight values of four of its bytes, in order), number of replaced words and for each
// of these its address and replacement word. Only numbers, never pointers, so every build gets the same id. The name
// is left out: the compiled code does not depend on it.
u64 tableId() {
    u64 h = 1469598103934665603ull;
    auto add = [&h](u32 v) {
        for (int k = 0; k < 4; k++) h = (h ^ ((v >> (8 * k)) & 0xFF)) * 1099511628211ull;
    };
    add(u32(kCount));
    for (int i = 0; i < kCount; i++) {
        const Patch& p = kPatches[i];
        add(u32(i));
        add(p.checkAddr);
        add(p.checkCount);
        for (size_t k = 0; k < sizeof p.checkHash; k += 4)
            add(u32(p.checkHash[k]) | u32(p.checkHash[k + 1]) << 8 | u32(p.checkHash[k + 2]) << 16 | u32(p.checkHash[k + 3]) << 24);
        add(u32(kWords));
        for (const Word& w : p.words) {
            add(w.addr);
            add(w.replacement);
        }
    }
    return h;
}

const char* name(int id) { return id >= 0 && id < kCount ? kPatches[id].name : "?"; }

}  // namespace patches
