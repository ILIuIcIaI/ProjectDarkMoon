// Small corrections of the game's own code, each one switchable while the game runs. The recompiler compiles both
// the original and the corrected instructions and the generated code picks one by the switch; the interpreter
// runs whatever these functions wrote into the game's memory. A patch applies only where the game's code around it
// has the SHA-256 the patch expects, so another version of the game is never patched by mistake. The program holds
// no copy of the game's code: the words a patch replaces are taken from the game itself.
#pragma once
#include <atomic>

#include "common.h"

namespace patches {

enum Id {
    kFps60,  // the frame limiter waits for every VBlank: 60 even frames a second (the game measures its own time)
    kCount
};

// A word the patch replaces: where, and with what (the word it replaces is the game's).
struct Word {
    u32 addr, replacement;
};

// Switched on or off (the generated code reads these; a game module through a pointer to the program's, set when it is
// bound).
#ifdef GM_GAME_MODULE
extern std::atomic<bool>* g_on;
#else
extern std::atomic<bool> g_on[kCount];
#endif

// The patch's word at this address, when the game's code (text, loaded at textAddr, unpatched as code.bin has it)
// passes the patch's check.
const Word* wordAt(const u8* text, u32 textAddr, size_t size, u32 addr, int& id);
// Writes every patch's replacement words, or the game's own words they replace, into the loaded code, as switched (for
// the interpreter). The game's own words are kept from the first check that passes, made on freshly loaded code where
// they are still in place, and serve for the rest of the run: the check's SHA-256 pins them for any code that passes.
void applyToMemory(u8* text, u32 textAddr, size_t size);
// Switches a patch; with the game loaded at text, its words in memory follow.
void set(int id, bool on, u8* text = nullptr, u32 textAddr = 0, size_t size = 0);
// Changes whenever anything in the table but a name changes (addresses, check hash, words, order): mixed into the
// hash the compiled code is checked against, so code compiled with another table is not used. gmrecomp writes the id
// it was built with into that code, so after changing the table build gmrecomp again before running "gmrecomp --gen".
u64 tableId();
const char* name(int id);

}  // namespace patches
