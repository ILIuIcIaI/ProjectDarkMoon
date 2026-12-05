#include "core/kernel/kernel.h"

#include <algorithm>
#include <cinttypes>

#include "core/arm/engine.h"
#include "core/arm/kit.h"
#include "core/patches.h"
#include "core/arm/interpreter.h"
#include "core/kernel/services.h"
#include "core/memory.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace kernel {

Options g_options;
u64 g_codeHash = 0;
u64 g_titleId = 0;
u32 g_textAddr = 0, g_textSize = 0;
u8 g_bootLanguage = 1;

Session::Session(std::shared_ptr<Service> s) : Object(Kind::Session, s->name), service(std::move(s)) {}

namespace {

constexpr u32 kConfigMem = 0x1FF80000, kSharedPage = 0x1FF81000;
constexpr u32 kTlsBase = 0x1FF82000, kTlsSize = 0x200, kTlsSlots = 64;
constexpr u32 kLinearBase = 0x14000000, kLinearSize = 0x08000000;
constexpr u32 kVramBase = 0x1F000000, kVramSize = 0x00600000;
constexpr u32 kDspBase = 0x1FF00000, kDspSize = 0x00080000;
constexpr u32 kStackTop = 0x10000000;
constexpr u32 kAppMemory = 0x04000000;  // 64 MiB for the game on the original 3DS
constexpr u32 kCurrentThread = 0xFFFF8000, kCurrentProcess = 0xFFFF8001;
constexpr u32 kInvalidHandle = 0xD8E007F7;

struct Periodic {
    u64 period, next;  // period 0: once
    void (*fn)();
};

struct State {
    std::map<u32, ObjectPtr> handles;
    u32 nextHandle = 0x10002;
    std::vector<std::shared_ptr<Thread>> threads;
    Thread* current = nullptr;
    Thread* last = nullptr;
    fiber::Handle scheduler = nullptr;
    u64 sliceEnd = 0, nextEvent = ~0ull;  // (the time itself is arm::clock().ticks)
    u64 idleTicks = 0;  // emulated time in which no thread was ready
    u64 order = 0;
    u32 nextThreadId = 1;
    bool stopped = false;
    std::string reason;
    std::map<std::string, u32> missing;
    std::vector<Periodic> periodics;
    std::map<u32, u32> linearFree;  // address -> size
    std::map<u32, u32> linearUsed;
    u64 committed = 0;
    ObjectPtr process, resourceLimit;
    bool tlsUsed[kTlsSlots] = {};
};
State* g = nullptr;
fs::path g_game;

void writeLog(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void writeLog(const char* fmt, ...) {
    char b[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    logf("%s", b);
}

u64 nsToTicks(s64 ns) {
    if (ns <= 0) return 0;
    return u64(ns / 1000000000) * kTicksPerSecond + u64(ns % 1000000000) * kTicksPerSecond / 1000000000;
}

std::shared_ptr<Thread> sharedThread(Thread* t) {
    for (auto& p : g->threads)
        if (p.get() == t) return p;
    return nullptr;
}

void recalcNextEvent() {
    u64 n = ~0ull;
    for (const auto& p : g->periodics) n = std::min(n, p.next);
    for (const auto& t : g->threads)
        if (t->state == ThreadState::Waiting && t->wakeAt != ~0ull) n = std::min(n, t->wakeAt);
    g->nextEvent = n;
    arm::clock().checkAt = std::min(n, g->sliceEnd);
}

void removeFromWaitLists(Thread* t) {
    for (auto& o : t->waitObjects) o->waiters.erase(std::remove(o->waiters.begin(), o->waiters.end(), t), o->waiters.end());
}

void makeReady(Thread* t, u32 result, s32 index) {
    removeFromWaitLists(t);
    t->waitObjects.clear();
    t->state = ThreadState::Ready;
    t->waitKind = WaitKind::None;
    t->wakeAt = ~0ull;
    t->arbiter = nullptr;
    t->wakeResult = result;
    t->wakeIndex = index;
    t->order = ++g->order;
}

bool satisfied(Thread* t, const std::vector<ObjectPtr>& objs, bool all, s32& index) {
    if (all) {
        for (auto& o : objs)
            if (o->shouldWait(t)) return false;
        index = -1;
        return true;
    }
    for (size_t k = 0; k < objs.size(); k++)
        if (!objs[k]->shouldWait(t)) {
            index = s32(k);
            return true;
        }
    return false;
}

void acquire(Thread* t, const std::vector<ObjectPtr>& objs, bool all, s32 index) {
    if (all)
        for (auto& o : objs) o->acquire(t);
    else
        objs[size_t(index)]->acquire(t);
}

// Back to the scheduler. The thread carries on here when it is chosen again.
void toScheduler() {
    fiber::switchTo(g->scheduler);
}

void block(Thread* t) {
    t->state = ThreadState::Waiting;
    recalcNextEvent();
    toScheduler();
}

void yieldThread(Thread* t, bool toBack) {
    t->state = ThreadState::Ready;
    if (toBack) t->order = ++g->order;
    toScheduler();
}

void processEvents() {
    for (size_t k = 0; k < g->periodics.size(); k++) {
        while (k < g->periodics.size() && arm::clock().ticks >= g->periodics[k].next) {
            Periodic p = g->periodics[k];
            if (p.period) {
                g->periodics[k].next += p.period;
            } else {
                g->periodics.erase(g->periodics.begin() + long(k));
            }
            p.fn();
            if (!p.period) break;
        }
    }
    for (auto& t : g->threads)
        if (t->state == ThreadState::Waiting && t->wakeAt <= arm::clock().ticks)
            makeReady(t.get(), t->waitKind == WaitKind::Sleep ? 0 : kResultTimeout, -1);
    recalcNextEvent();
}

Thread* pick() {
    Thread* best = nullptr;
    for (auto& t : g->threads) {
        if (t->state != ThreadState::Ready) continue;
        if (!best || t->priority < best->priority || (t->priority == best->priority && t->order < best->order)) best = t.get();
    }
    return best;
}

void threadMain(void* p) {
    Thread* t = static_cast<Thread*>(p);
    arm::call(t->cpu, arm::pcKey(t->cpu));
    // The SDK's threads end with svcExitThread; should one return anyway, its code carries on where it went.
    arm::interpretUntil(t->cpu, ~0u);
}

void preempt(arm::Cpu&) {
    if (g->current) yieldThread(g->current, false);
}

std::shared_ptr<Thread> createThread(u32 entry, u32 arg, u32 stackTop, s32 priority, const std::string& name) {
    u32 slot = 0;
    while (slot < kTlsSlots && g->tlsUsed[slot]) slot++;
    if (slot == kTlsSlots) return nullptr;
    auto t = std::make_shared<Thread>();
    t->name = name;
    t->slot = slot;
    g->tlsUsed[slot] = true;
    t->id = g->nextThreadId++;
    t->priority = priority;
    t->cpu.r[0] = arg;
    t->cpu.r[13] = stackTop & ~7u;
    t->cpu.thumb = entry & 1;
    t->cpu.r[15] = entry & ~1u;
    t->cpu.fpscr = 0x03C00000;  // what the 3DS kernel gives new threads (flush to zero, default NaN, round to zero)
    t->cpu.tls = kTlsBase + slot * kTlsSize;
    memset(memory::ptr(t->cpu.tls), 0, kTlsSize);
    t->order = ++g->order;
    t->fib = fiber::create(1 << 20, threadMain, t.get());
    g->threads.push_back(t);
    return t;
}

void reapDead() {
    for (auto& t : g->threads)
        if (t->state == ThreadState::Dead && t->fib) {
            fiber::destroy(t->fib);
            t->fib = nullptr;
            g->tlsUsed[t->slot] = false;
        }
}

std::string registers(const arm::Cpu& c) {
    char b[512];
    snprintf(b, sizeof b,
             "r0=%08X r1=%08X r2=%08X r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X\n"
             "r8=%08X r9=%08X r10=%08X r11=%08X r12=%08X sp=%08X lr=%08X pc=%08X %s cpsr=%08X",
             c.r[0], c.r[1], c.r[2], c.r[3], c.r[4], c.r[5], c.r[6], c.r[7], c.r[8], c.r[9], c.r[10], c.r[11], c.r[12], c.r[13],
             c.r[14], c.r[15], c.thumb ? "thumb" : "arm", c.cpsr());
    return b;
}

void onFault(arm::Cpu& c, const arm::Instr& i, u32 addr, const char* why) {
    char b[256];
    snprintf(b, sizeof b, "%s at %08X (%s %s)", why, addr, arm::mnemonic(i).c_str(), c.thumb ? "thumb" : "arm");
    if (i.op == arm::Op::Bkpt) {
        // The SDK's assertion traps keep a message pointer in r0 or r1 at times; show what is there.
        writeLog("kernel: assertion in thread %u", g->current ? g->current->id : 0);
    }
    stop(std::string(b) + "\n" + registers(c));
}

void (*g_fatalExitHook)() = nullptr;

#ifdef _WIN32
LONG CALLBACK onAccessViolation(EXCEPTION_POINTERS* e) {
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || !memory::base()) return EXCEPTION_CONTINUE_SEARCH;
    const u8* at = (const u8*)e->ExceptionRecord->ExceptionInformation[1];
    if (at < memory::base() || at >= memory::base() + (1ull << 32)) return EXCEPTION_CONTINUE_SEARCH;
    const u32 guest = u32(at - memory::base());
    writeLog("kernel: the game touched unmapped memory at %08X (%s) in thread %u", guest,
             e->ExceptionRecord->ExceptionInformation[0] ? "write" : "read", g && g->current ? g->current->id : 0);
    // Where on the PC: in the game's compiled code (game-....dll) or in the program itself while it did something for
    // the game (drawing, a service).
    HMODULE mod = nullptr;
    const void* hostPc = e->ExceptionRecord->ExceptionAddress;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)hostPc, &mod) && mod) {
        char name[MAX_PATH] = "";
        GetModuleFileNameA(mod, name, sizeof name);
        const char* file = strrchr(name, '\\');
        writeLog("kernel: the access came from %s+%llX on PC thread %lu", file ? file + 1 : name,
                 (unsigned long long)((const u8*)hostPc - (const u8*)mod), GetCurrentThreadId());
    }
    if (g && g->current) writeLog("%s", registers(g->current->cpu).c_str());
    writeLog("%s", threadReport().c_str());
    writeLog("%s", missingReport().c_str());
    fflush(stdout);
    if (g_fatalExitHook) g_fatalExitHook();
    ExitProcess(3);
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif

