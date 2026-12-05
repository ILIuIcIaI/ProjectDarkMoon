// The smaller services: cfg:u (system settings), ndm:u (background downloads), dlp:SRVR (Download Play), and the
// answers other small services give when nothing is connected.
#include "core/kernel/services.h"
#include "core/memory.h"

namespace kernel {

namespace {

// System settings of a 3DS from the game's region, with the language the player chose.
struct Cfg : Service {
    explicit Cfg(std::string n) : Service(std::move(n)) {}
    void configBlock(u32 id, u8* out, u32 size) {
        memset(out, 0, size);
        switch (id) {
            case 0x00050005: {  // stereo camera settings
                static const float kCamera[8] = {62.0f, 289.0f, 76.80000305f, 46.08000183f, 10.0f, 5.0f, 55.58000183f, 21.56999969f};
                memcpy(out, kCamera, std::min<u32>(size, sizeof kCamera));
                return;
            }
            case 0x00070001: out[0] = 1; return;  // sound: stereo
            case 0x000A0000: {                    // user name (UTF-16)
                const char* name = "Player";
                for (u32 k = 0; name[k] && k * 2 + 1 < size; k++) out[k * 2] = u8(name[k]);
                return;
            }
            case 0x000A0001: out[0] = 1, out[1] = 1; return;  // birthday: 1 January
            case 0x000A0002: out[0] = g_bootLanguage; return;
            case 0x000B0000:  // country: in Europe Germany for German, else the United Kingdom; the United States, Japan, Korea
                if (size >= 4) {
                    out[2] = 2;
                    out[3] = g_options.region == 1 ? 49 : g_options.region == 0 ? 1 : g_options.region == 5 ? 136 : g_bootLanguage == 3 ? 78 : 110;
                }
                return;
            case 0x000D0000:  // EULA accepted, version 1.0
                if (size >= 4) out[0] = 0x7F, out[1] = 0x7F, out[2] = 0x7F, out[3] = 0x7F;
                return;
            default: {
                char b[64];
                snprintf(b, sizeof b, "cfg config block 0x%08X", id);
                noteMissing(b);
            }
        }
    }
    void handle(IpcRequest& r) override {
        switch (r.command()) {
            case 0x0001:  // GetConfigInfoBlk2(size, block id, buffer)
                configBlock(r.buf[2], memory::ptr(r.buf[4]), r.buf[1]);
                {
                    const u32 size = r.buf[1];
                    reply(r, 1, 2);
                    r.buf[2] = (size << 4) | 0xC;
                }
                r.buf[3] = r.buf[4];
                return;
            case 0x0002:  // SecureInfoGetRegion
                reply(r, 2);
                r.buf[2] = g_options.region;
                return;
            case 0x0003:  // GenHashConsoleUnique
                reply(r, 3);
                r.buf[2] = 0x12345678, r.buf[3] = 0x9ABCDEF0;
                return;
            case 0x0004:  // GetRegionCanadaUSA
                reply(r, 2);
                r.buf[2] = g_options.region == 1 ? 1 : 0;
                return;
            case 0x0005:  // GetSystemModel: original 3DS
                reply(r, 2);
                r.buf[2] = 0;
                return;
            case 0x0006:  // GetModelNintendo2DS: 1 = not a 2DS
                reply(r, 2);
                r.buf[2] = 1;
                return;
            default: unimplemented(r);
        }
    }
};

// Services whose commands only need "done" here: the game asks them to pause background work, and the like.
struct Quiet : Service {
    std::vector<u16> ok;  // commands answered with success and no values
    Quiet(std::string n, std::vector<u16> commands) : Service(std::move(n)), ok(std::move(commands)) {}
    void handle(IpcRequest& r) override {
        for (u16 c : ok)
            if (c == r.command()) {
                for (int k = 2; k < 8; k++) r.buf[k] = 0;
                reply(r, 1);
                return;
            }
        if (name == "dlp:SRVR" && r.command() == 0x000E) {  // IsChild: not started through Download Play
            reply(r, 2);
            r.buf[2] = 0;
            return;
        }
        unimplemented(r);
    }
};

}  // namespace

std::shared_ptr<Service> makeCfg(const std::string& name) { return std::make_shared<Cfg>(name); }
std::shared_ptr<Service> makeQuiet(const std::string& name) {
    if (name == "ndm:u") return std::make_shared<Quiet>(name, std::vector<u16>{0x0001, 0x0002, 0x0003, 0x0004, 0x0006, 0x0007, 0x0008, 0x0014});
    return std::make_shared<Quiet>(name, std::vector<u16>{});
}

}  // namespace kernel
