// hid:USER, the buttons, Circle Pad, touch screen and motion sensors. The game reads them from a shared page
// that the service fills about every 4 ms; here once per update tick from input::get().
#include "core/input.h"
#include "core/kernel/services.h"
#include "core/memory.h"

namespace kernel {

namespace {

struct HidState {
    std::shared_ptr<SharedMemory> shared = std::make_shared<SharedMemory>(0x1000, "HID shared memory");
    std::shared_ptr<Event> events[5] = {std::make_shared<Event>(0, "HID pad 0"), std::make_shared<Event>(0, "HID pad 1"),
                                        std::make_shared<Event>(0, "HID accelerometer"), std::make_shared<Event>(0, "HID gyroscope"),
                                        std::make_shared<Event>(0, "HID debug pad")};
    u32 lastButtons = 0;
    bool accelerometer = false, gyroscope = false;
};

HidState* g_hid = nullptr;

void update() {
    if (!g_hid || !g_hid->shared->address) return;
    const u32 base = g_hid->shared->address;
    const input::State in = input::get();
    const u64 t = now();

    // Pad: header at 0, the newest of 8 entries at 0x28 + index * 0x10.
    const u32 index = (memory::read<u32>(base + 0x10) + 1) % 8;
    if (index == 0) {
        memory::write<u64>(base + 0x08, memory::read<u64>(base));
        memory::write<u64>(base, t);
    }
    memory::write<u32>(base + 0x10, index);
    u32 buttons = in.buttons;
    // The Circle Pad also shows as the four direction bits 28..31 when pushed far enough.
    if (in.circleX >= 41) buttons |= 1u << 28;
    if (in.circleX <= -41) buttons |= 1u << 29;
    if (in.circleY >= 41) buttons |= 1u << 30;
    if (in.circleY <= -41) buttons |= 1u << 31;
    memory::write<u32>(base + 0x1C, buttons);
    memory::write<s16>(base + 0x20, in.circleX);
    memory::write<s16>(base + 0x22, in.circleY);
    const u32 e = base + 0x28 + index * 0x10;
    memory::write<u32>(e, buttons);
    memory::write<u32>(e + 4, buttons & ~g_hid->lastButtons);
    memory::write<u32>(e + 8, g_hid->lastButtons & ~buttons);
    memory::write<s16>(e + 12, in.circleX);
    memory::write<s16>(e + 14, in.circleY);
    g_hid->lastButtons = buttons;

    // Touch: header at 0xA8, entries at 0xC0 + index * 8.
    const u32 tindex = (memory::read<u32>(base + 0xB8) + 1) % 8;
    if (tindex == 0) {
        memory::write<u64>(base + 0xB0, memory::read<u64>(base + 0xA8));
        memory::write<u64>(base + 0xA8, t);
    }
    memory::write<u32>(base + 0xB8, tindex);
    const u32 te = base + 0xC0 + tindex * 8;
    memory::write<u16>(te, in.touching ? in.touchX : 0);
    memory::write<u16>(te + 2, in.touching ? in.touchY : 0);
    memory::write<u32>(te + 4, in.touching ? 1 : 0);

    // Accelerometer at 0x108 (entries at 0x120, 6 bytes each): lying flat, 1 g down.
    if (g_hid->accelerometer) {
        const u32 aindex = (memory::read<u32>(base + 0x118) + 1) % 8;
        if (aindex == 0) {
            memory::write<u64>(base + 0x110, memory::read<u64>(base + 0x108));
            memory::write<u64>(base + 0x108, t);
        }
        memory::write<u32>(base + 0x118, aindex);
        const u32 ae = base + 0x120 + aindex * 6;
        memory::write<s16>(ae, 0), memory::write<s16>(ae + 2, -512), memory::write<s16>(ae + 4, 0);
        signalEvent(g_hid->events[2].get());
    }
    signalEvent(g_hid->events[0].get());
    signalEvent(g_hid->events[1].get());
}

struct Hid : Service {
    Hid() : Service("hid:USER") {}
    void handle(IpcRequest& r) override {
        HidState& s = *g_hid;
        switch (r.command()) {
            case 0x000A:  // GetIPCHandles -> shared memory, pad 0, pad 1, accelerometer, gyroscope, debug pad
                reply(r, 1, 7);
                r.buf[2] = 0x14000000;  // six handles
                r.buf[3] = addHandle(s.shared);
                for (int k = 0; k < 5; k++) r.buf[4 + k] = addHandle(s.events[k]);
                return;
            case 0x0011: s.accelerometer = true; reply(r, 1); return;
            case 0x0012: s.accelerometer = false; reply(r, 1); return;
            case 0x0013: s.gyroscope = true; reply(r, 1); return;
            case 0x0014: s.gyroscope = false; reply(r, 1); return;
            case 0x0015: {  // GetGyroscopeLowRawToDpsCoefficient
                const float k = 14.375f;
                reply(r, 2);
                memcpy(&r.buf[2], &k, 4);
                return;
            }
            case 0x0016: {  // GetGyroscopeLowCalibrateParam: zero offsets, a plausible scale
                reply(r, 6);
                for (int k = 0; k < 3; k++) {
                    r.buf[2 + k * 2] = 0;
                    r.buf[3 + k * 2] = 0x0D200D20;  // +6700 / -6700 halves
                }
                return;
            }
            case 0x0017:  // GetSoundVolume
                reply(r, 2);
                r.buf[2] = 0x3F;
                return;
            default: unimplemented(r);
        }
    }
};

}  // namespace

std::shared_ptr<Service> makeHid() {
    delete g_hid;
    g_hid = new HidState;
    addPeriodic(kTicksPerSecond / 250, update);
    return std::make_shared<Hid>();
}

}  // namespace kernel