void fillConfigMemory() {
    u8* cfg = memory::ptr(kConfigMem);
    cfg[0x01] = 0, cfg[0x02] = 0x37, cfg[0x03] = 2;  // kernel 2.55 (system 11.x)
    cfg[0x14] = 1;                                     // ENVINFO: retail
    cfg[0x15] = 0;                                     // UNITINFO: retail unit
    cfg[0x16] = 1;
    memcpy(cfg + 0x10, "\x00\x00\x00\x00", 4);
    memory::write<u32>(kConfigMem + 0x30, 0);          // APPMEMTYPE: 64 MiB
    memory::write<u32>(kConfigMem + 0x40, kAppMemory); // APPMEMALLOC
    memory::write<u32>(kConfigMem + 0x44, 0x02C00000); // SYSMEMALLOC
    memory::write<u32>(kConfigMem + 0x48, 0x01400000); // BASEMEMALLOC
    cfg[0x61] = 0, cfg[0x62] = 0x37, cfg[0x63] = 2;
    u8* sp = memory::ptr(kSharedPage);
    sp[0x04] = 1;  // RUNNING_HW: product
    sp[0x05] = 1;  // MCU_HW_INFO
    // 3D slider off, battery full and charging, Wi-Fi off.
    float slider = 0.0f;
    memcpy(sp + 0x80, &slider, 4);
    sp[0x85] = 0x5F;
    sp[0x86] = 1;  // the system is up; applications wait for this bit while they start
}

