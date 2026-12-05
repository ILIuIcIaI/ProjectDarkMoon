// APT:U, the applet manager: start-up handshake, the HOME button and sleep notifications, parameters between
// applets. A game started from the HOME Menu gets a Wakeup parameter once it has enabled APT.
#include "core/kernel/services.h"
#include "core/memory.h"

namespace kernel {

namespace {

enum Signal : u32 { kSignalNone = 0, kSignalWakeup = 1 };

struct Parameter {
    bool pending = false;
    u32 sender = 0, destination = 0, signal = 0;
};

struct AptState {
    std::shared_ptr<Mutex> lock = std::make_shared<Mutex>("APT lock");
    std::shared_ptr<Event> notification = std::make_shared<Event>(0, "APT notification");
    std::shared_ptr<Event> parameterEvent = std::make_shared<Event>(0, "APT parameter");
    Parameter parameter;
    u32 appId = 0x300;  // application
    u32 cpuLimit = 0;
    std::shared_ptr<SharedMemory> font;
};

// Made again at every boot (makeApt): the objects a game run waited on and the font block in its memory end with it.
AptState* g_apt = nullptr;
AptState& state() { return *g_apt; }

// The system font block. The font itself is a file of the console, not of the game; when the player has copied
// it from their own 3DS (userdata/shared_font.bin, the whole block as the system lays it out) it is used,
// otherwise the block only says "loaded" and holds no font. The game draws its text with its own fonts.
std::shared_ptr<SharedMemory> sharedFont() {
    AptState& st = state();
    if (st.font) return st.font;
    constexpr u32 kSize = 0x332000;
    st.font = std::make_shared<SharedMemory>(kSize, "shared font");
    st.font->address = allocLinear(kSize);
    if (!st.font->address) return st.font;
    u8* p = memory::ptr(st.font->address);
    FILE* f = nullptr;
    const fs::path fontFile = dataFolder() / "shared_font.bin";
#ifdef _WIN32
    f = _wfopen(fontFile.c_str(), L"rb");
#else
    f = fopen(fontFile.c_str(), "rb");
#endif
    if (f) {
        const size_t n = fread(p, 1, kSize, f);
        fclose(f);
        logf("apt: system font from shared_font.bin (%zu bytes)", n);
    } else {
        noteMissing("system font (" + narrow(fontFile.wstring()) + " from the player's own 3DS); the block is empty");
    }
    memory::write<u32>(st.font->address, 2);  // loaded
    return st.font;
}

struct Apt : Service {
    explicit Apt(std::string n) : Service(std::move(n)) {}

    void sendParameter(u32 sender, u32 destination, u32 signal) {
        AptState& st = state();
        st.parameter = {true, sender, destination, signal};
        signalEvent(st.parameterEvent.get());
    }

    void handle(IpcRequest& r) override {
        AptState& st = state();
        switch (r.command()) {
            case 0x0001:  // GetLockHandle(flags) -> attributes, power button state, lock
                reply(r, 3, 2);
                r.buf[2] = 0, r.buf[3] = 0;
                r.buf[4] = 0;
                r.buf[5] = addHandle(st.lock);
                return;
            case 0x0002:  // Initialize(app id, attributes) -> notification event, parameter event
                st.appId = r.buf[1];
                reply(r, 1, 3);
                r.buf[2] = 0x04000000;  // two handles
                r.buf[3] = addHandle(st.notification);
                r.buf[4] = addHandle(st.parameterEvent);
                return;
            case 0x0003:  // Enable(attributes)
                reply(r, 1);
                if (!st.parameter.pending) sendParameter(0x101 /* HOME Menu */, st.appId, kSignalWakeup);
                return;
            case 0x0006:  // GetAppletInfo(app id) -> title id, media type, registered, loaded, attributes
                reply(r, 7);
                r.buf[2] = u32(g_titleId), r.buf[3] = u32(g_titleId >> 32), r.buf[4] = 1, r.buf[5] = 1, r.buf[6] = 1, r.buf[7] = 0;
                return;
            case 0x0009: {  // IsRegistered(app id)
                const u32 id = r.buf[1];
                reply(r, 2);
                r.buf[2] = id == st.appId || id == 0x101 ? 1 : 0;
                return;
            }
            case 0x000B:  // InquireNotification(app id) -> signal
                reply(r, 2);
                r.buf[2] = kSignalNone;
                return;
            case 0x000C:  // SendParameter
                reply(r, 1);
                return;
            case 0x000D:    // ReceiveParameter(app id, buffer size)
            case 0x000E: {  // GlanceParameter
                const u32 size = r.buf[2];
                const bool receive = r.command() == 0x000D;
                if (!st.parameter.pending) {
                    reply(r, 1, 0, 0xC8A0CFEF);  // no parameter
                    return;
                }
                reply(r, 4, 4);
                r.buf[2] = st.parameter.sender;
                r.buf[3] = st.parameter.signal;
                r.buf[4] = 0;  // no data
                r.buf[5] = 0x10;
                r.buf[6] = 0;
                r.buf[7] = (size << 14) | 2;
                r.buf[8] = memory::read<u32>(r.thread->cpu.tls + 0x184);
                if (receive) st.parameter.pending = false;
                return;
            }
            case 0x000F:  // CancelParameter
                st.parameter.pending = false;
                reply(r, 2);
                r.buf[2] = 1;
                return;
            case 0x0043:  // NotifyToWait
            case 0x004F:  // SetApplicationCpuTimeLimit
                if (r.command() == 0x004F) st.cpuLimit = r.buf[2];
                reply(r, 1);
                return;
            case 0x0050:  // GetApplicationCpuTimeLimit
                reply(r, 2);
                r.buf[2] = st.cpuLimit;
                return;
            case 0x0044: {  // GetSharedFont -> address, memory block
                auto font = sharedFont();
                reply(r, 2, 2);
                r.buf[2] = font->address;
                r.buf[3] = 0;
                r.buf[4] = addHandle(font);
                return;
            }
            case 0x004B: {  // AppletUtility(command, input size, output size, ...)
                reply(r, 2, 2);
                r.buf[2] = 0;
                r.buf[3] = (r.buf[3] << 14) | 2;
                r.buf[4] = memory::read<u32>(r.thread->cpu.tls + 0x184);
                return;
            }
            default: unimplemented(r);
        }
    }
};

}  // namespace

std::shared_ptr<Service> makeApt(const std::string& name) {
    delete g_apt;
    g_apt = new AptState;
    return std::make_shared<Apt>(name);
}

}  // namespace kernel
