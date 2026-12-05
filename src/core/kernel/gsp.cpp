// gsp::Gpu, the graphics service. The game shares one page with it: an interrupt queue per thread, the
// framebuffer each screen should show, and a queue of GX commands (memory fills, display transfers, texture copies,
// DMA and the PICA200 command lists). The service runs those commands and raises the interrupts the game waits for,
// including VBlank 60 times a second.
#include "core/kernel/gsp.h"

#include <chrono>
#include <cstdlib>

#include "core/gpu/pica.h"
#include "core/gpu/pixel.h"
#include "core/gpu/pool.h"
#include "core/gpu/raster.h"
#include "core/gpu/texture.h"
#include "core/kernel/services.h"
#include "core/memory.h"

namespace kernel {

namespace {

enum Interrupt : u8 { kPsc0 = 0, kPsc1 = 1, kVBlankTop = 2, kVBlankBottom = 3, kPpf = 4, kP3d = 5, kDma = 6 };

struct GspState {
    std::shared_ptr<SharedMemory> shared = std::make_shared<SharedMemory>(0x1000, "GSP shared memory");
    std::shared_ptr<Event> interruptEvent;
    gsp::Framebuffer screens[2];
    u32 regs[0x400] = {};  // GPU registers 0x1EB00000.. that the game writes through WriteHWRegs (first 4 KiB)
    u64 frames = 0;
    u32 commandLists = 0, displayTransfers = 0, fills = 0;
    u32 swaps[2] = {};  // framebuffer changes per screen
};

GspState* g_gsp = nullptr;
int g_logTransfers = 12;

u8* sharedPtr(u32 offset) {
    if (!g_gsp || !g_gsp->shared->address) return nullptr;
    return memory::ptr(g_gsp->shared->address + offset);
}

void raise(Interrupt id) {
    u8* q = sharedPtr(0);  // thread index 0
    if (!q || !g_gsp->interruptEvent) return;
    if (q[1] >= 0x34) {
        q[2] = 1;
    } else {
        const u8 next = u8((q[0] + q[1]) % 0x34);
        q[1]++;
        q[0xC + next] = id;
        q[2] = 0;
    }
    signalEvent(g_gsp->interruptEvent.get());
}

// The framebuffer info the game writes at 0x200 (top) and 0x240 (bottom): index, update flag, two entries.
void updateFramebuffers() {
    for (int s = 0; s < 2; s++) {
        u8* info = sharedPtr(0x200 + u32(s) * 0x40);
        if (!info || !info[1]) continue;
        const u8 index = info[0] & 1;
        const u8* e = info + 4 + index * 0x1C;
        gsp::Framebuffer& fb = g_gsp->screens[s];
        fb.left = rd32(e + 4);
        fb.right = rd32(e + 8);
        fb.stride = rd32(e + 12);
        fb.format = rd32(e + 16);
        fb.valid = true;
        info[1] = 0;
        g_gsp->swaps[s]++;
    }
}

void vblank() {
    if (!g_gsp) return;
    g_gsp->frames++;
    pica::newTextureEpoch();  // textures the game changed in memory are found again once per frame
    updateFramebuffers();
    raise(kVBlankTop);
    raise(kVBlankBottom);
}

// GX command addresses are game (virtual) addresses.
void memoryFill(u32 a, u32 value, u32 b, u32 control) {
    if (!a || b <= a || !memory::isMapped(a) || !memory::isMapped(b - 1)) return;
    pica::flushDraws();
    if (pica::HwRenderer* hw = pica::hwRenderer(); hw && hw->memoryFill(a, b, value, control >> 8 & 3)) {
        g_gsp->fills++;
        return;
    }
    pica::discardMemory(a, b - a);
    const u32 width = control >> 8 & 3;
    u8* p = memory::ptr(a);
    const u32 n = b - a;
    if (width == 0) {
        for (u32 k = 0; k + 1 < n; k += 2) memcpy(p + k, &value, 2);
    } else if (width == 1) {
        for (u32 k = 0; k + 2 < n; k += 3) p[k] = u8(value), p[k + 1] = u8(value >> 8), p[k + 2] = u8(value >> 16);
    } else {
        for (u32 k = 0; k + 3 < n; k += 4) memcpy(p + k, &value, 4);
    }
    pica::invalidate(a, n);
    if (pica::HwRenderer* hw = pica::hwRenderer()) hw->filled(a, b, value, width);
    g_gsp->fills++;
}

// Copies the GPU's tiled render target into a linear framebuffer (or the other way round), converting the pixel
// format and scaling down 2x1 or 2x2 for anti-aliasing.
void displayTransfer(u32 in, u32 out, u32 inDims, u32 outDims, u32 flags) {
    pica::flushDraws();
    if (pica::HwRenderer* hw = pica::hwRenderer(); hw && hw->displayTransfer(in, out, inDims, outDims, flags)) return;
    if (g_logTransfers > 0) {
        g_logTransfers--;
        logf("gsp: display transfer %08X (%ux%u) -> %08X (%ux%u) flags %08X", in, inDims & 0xFFFF, inDims >> 16, out, outDims & 0xFFFF, outDims >> 16, flags);
    }
    const u32 inW = inDims & 0xFFFF, inH = inDims >> 16;
    u32 outW = outDims & 0xFFFF, outH = outDims >> 16;
    const bool flip = flags & 1, inputLinear = flags & 2, noSwizzle = flags & 0x20;
    const u32 inFmt = flags >> 8 & 7, outFmt = flags >> 12 & 7, scaling = flags >> 24 & 3;
    const u32 inBpp = pica::transferBytes(inFmt), outBpp = pica::transferBytes(outFmt);
    if (!inW || !outW || !memory::isMapped(in) || !memory::isMapped(out)) return;
    if (!memory::isMapped(in + inW * inH * inBpp - 1) || !memory::isMapped(out + outW * outH * outBpp - 1)) return;
    const u32 sx = scaling >= 1 ? 1 : 0, sy = scaling == 2 ? 1 : 0;
    outW >>= sx, outH >>= sy;  // scaling down halves the output
    pica::syncMemory(in, inW * inH * inBpp);
    pica::discardMemory(out, outW * outH * outBpp);
    const u8* src = memory::ptr(in);
    u8* dst = memory::ptr(out);
    auto srcOffset = [&](u32 x, u32 y) -> u32 {
        if (inputLinear) return (x + y * inW) * inBpp;
        return pica::tiledOffset(x, y, inW, inBpp);
    };
    auto row = [&](u32 y) {
        const u32 oy = flip ? outH - 1 - y : y;
        for (u32 x = 0; x < outW; x++) {
            const u32 ix = x << sx, iy = y << sy;
            if (ix >= inW || iy >= inH) continue;
            pica::Color c = pica::decodeTransfer(src + srcOffset(ix, iy), inFmt);
            if (sx || sy) {
                u32 r = c.r, g = c.g, b = c.b, a = c.a, n = 1;
                auto add = [&](u32 xx, u32 yy) {
                    if (xx >= inW || yy >= inH) return;
                    const pica::Color d = pica::decodeTransfer(src + srcOffset(xx, yy), inFmt);
                    r += d.r, g += d.g, b += d.b, a += d.a, n++;
                };
                if (sx) add(ix + 1, iy);
                if (sy) add(ix, iy + 1), add(ix + 1, iy + 1);
                c = {u8(r / n), u8(g / n), u8(b / n), u8(a / n)};
            }
            u32 o;
            if (inputLinear && !noSwizzle) o = pica::tiledOffset(x, oy, outW, outBpp);
            else if (!inputLinear && noSwizzle) o = pica::tiledOffset(x, oy, outW, outBpp);
            else o = (x + oy * outW) * outBpp;
            pica::encodeTransfer(dst + o, outFmt, c);
        }
    };
    const int chunks = int((outH + 15) / 16);
    pica::parallelFor(chunks, [&](int c) {
        for (u32 y = u32(c) * 16; y < outH && y < u32(c + 1) * 16; y++) row(y);
    });
    pica::invalidate(out, outW * outH * outBpp);
}

// Copies bytes in lines: `width` bytes, then skips `gap` bytes, on both sides (units of 16 bytes).
void textureCopy(u32 in, u32 out, u32 size, u32 inDims, u32 outDims) {
    pica::flushDraws();
    if (pica::HwRenderer* hw = pica::hwRenderer(); hw && hw->textureCopy(in, out, size, inDims, outDims)) return;
    if (g_logTransfers > 0) {
        g_logTransfers--;
        logf("gsp: texture copy %08X -> %08X size %X in %08X out %08X", in, out, size, inDims, outDims);
    }
    u32 inW = (inDims & 0xFFFF) * 16, inGap = (inDims >> 16) * 16, outW = (outDims & 0xFFFF) * 16, outGap = (outDims >> 16) * 16;
    if (!size || !memory::isMapped(in) || !memory::isMapped(out)) return;
    pica::syncMemory(in, size + size / std::max(inW, 16u) * inGap);
    pica::syncMemory(out, size + size / std::max(outW, 16u) * outGap);
    if (!inW) inW = size, inGap = 0;
    if (!outW) outW = size, outGap = 0;
    u32 ri = 0, ro = 0, ai = in, ao = out, done = 0;
    while (done < size) {
        const u32 n = std::min({inW - ri, outW - ro, size - done});
        if (!memory::isMapped(ai + n - 1) || !memory::isMapped(ao + n - 1)) break;
        memmove(memory::ptr(ao), memory::ptr(ai), n);
        ai += n, ao += n, ri += n, ro += n, done += n;
        if (ri == inW) ai += inGap, ri = 0;
        if (ro == outW) ao += outGap, ro = 0;
    }
    pica::invalidate(out, ao - out);
}

bool inVram(u32 a) { return a >= 0x1F000000 && a < 0x1F600000; }

void runCommand(const u32* c) {
    const auto started = std::chrono::steady_clock::now();
    struct Timer {
        std::chrono::steady_clock::time_point t;
        bool gpu;
        ~Timer() {
            if (!gpu) pica::stats().transferSeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count();
        }
    } timer{started, (c[0] & 0xFF) == 1};
    switch (c[0] & 0xFF) {
        case 0x00: {  // RequestDma(source, destination, size), game addresses
            const u32 src = c[1], dst = c[2], size = c[3];
            if (memory::isMapped(src) && memory::isMapped(dst) && size) {
                pica::syncMemory(src, size);
                pica::syncMemory(dst, size);
                memmove(memory::ptr(dst), memory::ptr(src), size);
                pica::invalidate(dst, size);
            }
            raise(kDma);
            return;
        }
        case 0x01:  // ProcessCommandList(address, size, flags)
            g_gsp->commandLists++;
            {
                // The GPU takes time: about 12 cycles per vertex index (the real PICA200 lands near 30 frames per
                // second in this game). The game waits for the end-of-list interrupt.
                const u64 before = pica::stats().indices;
                pica::runCommandList(c[1], c[2]);
                static const u64 perIndex = getenv("GM_GPU_COST") ? u64(atoi(getenv("GM_GPU_COST"))) : 12;
                const u64 cost = (pica::stats().indices - before) * perIndex + 2000;
                kernel::addTimer(cost, [] { raise(kP3d); });
            }
            return;
        case 0x02:  // MemoryFill(start0, value0, end0, start1, value1, end1, control0 | control1 << 16)
            // In a skipped frame the render targets in VRAM keep the last drawn frame.
            if (!(pica::g_skipDraws && inVram(c[1]))) memoryFill(c[1], c[2], c[3], c[7] & 0xFFFF);
            if (!(pica::g_skipDraws && inVram(c[4]))) memoryFill(c[4], c[5], c[6], c[7] >> 16);
            if (c[1]) raise(kPsc0);
            if (c[4]) raise(kPsc1);
            return;
        case 0x03:  // DisplayTransfer(in, out, in size, out size, flags)
            g_gsp->displayTransfers++;
            if (pica::g_skipDraws && inVram(c[1])) {
            } else if (c[5] & 8) textureCopy(c[1], c[2], c[3], c[4], c[5]);
            else if (!(pica::g_skipDraws && inVram(c[1]))) displayTransfer(c[1], c[2], c[3], c[4], c[5]);
            raise(kPpf);
            return;
        case 0x04:  // TextureCopy(in, out, size, in width/gap, out width/gap, flags)
            if (!(pica::g_skipDraws && inVram(c[1]))) textureCopy(c[1], c[2], c[3], c[4], c[5]);
            raise(kPpf);
            return;
        case 0x05:  // FlushCacheRegions
            return;
        default: {
            char b[48];
            snprintf(b, sizeof b, "GX command 0x%02X", c[0] & 0xFF);
            noteMissing(b);
        }
    }
}

void triggerQueue() {
    u8* q = sharedPtr(0x800);
    if (!q) return;
    while (q[1]) {
        const u32* cmd = reinterpret_cast<const u32*>(q + 0x20 + q[0] * 0x20);
        runCommand(cmd);
        q[1]--;
        q[0] = u8((q[0] + 1) % 15);
    }
}

struct Gsp : Service {
    Gsp() : Service("gsp::Gpu") {}
    void handle(IpcRequest& r) override {
        GspState& s = *g_gsp;
        switch (r.command()) {
            case 0x0001:    // WriteHWRegs(register, size, data)
            case 0x0002: {  // WriteHWRegsWithMask(register, size, data, mask)
                const u32 reg = r.buf[1], size = r.buf[2], data = r.buf[4];
                for (u32 k = 0; k < size; k += 4)
                    if ((reg + k) / 4 < 0x400) s.regs[(reg + k) / 4] = memory::read<u32>(data + k);
                reply(r, 1);
                return;
            }
            case 0x0004: {  // ReadHWRegs(register, size) -> data in the static buffer
                const u32 reg = r.buf[1], size = r.buf[2], out = memory::read<u32>(r.thread->cpu.tls + 0x184);
                for (u32 k = 0; k < size; k += 4) memory::write<u32>(out + k, (reg + k) / 4 < 0x400 ? s.regs[(reg + k) / 4] : 0);
                reply(r, 1, 2);
                r.buf[2] = (size << 14) | 2;
                r.buf[3] = out;
                return;
            }
            case 0x0005: {  // SetBufferSwap(screen, info)
                const u32 screen = r.buf[1] & 1;
                gsp::Framebuffer& fb = s.screens[screen];
                fb.left = r.buf[3], fb.right = r.buf[4], fb.stride = r.buf[5], fb.format = r.buf[6], fb.valid = true;
                reply(r, 1);
                return;
            }
            case 0x0008: case 0x0009: case 0x000B: case 0x0010: case 0x0016: case 0x0017: case 0x001E: case 0x001F:
                // FlushDataCache, InvalidateDataCache, SetLcdForceBlack, SetAxiConfigQoSMode, AcquireRight,
                // ReleaseRight, SetInternalPriorities, StoreDataCache
                reply(r, 1);
                return;
            case 0x000C:  // TriggerCmdReqQueue
                triggerQueue();
                reply(r, 1);
                return;
            case 0x0013: {  // RegisterInterruptRelayQueue(flags, event) -> thread index, shared memory
                s.interruptEvent = getHandleAs<Event>(r.buf[3], Kind::Event);
                reply(r, 2, 2, 0x2A07);  // first initialisation
                r.buf[2] = 0;
                r.buf[3] = 0;
                r.buf[4] = addHandle(s.shared);
                return;
            }
            case 0x0014:  // UnregisterInterruptRelayQueue
                s.interruptEvent.reset();
                reply(r, 1);
                return;
            case 0x0018:  // ImportDisplayCaptureInfo
                reply(r, 9);
                for (int k = 0; k < 2; k++) {
                    r.buf[2 + k * 4] = s.screens[k].left, r.buf[3 + k * 4] = s.screens[k].right;
                    r.buf[4 + k * 4] = s.screens[k].format, r.buf[5 + k * 4] = s.screens[k].stride;
                }
                return;
            case 0x0019: case 0x001A:  // SaveVramSysArea, RestoreVramSysArea
                reply(r, 1);
                return;
            default: unimplemented(r);
        }
    }
};

}  // namespace

std::shared_ptr<Service> makeGsp() {
    delete g_gsp;
    g_gsp = new GspState;
    pica::reset();
    addPeriodic(kTicksPerSecond / 60, vblank);
    return std::make_shared<Gsp>();
}

}  // namespace kernel