// Fills the date and time the game reads from the shared page: milliseconds since 1900-01-01, the tick of that
// moment, the ticks per second and the drift in milliseconds. The game adds (tick now - that tick) * 1000 / ticks per
// second, plus the drift spread over an hour; it keeps its play time with this clock.
void updateClock() {
    // 2000-01-01 plus the emulated time, so runs are repeatable.
    const u64 ms = 3155673600000ull + arm::clock().ticks * 1000 / kTicksPerSecond;
    const u32 counter = memory::read<u32>(kSharedPage);
    const u32 at = kSharedPage + 0x20 + ((counter + 1) & 1) * 0x20;
    memory::write<u64>(at, ms);
    memory::write<u64>(at + 8, arm::clock().ticks);
    memory::write<u64>(at + 0x10, kTicksPerSecond);
    memory::write<u64>(at + 0x18, 0);
    memory::write<u32>(kSharedPage, counter + 1);
}

// ---- System calls ----

void svcControlMemory(arm::Cpu& c) {
    const u32 op = c.r[0], addr0 = c.r[1], addr1 = c.r[2], size = (c.r[3] + 0xFFF) & ~0xFFFu, type = op & 0xFF;
    const bool linear = op & 0x10000;
    switch (type) {
        case 3: {  // commit
            u32 a = addr0;
            if (linear && !a) a = allocLinear(size);
            if (!a || !memory::map(a, size)) {
                c.r[0] = 0xD86007F3;  // out of memory
                return;
            }
            memset(memory::ptr(a), 0, size);
            g->committed += size;
            c.r[0] = 0, c.r[1] = a;
            return;
        }
        case 1:  // free
            if (addr0 >= kLinearBase && addr0 < kLinearBase + kLinearSize) {
                auto it = g->linearUsed.find(addr0);
                if (it != g->linearUsed.end()) {
                    g->linearFree[it->first] = it->second;
                    g->linearUsed.erase(it);
                }
            }
            g->committed -= std::min<u64>(g->committed, size);
            c.r[0] = 0, c.r[1] = addr0;
            return;
        case 4:  // map addr1 at addr0 as well; the flat address space cannot alias, so the content is copied
            noteMissing("svcControlMemory MAP (memory alias, copied instead)");
            memory::map(addr0, size);
            memcpy(memory::ptr(addr0), memory::ptr(addr1), size);
            c.r[0] = 0, c.r[1] = addr0;
            return;
        case 5:
            noteMissing("svcControlMemory UNMAP");
            c.r[0] = 0;
            return;
        case 6:  // protect
            c.r[0] = 0;
            return;
        default:
            noteMissing("svcControlMemory op " + std::to_string(op));
            c.r[0] = 0xE0E01BEE;
            return;
    }
}

void svcWaitSynchronizationN(arm::Cpu& c) {
    Thread* t = g->current;
    const s64 ns = s64(u64(c.r[4]) << 32 | c.r[0]);
    const u32 list = c.r[1];
    const s32 count = s32(c.r[2]);
    const bool all = c.r[3] != 0;
    std::vector<ObjectPtr> objs;
    for (s32 k = 0; k < count; k++) {
        ObjectPtr o = getHandle(memory::read<u32>(list + 4 * u32(k)));
        if (!o) {
            c.r[0] = kInvalidHandle;
            return;
        }
        objs.push_back(o);
    }
    s32 index = -1;
    if (count > 0 && satisfied(t, objs, all, index)) {
        acquire(t, objs, all, index);
        c.r[0] = 0, c.r[1] = u32(index);
        return;
    }
    if (ns == 0) {
        c.r[0] = kResultTimeout, c.r[1] = u32(-1);
        return;
    }
    t->waitKind = count > 0 ? WaitKind::Sync : WaitKind::Sleep;
    t->waitObjects = objs;
    t->waitAll = all;
    t->wakeAt = ns < 0 ? ~0ull : arm::clock().ticks + nsToTicks(ns);
    for (auto& o : objs) o->waiters.push_back(t);
    block(t);
    c.r[0] = t->wakeResult, c.r[1] = u32(t->wakeIndex);
}

