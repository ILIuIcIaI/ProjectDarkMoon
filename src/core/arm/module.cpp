// The module's side of module.h. Compiled into every game module, never into the program: the module's own copies of
// what the generated code reads, and its two exports. Compiled with -DGM_KIT_HASH=<the program's kit hash>.
#include "core/arm/module.h"

#include "core/memory.h"
#include "core/patches.h"

#ifndef GM_KIT_HASH
#error "GM_KIT_HASH: the hash of the kit this module is compiled with"
#endif

namespace memory {
u8* g_base = nullptr;
}

namespace patches {
std::atomic<bool>* g_on = nullptr;
}

namespace arm {
Clock g_clock;
void (*g_preempt)(Cpu&) = nullptr;
bool g_limited = false;
Env g_env;
Fn (*g_lookup)(u32) = nullptr;
void (*g_call)(Cpu&, u32) = nullptr;
void (*g_execute)(Cpu&, const Instr&, u32) = nullptr;
}  // namespace arm

extern "C" __declspec(dllexport) const arm::ModuleInfo* gm_module_info() {
    static const arm::ModuleInfo info{arm::kModuleAbi, gm_madeFrom, GM_KIT_HASH, gm_table, gm_tableCount, &arm::g_clock};
    return &info;
}

extern "C" __declspec(dllexport) void gm_module_bind(const arm::ModuleHost* h) {
    memory::g_base = h->base;
    arm::g_env = *h->env;
    arm::g_preempt = h->preempt;
    arm::g_limited = h->limited;
    arm::g_call = h->call;
    arm::g_lookup = h->lookup;
    arm::g_execute = h->execute;
    patches::g_on = h->patchesOn;
}
