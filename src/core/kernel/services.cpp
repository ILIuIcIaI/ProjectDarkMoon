#include "core/kernel/services.h"

#include <map>

#include "core/memory.h"

namespace kernel {

namespace {

std::map<std::string, std::shared_ptr<Service>> g_services;
std::shared_ptr<Service> g_srv, g_errf;  // the ports' services (connectToPort), one per boot like the others

[[maybe_unused]] std::string cstr(u32 addr, size_t max) {
    std::string s;
    for (size_t k = 0; k < max; k++) {
        const char ch = char(memory::read<u8>(addr + u32(k)));
        if (!ch) break;
        s += ch;
    }
    return s;
}

// srv: the service manager. Hands out sessions to the other services by name.
struct Srv : Service {
    std::shared_ptr<Semaphore> notification;
    Srv() : Service("srv:") {}
    void handle(IpcRequest& r) override {
        switch (r.command()) {
            case 0x0001:  // RegisterClient
                reply(r, 1);
                return;
            case 0x0002:  // EnableNotification
                if (!notification) notification = std::make_shared<Semaphore>(0, 64, "srv notification");
                reply(r, 1, 2);
                replyHandle(r, 2, notification);
                return;
            case 0x0005: {  // GetServiceHandle(name[8], length, flags)
                char name[9] = {};
                memcpy(name, &r.buf[1], 8);
                const std::string n(name, std::min<u32>(r.buf[3], 8));
                auto s = findService(n);
                if (!s) {
                    noteMissing("service " + n);
                    reply(r, 1, 0, 0xD8E06406);
                    return;
                }
                logf("srv: the game opened %s", n.c_str());
                reply(r, 1, 2);
                replyHandle(r, 2, std::make_shared<Session>(s));
                return;
            }
            case 0x0009:  // Subscribe
            case 0x000A:  // Unsubscribe
                reply(r, 1);
                return;
            case 0x000B:  // ReceiveNotification
                reply(r, 2);
                r.buf[2] = 0;
                return;
            default: unimplemented(r);
        }
    }
};

// err:f, where a game reports a fatal error before it stops.
struct ErrF : Service {
    ErrF() : Service("err:f") {}
    void handle(IpcRequest& r) override {
        if (r.command() == 0x0001) {
            const u8 type = u8(r.buf[1]);
            char b[160];
            snprintf(b, sizeof b, "the game reported a fatal error (type %u, result %08X, pc %08X)", type, r.buf[2], r.buf[3]);
            reply(r, 1);
            stop(b);
            return;
        }
        unimplemented(r);
    }
};

}  // namespace

std::shared_ptr<Service> makeApt(const std::string& name);
std::shared_ptr<Service> makeFs();
std::shared_ptr<Service> makeGsp();
std::shared_ptr<Service> makeHid();
std::shared_ptr<Service> makeDsp();
std::shared_ptr<Service> makeCfg(const std::string& name);
std::shared_ptr<Service> makeQuiet(const std::string& name);

void Service::unimplemented(IpcRequest& r, u32 normal) {
    char b[96];
    snprintf(b, sizeof b, "%s command 0x%04X (header %08X)", name.c_str(), r.command(), r.buf[0]);
    noteMissing(b);
    for (int k = 1; k < 16; k++) r.buf[k] = 0;
    reply(r, normal);
}

void initServices() {
    g_services.clear();
    // Every service the game's header asks for exists, so opening one always works; what each one does not do
    // yet is reported as missing when the game uses it.
    static const char* const kNames[] = {"APT:U", "ac:u", "boss:U", "cam:u", "cecd:u", "cfg:u", "dlp:FKCL", "dlp:SRVR", "dsp::DSP",
                                         "frd:u", "fs:USER", "gsp::Gpu", "hid:USER", "http:C", "mic:u", "ndm:u", "news:u", "nwm::UDS",
                                         "ptm:u", "soc:U", "ssl:C", "y2r:u", "ldr:ro", "ir:USER"};
    for (const char* n : kNames) g_services[n] = makeQuiet(n);
    g_services["APT:U"] = makeApt("APT:U");
    g_services["fs:USER"] = makeFs();
    g_services["gsp::Gpu"] = makeGsp();
    g_services["hid:USER"] = makeHid();
    g_services["dsp::DSP"] = makeDsp();
    g_services["cfg:u"] = makeCfg("cfg:u");
}

void shutdownServices() {
    g_services.clear();
    g_srv = g_errf = nullptr;
}

std::shared_ptr<Service> findService(const std::string& name) {
    auto it = g_services.find(name);
    return it == g_services.end() ? nullptr : it->second;
}

ObjectPtr connectToPort(const std::string& name) {
    if (name == "srv:") {
        if (!g_srv) g_srv = std::make_shared<Srv>();
        return std::make_shared<Session>(g_srv);
    }
    if (name == "err:f") {
        if (!g_errf) g_errf = std::make_shared<ErrF>();
        return std::make_shared<Session>(g_errf);
    }
    return nullptr;
}

}  // namespace kernel