struct Arbiter : Object {
    Arbiter() : Object(Kind::Arbiter, "arbiter") {}
};

void svcArbitrateAddress(arm::Cpu& c) {
    Thread* t = g->current;
    ObjectPtr arb = getHandle(c.r[0]);
    if (!arb || arb->kind != Kind::Arbiter) {
        c.r[0] = kInvalidHandle;
        return;
    }
    const u32 addr = c.r[1], type = c.r[2];
    const s32 value = s32(c.r[3]);
    const s64 ns = s64(u64(c.r[5]) << 32 | c.r[4]);
    c.r[0] = 0;
    switch (type) {
        case 0: {  // signal: wake `value` threads (all when negative), highest priority first
            std::vector<Thread*> waiting;
            for (auto& w : g->threads)
                if (w->state == ThreadState::Waiting && w->waitKind == WaitKind::Arbiter && w->arbiter == arb.get() && w->arbiterAddr == addr)
                    waiting.push_back(w.get());
            std::stable_sort(waiting.begin(), waiting.end(), [](Thread* a, Thread* b) { return a->priority < b->priority; });
            for (size_t k = 0; k < waiting.size() && (value < 0 || s32(k) < value); k++) makeReady(waiting[k], 0, -1);
            return;
        }
        case 1: case 2: case 3: case 4: {
            const s32 mem = memory::read<s32>(addr);
            if (mem >= value) return;
            if (type == 2 || type == 4) memory::write<s32>(addr, mem - 1);
            t->waitKind = WaitKind::Arbiter;
            t->arbiter = arb.get();
            t->arbiterAddr = addr;
            t->wakeAt = (type >= 3 && ns >= 0) ? arm::clock().ticks + nsToTicks(ns) : ~0ull;
            block(t);
            c.r[0] = t->wakeResult;
            return;
        }
        default: c.r[0] = 0xD8E093ED; return;
    }
}

const char* svcName(u32 n) {
    switch (n) {
        case 0x01: return "ControlMemory";
        case 0x03: return "ExitProcess";
        case 0x08: return "CreateThread";
        case 0x09: return "ExitThread";
        case 0x0A: return "SleepThread";
        case 0x0B: return "GetThreadPriority";
        case 0x0C: return "SetThreadPriority";
        case 0x13: return "CreateMutex";
        case 0x14: return "ReleaseMutex";
        case 0x15: return "CreateSemaphore";
        case 0x16: return "ReleaseSemaphore";
        case 0x17: return "CreateEvent";
        case 0x18: return "SignalEvent";
        case 0x19: return "ClearEvent";
        case 0x1E: return "CreateMemoryBlock";
        case 0x1F: return "MapMemoryBlock";
        case 0x20: return "UnmapMemoryBlock";
        case 0x21: return "CreateAddressArbiter";
        case 0x22: return "ArbitrateAddress";
        case 0x23: return "CloseHandle";
        case 0x24: return "WaitSynchronization1";
        case 0x25: return "WaitSynchronizationN";
        case 0x27: return "DuplicateHandle";
        case 0x28: return "GetSystemTick";
        case 0x29: return "GetHandleInfo";
        case 0x2D: return "ConnectToPort";
        case 0x32: return "SendSyncRequest";
        case 0x35: return "GetProcessId";
        case 0x37: return "GetThreadId";
        case 0x38: return "GetResourceLimit";
        case 0x39: return "GetResourceLimitLimitValues";
        case 0x3A: return "GetResourceLimitCurrentValues";
        case 0x3C: return "Break";
        case 0x3D: return "OutputDebugString";
        default: return nullptr;
    }
}

