// Runs ARM11 instructions one at a time from the decoder's description. This is the reference for the code
// generator (both must give the same result for every instruction) and runs code the recompiler did not find.
#pragma once

#include "core/arm/cpu.h"
#include "core/arm/decoder.h"

namespace arm {

// What the interpreter cannot do by itself; the kernel fills these in.
struct Env {
    void (*svc)(Cpu&, u32 number) = nullptr;
    // An instruction that stops the thread: undefined, bkpt (the game's assertion traps), or one a game
    // program cannot use. r15 still points at it.
    void (*fault)(Cpu&, const Instr&, u32 addr, const char* why) = nullptr;
};
extern Env g_env;

// Executes the instruction at r15 and moves r15 on. Returns true for a call (bl, blx) that was taken.
bool step(Cpu& c);
// Executes an already decoded instruction found at addr. r15 must already hold the next address.
#ifdef GM_GAME_MODULE
extern void (*g_execute)(Cpu& c, const Instr& i, u32 addr);  // the program's, set when the module is bound
inline void execute(Cpu& c, const Instr& i, u32 addr) { g_execute(c, i, addr); }
#else
void execute(Cpu& c, const Instr& i, u32 addr);
#endif
bool conditionPassed(const Cpu& c, u8 cond);

}  // namespace arm
