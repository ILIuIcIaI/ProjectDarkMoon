#include "core/fiber.h"

#ifdef _WIN32
#include <windows.h>

namespace fiber {

namespace {
struct Start {
    void (*entry)(void*);
    void* arg;
};
void CALLBACK trampoline(void* p) {
    Start s = *static_cast<Start*>(p);
    delete static_cast<Start*>(p);
    s.entry(s.arg);
}
thread_local Handle t_main = nullptr;
}  // namespace

Handle current() {
    if (!t_main) {
        t_main = IsThreadAFiber() ? GetCurrentFiber() : ConvertThreadToFiber(nullptr);
    }
    return GetCurrentFiber();
}

Handle create(size_t stackSize, void (*entry)(void*), void* arg) {
    current();
    return CreateFiberEx(64 * 1024, stackSize, FIBER_FLAG_FLOAT_SWITCH, trampoline, new Start{entry, arg});
}

void switchTo(Handle f) { SwitchToFiber(f); }
void destroy(Handle f) { DeleteFiber(f); }

}  // namespace fiber

#else
#include <ucontext.h>

#include <cstdlib>

namespace fiber {

namespace {
struct Fiber {
    ucontext_t ctx;
    void* stack = nullptr;
    void (*entry)(void*) = nullptr;
    void* arg = nullptr;
};
thread_local Fiber t_main;
thread_local Fiber* t_current = nullptr;
void trampoline(unsigned lo, unsigned hi) {
    Fiber* f = reinterpret_cast<Fiber*>((uintptr_t(hi) << 32) | lo);
    f->entry(f->arg);
}
}  // namespace

Handle current() {
    if (!t_current) t_current = &t_main;
    return t_current;
}

Handle create(size_t stackSize, void (*entry)(void*), void* arg) {
    current();
    Fiber* f = new Fiber;
    f->stack = malloc(stackSize);
    f->entry = entry, f->arg = arg;
    getcontext(&f->ctx);
    f->ctx.uc_stack.ss_sp = f->stack;
    f->ctx.uc_stack.ss_size = stackSize;
    f->ctx.uc_link = nullptr;
    const uintptr_t p = uintptr_t(f);
    makecontext(&f->ctx, (void (*)())trampoline, 2, unsigned(p), unsigned(p >> 32));
    return f;
}

void switchTo(Handle h) {
    Fiber* from = t_current;
    t_current = static_cast<Fiber*>(h);
    swapcontext(&from->ctx, &t_current->ctx);
}

void destroy(Handle h) {
    Fiber* f = static_cast<Fiber*>(h);
    free(f->stack);
    delete f;
}

}  // namespace fiber
#endif