void svc(arm::Cpu& c, u32 n) {
    Thread* t = g->current;
    if (g_options.traceSvc && n != 0x28)
        writeLog("svc %02X %s  r0=%08X r1=%08X r2=%08X r3=%08X  pc=%08X thread %u", n, svcName(n) ? svcName(n) : "?", c.r[0], c.r[1], c.r[2],
                 c.r[3], c.r[15], t->id);
    switch (n) {
        case 0x01: svcControlMemory(c); return;
        case 0x03: stop("the game ended its process (svcExitProcess)"); return;
        case 0x08: {
            auto nt = createThread(c.r[1], c.r[2], c.r[3], s32(c.r[0]), "thread");
            if (!nt) {
                c.r[0] = 0xC860180C;
                return;
            }
            writeLog("kernel: thread %u created, entry %08X, priority %d, stack %08X, core %d", nt->id, c.r[1], s32(c.r[0]), c.r[3], s32(c.r[4]));
            c.r[0] = 0, c.r[1] = addHandle(nt);
            return;
        }
        case 0x09:
            writeLog("kernel: thread %u ended", t->id);
            t->state = ThreadState::Dead;
            signal(t);
            toScheduler();
            return;
        case 0x0A: {
            const s64 ns = s64(u64(c.r[1]) << 32 | c.r[0]);
            if (ns <= 0) {
                yieldThread(t, true);
                return;
            }
            t->waitKind = WaitKind::Sleep;
            t->wakeAt = arm::clock().ticks + nsToTicks(ns);
            block(t);
            return;
        }
        case 0x0B: {
            auto th = getHandleAs<Thread>(c.r[1], Kind::Thread);
            if (!th) {
                c.r[0] = kInvalidHandle;
                return;
            }
            c.r[0] = 0, c.r[1] = u32(th->priority);
            return;
        }
        case 0x0C: {
            auto th = getHandleAs<Thread>(c.r[0], Kind::Thread);
            if (!th) {
                c.r[0] = kInvalidHandle;
                return;
            }
            th->priority = s32(c.r[1]);
            c.r[0] = 0;
            yieldThread(t, false);  // a thread that now has a higher priority runs at once
            return;
        }
        case 0x13: {
            auto m = std::make_shared<Mutex>("mutex");
            if (c.r[1]) m->acquire(t);
            c.r[0] = 0, c.r[1] = addHandle(m);
            return;
        }
        case 0x14: {
            auto m = getHandleAs<Mutex>(c.r[0], Kind::Mutex);
            if (!m) {
                c.r[0] = kInvalidHandle;
                return;
            }
            if (m->owner != t) {
                c.r[0] = 0xD8E0041F;  // not the owner
                return;
            }
            if (--m->lockCount == 0) {
                m->owner = nullptr;
                signal(m.get());
            }
            c.r[0] = 0;
            return;
        }
        case 0x15: {
            auto s = std::make_shared<Semaphore>(s32(c.r[1]), s32(c.r[2]), "semaphore");
            c.r[0] = 0, c.r[1] = addHandle(s);
            return;
        }
        case 0x16: {
            auto s = getHandleAs<Semaphore>(c.r[1], Kind::Semaphore);
            if (!s) {
                c.r[0] = kInvalidHandle;
                return;
            }
            const s32 before = s->count;
            s->count += s32(c.r[2]);
            signal(s.get());
            c.r[0] = 0, c.r[1] = u32(before);
            return;
        }
        case 0x17: {
            auto e = std::make_shared<Event>(c.r[1], "event");
            c.r[0] = 0, c.r[1] = addHandle(e);
            char nm[32];
            snprintf(nm, sizeof nm, "event %X (reset %u)", c.r[1], e->resetType);
            e->name = nm;
            return;
        }
        case 0x18: {
            auto e = getHandleAs<Event>(c.r[0], Kind::Event);
            if (!e) {
                c.r[0] = kInvalidHandle;
                return;
            }
            signalEvent(e.get());
            c.r[0] = 0;
            return;
        }
        case 0x19: {
            auto e = getHandleAs<Event>(c.r[0], Kind::Event);
            if (!e) {
                c.r[0] = kInvalidHandle;
                return;
            }
            e->signaled = false;
            c.r[0] = 0;
            return;
        }
        case 0x1E: {  // CreateMemoryBlock(other perm r0, addr r1, size r2, my perm r3)
            auto m = std::make_shared<SharedMemory>(c.r[2], "memory block");
            m->address = c.r[1];
            if (!m->address) noteMissing("svcCreateMemoryBlock without an address");
            c.r[0] = 0, c.r[1] = addHandle(m);
            return;
        }
        case 0x1F: {  // MapMemoryBlock(handle r0, addr r1, my perm r2, other perm r3)
            auto m = getHandleAs<SharedMemory>(c.r[0], Kind::SharedMemory);
            if (!m) {
                c.r[0] = kInvalidHandle;
                return;
            }
            if (!c.r[1] && m->address) c.r[1] = m->address;  // address 0: where the block already is
            if (m->address && m->address != c.r[1]) noteMissing("svcMapMemoryBlock of a block already mapped elsewhere");
            if (!m->address) {
                memory::map(c.r[1], m->size);
                m->address = c.r[1];
            }
            writeLog("kernel: memory block '%s' (%X bytes) mapped at %08X", m->name.c_str(), m->size, c.r[1]);
            c.r[0] = 0;
            return;
        }
        case 0x20: c.r[0] = 0; return;
        case 0x21: c.r[0] = 0, c.r[1] = addHandle(std::make_shared<Arbiter>()); return;
        case 0x22: svcArbitrateAddress(c); return;
        case 0x23:
            g->handles.erase(c.r[0]);
            c.r[0] = 0;
            return;
        case 0x24: {
            // WaitSynchronization1(handle r0, timeout r2:r3) through the N version.
            const u32 h = c.r[0], save = memory::read<u32>(t->cpu.tls + 0x1F0);
            memory::write<u32>(t->cpu.tls + 0x1F0, h);
            c.r[0] = c.r[2], c.r[4] = c.r[3], c.r[1] = t->cpu.tls + 0x1F0, c.r[2] = 1, c.r[3] = 0;
            svcWaitSynchronizationN(c);
            memory::write<u32>(t->cpu.tls + 0x1F0, save);
            return;
        }
        case 0x25: svcWaitSynchronizationN(c); return;
        case 0x27: {
            ObjectPtr o = getHandle(c.r[1]);
            if (!o) {
                c.r[0] = kInvalidHandle;
                return;
            }
            c.r[0] = 0, c.r[1] = addHandle(o);
            return;
        }
        case 0x28: c.r[0] = u32(arm::clock().ticks), c.r[1] = u32(arm::clock().ticks >> 32); return;
        case 0x29: c.r[0] = 0, c.r[1] = u32(arm::clock().ticks), c.r[2] = u32(arm::clock().ticks >> 32); return;
        case 0x2D: {
            char name[12] = {};
            memcpy(name, memory::ptr(c.r[1]), 11);
            ObjectPtr s = connectToPort(name);
            if (!s) {
                noteMissing(std::string("port ") + name);
                c.r[0] = 0xD88007FA;
                return;
            }
            c.r[0] = 0, c.r[1] = addHandle(s);
            return;
        }
        case 0x32: {
            auto s = getHandleAs<Session>(c.r[0], Kind::Session);
            if (!s) {
                c.r[0] = kInvalidHandle;
                return;
            }
            IpcRequest r{reinterpret_cast<u32*>(memory::ptr(t->cpu.tls + 0x80)), t};
            const u32 header = r.buf[0];
            s->service->handle(r);
            if (g_options.traceIpc)
                writeLog("ipc %-10s %08X -> %08X result %08X  thread %u", s->service->name.c_str(), header, r.buf[0], r.buf[1], t->id);
            c.r[0] = 0;
            return;
        }
        case 0x35: c.r[0] = 0, c.r[1] = 0x28; return;  // the first process id an application gets
        case 0x37: {
            ObjectPtr o = getHandle(c.r[1]);
            if (!o || o->kind != Kind::Thread) {
                c.r[0] = kInvalidHandle;
                return;
            }
            c.r[0] = 0, c.r[1] = static_cast<Thread*>(o.get())->id;
            return;
        }
        case 0x38: c.r[0] = 0, c.r[1] = addHandle(g->resourceLimit); return;
        case 0x39: case 0x3A: {
            const u32 out = c.r[0], names = c.r[2], count = c.r[3];
            for (u32 k = 0; k < count; k++) {
                const u32 nm = memory::read<u32>(names + 4 * k);
                s64 v = 0;
                if (n == 0x39) {
                    static const s64 kLimits[10] = {0x18, kAppMemory, 32, 32, 32, 8, 8, 16, 2, 0};
                    v = nm < 10 ? kLimits[nm] : 0;
                } else if (nm == 1) {
                    v = s64(g->committed);
                } else if (nm == 2) {
                    v = 0;
                    for (auto& th : g->threads) v += th->state != ThreadState::Dead;
                }
                memory::write<s64>(out + 8 * k, v);
            }
            c.r[0] = 0;
            return;
        }
        case 0x3C: {
            char b[96];
            snprintf(b, sizeof b, "the game called svcBreak (reason %u) at %08X", c.r[0], c.r[15]);
            stop(std::string(b) + "\n" + registers(c));
            return;
        }
        case 0x3D: {
            std::string s(reinterpret_cast<const char*>(memory::ptr(c.r[0])), std::min<u32>(c.r[1], 512));
            writeLog("game: %s", s.c_str());
            c.r[0] = 0;
            return;
        }
        default: {
            char b[48];
            snprintf(b, sizeof b, "svc 0x%02X", n);
            noteMissing(b);
            c.r[0] = 0xF8C007F4;
            return;
        }
    }
}

}  // namespace

