// The 3DS system services (srv:, APT:U, fs:USER, gsp::Gpu, hid:USER, ...) written in C++. The game talks to
// them through IPC: it writes a command into the 64 words at TLS + 0x80 and calls svcSendSyncRequest on a session
// handle; the service answers in the same words.
#pragma once

#include <memory>
#include <string>

#include "core/kernel/kernel.h"

namespace kernel {

struct IpcRequest {
    u32* buf;  // The command words (host pointer into the game's memory).
    Thread* thread;
    u16 command() const { return u16(buf[0] >> 16); }
};

struct Service {
    std::string name;
    explicit Service(std::string n) : name(std::move(n)) {}
    virtual ~Service() = default;
    virtual void handle(IpcRequest& r) { unimplemented(r); }

  protected:
    // Writes the reply header (same command, `normal` plain words, `translate` descriptor words) and the result.
    static void reply(IpcRequest& r, u32 normal, u32 translate = 0, u32 result = 0) {
        r.buf[0] = u32(r.command()) << 16 | normal << 6 | translate;
        r.buf[1] = result;
    }
    // Answers success with zeroes and notes the command as missing.
    void unimplemented(IpcRequest& r, u32 normal = 1);
    // Returns a new handle to o in the reply words at `at` (descriptor, then the handle).
    static void replyHandle(IpcRequest& r, int at, ObjectPtr o) {
        r.buf[at] = 0;  // copy one handle
        r.buf[at + 1] = addHandle(std::move(o));
    }
};

void initServices();
void shutdownServices();
std::shared_ptr<Service> findService(const std::string& name);
// The session the game gets from svcConnectToPort for a named port (srv:, err:f), or nullptr.
ObjectPtr connectToPort(const std::string& name);

}  // namespace kernel
