// A small version of the 3DS kernel, enough for one game: the memory map, threads (each on its own fiber, with
// the 3DS scheduling rules: the highest priority ready thread runs), the synchronisation objects, the system
// calls and the IPC to the system services, which are written in C++ (see services.h).
#pragma once

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "common.h"
#include "core/arm/cpu.h"
#include "core/fiber.h"

namespace kernel {

constexpr u64 kTicksPerSecond = 268111856;  // ARM11 clock
constexpr u32 kResultTimeout = 0x09401BFE;

struct Thread;

enum class Kind { Thread, Event, Mutex, Semaphore, Timer, Arbiter, SharedMemory, Session, Port, Process, ResourceLimit };

struct Object {
    Kind kind;
    std::string name;
    std::vector<Thread*> waiters;  // Threads waiting on this object.
    explicit Object(Kind k, std::string n = {}) : kind(k), name(std::move(n)) {}
    virtual ~Object() = default;
    // For objects one can wait on: true while a wait by t would block. acquire() is the effect of a wait that
    // finished (an event resets, a mutex gets an owner, ...).
    virtual bool shouldWait(Thread*) { return true; }
    virtual void acquire(Thread*) {}
};
using ObjectPtr = std::shared_ptr<Object>;

struct Event : Object {
    u32 resetType;  // 0 one shot, 1 sticky, 2 pulse
    bool signaled = false;
    Event(u32 type, std::string n) : Object(Kind::Event, std::move(n)), resetType(type) {}
    bool shouldWait(Thread*) override { return !signaled; }
    void acquire(Thread*) override {
        if (resetType == 0) signaled = false;
    }
};

struct Semaphore : Object {
    s32 count, max;
    Semaphore(s32 c, s32 m, std::string n) : Object(Kind::Semaphore, std::move(n)), count(c), max(m) {}
    bool shouldWait(Thread*) override { return count <= 0; }
    void acquire(Thread*) override { count--; }
};

struct Mutex : Object {
    Thread* owner = nullptr;
    u32 lockCount = 0;
    explicit Mutex(std::string n) : Object(Kind::Mutex, std::move(n)) {}
    bool shouldWait(Thread* t) override { return owner && owner != t; }
    void acquire(Thread* t) override {
        owner = t;
        lockCount++;
    }
};

struct SharedMemory : Object {
    u32 size = 0;
    u32 address = 0;  // Where the game's memory for it is; 0 until mapped (for blocks a service made).
    explicit SharedMemory(u32 s, std::string n) : Object(Kind::SharedMemory, std::move(n)), size(s) {}
};

struct Service;
struct Session : Object {
    std::shared_ptr<Service> service;
    explicit Session(std::shared_ptr<Service> s);
};

enum class ThreadState { Ready, Running, Waiting, Dead };
enum class WaitKind { None, Sync, Sleep, Arbiter };

struct Thread : Object {
    arm::Cpu cpu;
    fiber::Handle fib = nullptr;
    s32 priority = 0x30;
    u32 id = 0;
    u32 slot = 0;  // TLS slot
    ThreadState state = ThreadState::Ready;
    u64 order = 0;  // Among threads of one priority the lowest runs first.
    WaitKind waitKind = WaitKind::None;
    std::vector<ObjectPtr> waitObjects;
    bool waitAll = false;
    u64 wakeAt = ~0ull;
    u32 arbiterAddr = 0;
    Object* arbiter = nullptr;
    u32 wakeResult = 0;
    s32 wakeIndex = -1;
    Thread() : Object(Kind::Thread) {}
    bool shouldWait(Thread*) override { return state != ThreadState::Dead; }
};

struct Options {
    bool traceSvc = false;
    bool traceIpc = false;
    fs::path dataFolder;  // saves go here; empty: the parent of the game folder
    u8 language = 1;  // 0 Japanese, 1 English, 2 French, 3 German, 4 Italian, 5 Spanish, 8 Dutch, 9 Portuguese, 10 Russian, 11 Korean
    u8 region = 2;    // set at boot from the game: 0 Japan, 1 America, 2 Europe, 5 Korea
};
// FNV-1a hash of the loaded game's code.bin (also names the recompiler's per-version files).
extern u64 g_codeHash;
// The loaded game's program ID (title ID) from its exheader, set at boot: 0004000000076500 for the European version,
// 0004000000055F00 for the American one. Its save data is kept under it.
extern u64 g_titleId;
extern u32 g_textAddr, g_textSize;  // where the game's code was loaded (for switching patches while it runs)
extern Options g_options;
// The language the game gets, set at boot: g_options.language, or the one the game's region has instead.
extern u8 g_bootLanguage;

// Loads the imported game (code.bin and exheader.bin in the folder) and creates its main thread.
bool boot(const fs::path& game, std::string& error);
// Runs the game for up to `ticks` of emulated time. Returns false once it has stopped (exit, crash, fatal
// error or every thread waiting with nothing left that could wake them); stopReason() says why.
bool runFor(u64 ticks);
void shutdown();
u64 now();
u64 idleTicks();  // of now(), the time no thread had anything to do
bool stopped();
const std::string& stopReason();
std::string threadReport();
// What the game asked for that is not done yet: unknown system calls and service commands, with counts.
std::string missingReport();
// fn runs right before the program ends itself because the game touched unmapped memory (the shell puts back what it
// changed in Windows). Set before the game starts.
void setFatalExitHook(void (*fn)());

// For the services.
// The imported game, and the folder beside it for saves (userdata, the parent of the game folder).
const fs::path& gameFolder();
fs::path dataFolder();
Thread* currentThread();
u32 addHandle(ObjectPtr o);
ObjectPtr getHandle(u32 h);
template <typename T> std::shared_ptr<T> getHandleAs(u32 h, Kind k) {
    ObjectPtr o = getHandle(h);
    return o && o->kind == k ? std::static_pointer_cast<T>(o) : nullptr;
}
void signal(Object* o);  // Wakes the threads that can now finish waiting on o.
void signalEvent(Event* e);
void noteMissing(const std::string& what);
void stop(const std::string& reason);
// Calls fn every `period` ticks of emulated time, the first time after `period`.
void addPeriodic(u64 period, void (*fn)());
// Calls fn once, `delay` ticks of emulated time from now.
void addTimer(u64 delay, void (*fn)());
// Linear memory (physically contiguous, what the GPU and DSP can reach). Returns 0 when full.
u32 allocLinear(u32 size, u32 align = 0x1000);
// Game address <-> physical address for the GPU.
u32 toPhysical(u32 addr);
u32 fromPhysical(u32 pa);

}  // namespace kernel