// ---- Public ----

const fs::path& gameFolder() { return g_game; }
fs::path dataFolder() { return g_options.dataFolder.empty() ? fs::absolute(g_game).parent_path() : g_options.dataFolder; }
Thread* currentThread() { return g ? g->current : nullptr; }
void setFatalExitHook(void (*fn)()) { g_fatalExitHook = fn; }

u32 addHandle(ObjectPtr o) {
    const u32 h = g->nextHandle;
    g->nextHandle += 0x10;
    g->handles[h] = std::move(o);
    return h;
}

ObjectPtr getHandle(u32 h) {
    if (h == kCurrentThread) return sharedThread(g->current);
    if (h == kCurrentProcess) return g->process;
    auto it = g->handles.find(h);
    return it == g->handles.end() ? nullptr : it->second;
}

void signal(Object* o) {
    std::vector<Thread*> ws = o->waiters;
    std::stable_sort(ws.begin(), ws.end(), [](Thread* a, Thread* b) { return a->priority < b->priority; });
    for (Thread* t : ws) {
        if (t->state != ThreadState::Waiting || t->waitKind != WaitKind::Sync) continue;
        s32 index = -1;
        if (!satisfied(t, t->waitObjects, t->waitAll, index)) continue;
        acquire(t, t->waitObjects, t->waitAll, index);
        makeReady(t, 0, index);
    }
    recalcNextEvent();
}

void signalEvent(Event* e) {
    e->signaled = true;
    signal(e);
    if (e->resetType == 2) e->signaled = false;
}

void noteMissing(const std::string& what) {
    if (g->missing[what]++ == 0) writeLog("missing: %s", what.c_str());
}

void stop(const std::string& reason) {
    if (!g->stopped) {
        g->stopped = true;
        g->reason = reason;
        writeLog("kernel: stopped: %s", reason.c_str());
    }
    if (g->current) {
        g->current->state = ThreadState::Waiting;
        g->current->waitKind = WaitKind::None;
        for (;;) toScheduler();
    }
}

void addTimer(u64 delay, void (*fn)()) {
    g->periodics.push_back({0, arm::clock().ticks + delay, fn});
    recalcNextEvent();
}