namespace gsp {
Framebuffer framebuffer(int screen) { return kernel::g_gsp ? kernel::g_gsp->screens[screen & 1] : Framebuffer{}; }

bool screenImage(int screen, std::vector<u32>& rgba, int& width, int& height) {
    // The LCDs are mounted turned: each framebuffer line is one column of the picture, bottom to top.
    width = screen == 0 ? 400 : 320;
    height = 240;
    rgba.assign(size_t(width * height), 0xFF000000u);
    const Framebuffer fb = framebuffer(screen);
    if (!fb.valid) return false;
    // The game hands the service game addresses for its framebuffers.
    const u32 base = memory::isMapped(fb.left) ? fb.left : kernel::fromPhysical(fb.left);
    const u32 fmt = fb.format & 7, bpp = pica::transferBytes(fmt), stride = fb.stride ? fb.stride : 240 * bpp;
    if (!base || !memory::isMapped(base) || !memory::isMapped(base + stride * u32(width) - 1)) return false;
    // Straight from the graphics card when it has the picture (at the resolution it draws at).
    if (pica::HwRenderer* hw = pica::hwRenderer(); hw && hw->screenPicture(screen, base, stride, fmt, u32(width), rgba, width, height)) return true;
    pica::syncMemory(base, stride * u32(width));
    const u8* p = memory::ptr(base);
    for (int x = 0; x < width; x++)
        for (int i = 0; i < 240; i++) {
            const pica::Color c = pica::decodeTransfer(p + u32(x) * stride + u32(i) * bpp, fmt);
            rgba[size_t((239 - i) * width + x)] = u32(c.r) | u32(c.g) << 8 | u32(c.b) << 16 | 0xFF000000u;
        }
    return true;
}
void logTransfers(int n) { kernel::g_logTransfers = n; }
u64 frames() { return kernel::g_gsp ? kernel::g_gsp->frames : 0; }
u32 swaps(int screen) { return kernel::g_gsp && screen >= 0 && screen < 2 ? kernel::g_gsp->swaps[screen] : 0; }
std::string report() {
    if (!kernel::g_gsp) return {};
    char b[320];
    const pica::Stats& p = pica::stats();
    snprintf(b, sizeof b, "GSP: %llu frames (%u/%u screen swaps), %u command lists, %u display transfers, %u memory fills; GPU: %llu draws, %llu vertices, %llu triangles, %llu pixels",
             (unsigned long long)kernel::g_gsp->frames, kernel::g_gsp->swaps[0], kernel::g_gsp->swaps[1], kernel::g_gsp->commandLists, kernel::g_gsp->displayTransfers, kernel::g_gsp->fills,
             (unsigned long long)p.draws, (unsigned long long)p.vertices, (unsigned long long)p.triangles, (unsigned long long)p.pixels);
    return b;
}
}  // namespace gsp