void addPeriodic(u64 period, void (*fn)()) {
    g->periodics.push_back({period, arm::clock().ticks + period, fn});
    recalcNextEvent();
}

u32 allocLinear(u32 size, u32 align) {
    size = (size + 0xFFF) & ~0xFFFu;
    for (auto it = g->linearFree.begin(); it != g->linearFree.end(); ++it) {
        const u32 start = (it->first + align - 1) & ~(align - 1);
        const u32 end = it->first + it->second;
        if (start + u64(size) > end) continue;
        const u32 freeStart = it->first;
        g->linearFree.erase(it);
        if (start > freeStart) g->linearFree[freeStart] = start - freeStart;
        if (start + size < end) g->linearFree[start + size] = end - (start + size);
        g->linearUsed[start] = size;
        memory::map(start, size);
        return start;
    }
    return 0;
}

u32 toPhysical(u32 a) {
    if (a >= kLinearBase && a < kLinearBase + kLinearSize) return a - kLinearBase + 0x20000000;
    if (a >= kVramBase && a < kVramBase + kVramSize) return a - kVramBase + 0x18000000;
    if (a >= kDspBase && a < kDspBase + kDspSize) return a - kDspBase + 0x1FF00000;
    return 0;
}

u32 fromPhysical(u32 pa) {
    if (pa >= 0x20000000 && pa < 0x20000000 + kLinearSize) return pa - 0x20000000 + kLinearBase;
    if (pa >= 0x18000000 && pa < 0x18000000 + kVramSize) return pa - 0x18000000 + kVramBase;
    if (pa >= 0x1FF00000 && pa < 0x1FF00000 + kDspSize) return pa - 0x1FF00000 + kDspBase;
    return 0;
}

bool boot(const fs::path& game, std::string& error) {
    shutdown();
    auto readFile = [](const fs::path& p) {
        std::vector<u8> v;
#ifdef _WIN32
        FILE* f = _wfopen(p.c_str(), L"rb");
#else
        FILE* f = fopen(p.c_str(), "rb");
#endif
        if (!f) return v;
        fseek(f, 0, SEEK_END);
        v.resize(size_t(ftell(f)));
        fseek(f, 0, SEEK_SET);
        if (fread(v.data(), 1, v.size(), f) != v.size()) v.clear();
        fclose(f);
        return v;
    };
    const std::vector<u8> code = readFile(game / "code.bin"), x = readFile(game / "exheader.bin");
    if (code.empty() || x.size() < 0x400) {
        error = "code.bin or exheader.bin is missing. Import the game first.";
        return false;
    }
    if (!memory::init()) {
        error = "Could not reserve the game's address space.";
        return false;
    }
    memory::unmapAll();
    g = new State;
    g_game = game;
    g_titleId = rd64(&x[0x200]);  // the program ID at the start of the access control info
    const u32 textAddr = rd32(&x[0x10]), stackSize = rd32(&x[0x1C]);
    const u32 dataAddr = rd32(&x[0x30]), dataSize = rd32(&x[0x38]), bssSize = rd32(&x[0x3C]);
    const u32 imageEnd = dataAddr + dataSize + bssSize;
    if (textAddr + code.size() > dataAddr + dataSize + 0x1000 || !memory::map(textAddr, imageEnd - textAddr)) {
        error = "The game's code does not fit the layout its header gives.";
        return false;
    }
    memcpy(memory::ptr(textAddr), code.data(), code.size());
    // The compiled code is used only for the version of the game it was made from (and the same patch table): it is
    // in the game module named by their hash and this program's kit, in the recomp folder beside the game folder.
    g_codeHash = arm::codeFileHash(code.data(), code.size());
    const u64 id = g_codeHash ^ patches::tableId();
    {
        const std::string name = arm::moduleFileName(id);
        const fs::path module = arm::recompFolder(game) / name;
        std::error_code ec;
        std::string why;
        if (!fs::exists(module, ec)) {
            arm::unloadModule();
            why = "no game module for this version of the game yet (" + name + ")";
        } else if (arm::loadModule(module, arm::kit().hash, why)) {
            logf("kernel: game module %s loaded, %zu compiled functions", name.c_str(), arm::linkedFunctionCount());
        }
        if (!why.empty()) logf("kernel: %s; everything runs in the interpreter (slow)", why.c_str());
    }
    // (Always matched: a game started earlier in this session may have switched the compiled code off.)
    if (!arm::matchFunctions(id) && arm::linkedFunctionCount())
        logf("kernel: the compiled code was made from another version of the game or with another patch table; everything runs in the "
             "interpreter (slow) until it is made again");
    // The interpreter runs the patches as switched (the compiled code picks them by the switch itself).
    patches::applyToMemory(memory::ptr(textAddr), textAddr, code.size());
    g_textAddr = textAddr, g_textSize = u32(code.size());
    // The console's region follows the cartridge (its product code ends in P for Europe, E for America, J for Japan),
    // and the language one that version has. g_options.language stays the player's: another version of the game
    // may be started after this one.
    {
        std::string product;
#ifdef _WIN32
        FILE* f = _wfopen((game / "game.ini").c_str(), L"r");  // (any folder name: not through the ANSI code page)
#else
        FILE* f = fopen((game / "game.ini").c_str(), "r");
#endif
        if (f) {
            char line[256];
            while (fgets(line, sizeof line, f))
                if (!strncmp(line, "productCode=", 12)) product = line + 12;
            fclose(f);
        }
        const char r = product.size() >= 10 ? product[9] : 'P';
        g_options.region = r == 'E' ? 1 : r == 'J' ? 0 : r == 'K' ? 5 : 2;
        const u8 lang = g_options.language;
        g_bootLanguage = lang;
        if (g_options.region == 1 && lang != 1 && lang != 2 && lang != 5) g_bootLanguage = 1;  // America: English, French, Spanish
        if (g_options.region == 0) g_bootLanguage = 0;
        if (g_options.region == 5) g_bootLanguage = 11;
        logf("kernel: %s console, language %u", g_options.region == 1 ? "American" : g_options.region == 0 ? "Japanese" : g_options.region == 5 ? "Korean" : "European",
             g_bootLanguage);
    }
    bool ok = memory::map(kStackTop - stackSize, stackSize) && memory::map(kConfigMem, 0x2000) &&
              memory::map(kTlsBase, kTlsSlots * kTlsSize) && memory::map(kVramBase, kVramSize) && memory::map(kDspBase, kDspSize);
    if (!ok) {
        error = "Could not map the game's memory.";
        return false;
    }
    g->linearFree[kLinearBase] = kLinearSize;
    g->committed = ((imageEnd - textAddr + 0xFFF) & ~0xFFFu) + stackSize;  // whole pages, as the kernel counts
    fillConfigMemory();
    g->process = std::make_shared<Object>(Kind::Process, "process");
    g->resourceLimit = std::make_shared<Object>(Kind::ResourceLimit, "resource limit");
    const s32 priority = x[0x20F];
    auto main = createThread(textAddr, 0, kStackTop, priority, "main");
    arm::g_env.svc = svc;
    arm::g_env.fault = onFault;
    arm::g_preempt = preempt;
    arm::clock().ticks = 0;
    arm::clock().checkAt = ~0ull;
    initServices();
    addPeriodic(kTicksPerSecond / 1000, updateClock);
    updateClock();
#ifdef _WIN32
    static bool handler = false;
    if (!handler) AddVectoredExceptionHandler(1, onAccessViolation), handler = true;
#endif
    // The game module gets what it reads from the program (memory, system calls, preemption), all set by now.
    arm::bindModule();
    writeLog("kernel: game loaded, code %08X..%08X, stack %X bytes, main thread priority %d", textAddr, imageEnd, stackSize, priority);
    return main != nullptr;
}

bool runFor(u64 n) {
    if (!g || g->stopped) return false;
    g->scheduler = fiber::current();
    const u64 end = arm::clock().ticks + n;
    while (!g->stopped && arm::clock().ticks < end) {
        g->sliceEnd = end;
        processEvents();
        Thread* next = pick();
        if (!next) {
            if (g->nextEvent == ~0ull) {
                stop("every thread is waiting and nothing is left that could wake one");
                break;
            }
            const u64 to = std::min(std::max(g->nextEvent, arm::clock().ticks), end);
            g->idleTicks += to - arm::clock().ticks;
            arm::clock().ticks = to;
            continue;
        }
        if (g->last != next) next->cpu.exclusive = false;
        g->last = next;
        g->current = next;
        next->state = ThreadState::Running;
        recalcNextEvent();
        fiber::switchTo(next->fib);
        g->current = nullptr;
        reapDead();
    }
    return !g->stopped;
}

void shutdown() {
    if (!g) return;
    shutdownServices();
    for (auto& t : g->threads)
        if (t->fib) fiber::destroy(t->fib);
    delete g;
    g = nullptr;
}

u64 now() { return g ? arm::clock().ticks : 0; }
u64 idleTicks() { return g ? g->idleTicks : 0; }
bool stopped() { return !g || g->stopped; }
const std::string& stopReason() {
    static const std::string none;
    return g ? g->reason : none;
}

std::string threadReport() {
    std::string s;
    if (!g) return s;
    static const char* const kStates[] = {"ready", "running", "waiting", "dead"};
    for (auto& t : g->threads) {
        char b[256];
        std::string wait;
        if (t->state == ThreadState::Waiting) {
            if (t->waitKind == WaitKind::Sync) {
                wait = " on";
                for (auto& o : t->waitObjects) wait += " " + o->name;
                if (t->waitAll) wait += " (all)";
            } else if (t->waitKind == WaitKind::Sleep) {
                wait = " sleeping";
            } else if (t->waitKind == WaitKind::Arbiter) {
                char a[32];
                snprintf(a, sizeof a, " on address %08X", t->arbiterAddr);
                wait = a;
            }
        }
        snprintf(b, sizeof b, "thread %u (%s) priority %d %s%s  pc=%08X lr=%08X sp=%08X\n", t->id, t->name.c_str(), t->priority,
                 kStates[int(t->state)], wait.c_str(), t->cpu.r[15], t->cpu.r[14], t->cpu.r[13]);
        s += b;
        if (g_options.traceSvc && t->state != ThreadState::Dead) s += registers(t->cpu) + '\n';
    }
    return s;
}

std::string missingReport() {
    std::string s;
    if (!g) return s;
    for (auto& [what, count] : g->missing) s += "  " + what + "  (" + std::to_string(count) + "x)\n";
    return s.empty() ? s : "Missing:\n" + s;
}

}  // namespace kernel
