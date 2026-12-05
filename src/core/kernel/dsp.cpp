// dsp::DSP, the sound processor. On the 3DS a firmware runs on the DSP and mixes the game's voices; the game talks
// to it through pipes and two shared memory regions in DSP RAM. Here C++ stands in for the firmware: it reports
// itself loaded, hands out the addresses of its structures, and every audio frame (160 samples at 32728 Hz) mixes
// the game's voices and reports their state back.
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>

#include "core/audio.h"
#include "core/kernel/services.h"
#include "core/memory.h"

namespace kernel {

namespace {

constexpr u32 kDspRam = 0x1FF00000;
constexpr u32 kRegion0 = 0x1FF50000, kRegion1 = 0x1FF70000;  // DSP word address 0x8000 and 0x10000
// The structures' word offsets inside each region, as the firmware lays them out (from Azahar). The game only uses
// the addresses it is given, but each structure needs its full size: the compressor's alone is 0xD20 words.
enum : u16 {
    kDspStatus = 0x400, kDspDebug = 0x410, kFinalSamples = 0x540, kSourceStatuses = 0x680, kCompressor = 0x710,
    kDspConfiguration = 0x1430, kIntermediateMix = 0x1492, kSourceConfigurations = 0x1E92, kAdpcmCoefficients = 0x2792,
    kUnknown10 = 0x2912, kUnknown11 = 0x2A12, kUnknown12 = 0x2AD2, kUnknown13 = 0x2C52, kUnknown14 = 0x2C5C, kFrameCounter = 0x3FFF,
};

struct DspState {
    std::shared_ptr<Event> semaphoreEvent = std::make_shared<Event>(0, "DSP semaphore");
    std::shared_ptr<Event> interrupts[3][4];  // [type][channel]
    std::vector<u8> pipe[4];                  // data the DSP has for the game, per pipe
    bool on = false;
    u16 frame = 0;
    u64 frames = 0, waited = 0;  // audio frames, of them waiting for the game
};

DspState* g_dsp = nullptr;

void raise(int type, int channel) {
    if (auto& e = g_dsp->interrupts[type][channel]) signalEvent(e.get());
}

void writePipe16(int pipe, u16 v) {
    g_dsp->pipe[pipe].push_back(u8(v));
    g_dsp->pipe[pipe].push_back(u8(v >> 8));
}

// ---- The mixer, in place of the DSP firmware ----
// 24 sources play queues of PCM8, PCM16 or ADPCM buffers from the game's memory. Each source is resampled and mixed
// with its three gain sets into three mixes of four channels: mix 0 goes to the output, mixes 1 and 2 (the auxiliary
// buses) too, or to the game for its effects, which hands them back a frame later. How a source lives follows the
// firmware as Citra and Azahar describe it. Above all, a source whose buffers have all played switches itself off:
// that is how the game's sound library learns that a voice has ended and can be given to the next sound.

constexpr int kSources = 24, kFrame = 160;
constexpr u32 kConfigSize = 0xC0, kStatusSize = 12;
constexpr u32 kAuxBytes = 4 * kFrame * 4;  // one auxiliary bus in IntermediateMixSamples: s32 [channel][sample]

u32 dspWord32(u32 a) { return u32(memory::read<u16>(a)) << 16 | memory::read<u16>(a + 2); }  // high half first

struct Buffer {
    u32 addr = 0, length = 0;
    u16 id = 0;
    u32 format = 2, channels = 1;  // format 0 PCM8, 1 PCM16, 2 ADPCM (mono only)
    bool looping = false;
    bool adpcmDirty = false;  // yn1 and yn2 start the ADPCM history
    bool fromQueue = false;   // came through the buffer queue, not as the embedded buffer
    bool played = false;      // has played before (a looping buffer goes back into the queue)
    s16 yn1 = 0, yn2 = 0;
    u32 start = 0;  // first sample on the first play (the embedded buffer's play position)
};

struct Source {
    bool enabled = false;
    u32 format = 2, channels = 1;
    float rate = 1.0f;
    float gain[3][4]{};
    float lastGain[3][4]{};  // the gains of the last frame: a change is ramped over one frame, as the firmware does
    s16 coeff[16]{};
    u16 sync = 0;              // the game's sync count, reported back with the state
    std::deque<Buffer> queue;  // waiting buffers, lowest id first
    // The buffer playing now; playing turns false when its samples are used up.
    bool playing = false;
    Buffer cur;
    double pos = 0;                // in samples of cur; from -1 to 0 between the buffer before and cur
    float join[2]{};               // the last sample of the buffer before, joined to cur's first
    s16 yn1 = 0, yn2 = 0;          // ADPCM history after cur's samples
    s16 startY1 = 0, startY2 = 0;  // and before them
    std::vector<s16> decoded;      // cur as 16-bit stereo
    // Reported to the game: the buffer playing (0 once the source has run dry), the one that played last when it ran
    // dry (0 while one plays), and whether currentId changed.
    u16 currentId = 0, lastId = 0;
    bool idDirty = false;
};

// The DSP configuration as far as the mixer uses it: the volume of each mix in the output, whether the game takes
// mixes 1 and 2 for its effects, and its clipping mode.
struct Mixer {
    float volume[3] = {1.0f, 0.0f, 0.0f};
    bool aux[2] = {false, false};
    u16 clipping = 0;   // 1 (soft clipping) in Luigi's Mansion 2
    u16 format = 1;     // (logged only)
    float gain = 1.0f;  // the output's gain now (see the end of audioFrame)
};

Source g_src[kSources];
Mixer g_mixer;
int g_dspLog = 0;
// Counted between two log lines: sources started by the game, and (with GM_DSPLOG) the configuration flags it used.
u32 g_started = 0, g_sourceFlags = 0, g_mixerFlags = 0;

// Decodes cur into 16-bit stereo. A buffer that does not lie in the game's memory decodes to nothing and so ends at
// once.
void decodeBuffer(Source& s) {
    const Buffer& b = s.cur;
    s.decoded.clear();
    int y1 = b.adpcmDirty ? b.yn1 : s.yn1, y2 = b.adpcmDirty ? b.yn2 : s.yn2;
    s.startY1 = s16(y1), s.startY2 = s16(y2);
    // The DSP's memory access leaves out the low two bits of the address (found on hardware for Azahar, where it
    // mended some of this game's sounds).
    const u32 a = kernel::fromPhysical(b.addr & ~3u);
    const u64 bytes = b.format == 2 ? (u64(b.length) + 13) / 14 * 8 : u64(b.length) * (b.format == 1 ? 2 : 1) * b.channels;
    if (!a || !b.length || bytes > 0x4000000 || !memory::isMapped(a) || !memory::isMapped(a + u32(bytes) - 1)) return;
    s.decoded.assign(size_t(b.length) * 2, 0);
    if (b.format == 2) {  // ADPCM, mono, 8-byte frames of 14 samples
        static const int kNib[16] = {0, 1, 2, 3, 4, 5, 6, 7, -8, -7, -6, -5, -4, -3, -2, -1};
        const u32 frames = (b.length + 13) / 14;
        const u8* d = memory::ptr(a);
        static int dumped = 0;
        if (getenv("GM_DSPLOG") && dumped < 6) {
            dumped++;
            char hex[200] = {};
            for (int k = 0; k < 48; k++) snprintf(hex + k * 3, 4, "%02X ", d[k]);
            logf("dsp: adpcm %08X (%u samples, y %d %d): %s", b.addr, b.length, y1, y2, hex);
        }
        u32 out = 0;
        for (u32 f = 0; f < frames; f++) {
            const int header = d[f * 8], scale = 1 << (header & 15), idx = header >> 4 & 7;
            const int c1 = s.coeff[idx * 2], c2 = s.coeff[idx * 2 + 1];
            for (int k = 0; k < 14 && out < b.length; k++) {
                const u8 byte = d[f * 8 + 1 + k / 2];
                const int nib = kNib[(k & 1) ? (byte & 15) : (byte >> 4)];
                int v = ((nib * scale) << 11) + 0x400 + c1 * y1 + c2 * y2;
                v >>= 11;
                v = v < -32768 ? -32768 : v > 32767 ? 32767 : v;
                y2 = y1, y1 = v;
                s.decoded[out * 2] = s.decoded[out * 2 + 1] = s16(v);
                out++;
            }
        }
        s.yn1 = s16(y1), s.yn2 = s16(y2);
        return;
    }
    const u8* d = memory::ptr(a);
    for (u32 i = 0; i < b.length; i++) {
        for (u32 c = 0; c < 2; c++) {
            const u32 ch = b.channels == 2 ? c : 0;
            s16 v;
            if (b.format == 1) memcpy(&v, d + (i * b.channels + ch) * 2, 2);
            else v = s16(s8(d[i * b.channels + ch]) * 256);
            s.decoded[i * 2 + c] = v;
        }
    }
}

void enqueue(Source& s, const Buffer& b) {
    auto at = s.queue.begin();
    while (at != s.queue.end() && at->id <= b.id) ++at;
    s.queue.insert(at, b);
}

// Starts the next buffer of the queue; false when there is none.
bool dequeue(Source& s) {
    if (s.queue.empty()) return false;
    Buffer b = s.queue.front();
    s.queue.pop_front();
    const bool first = !b.played;
    if (b.adpcmDirty) s.yn1 = b.yn1, s.yn2 = b.yn2;
    s.cur = b;
    s.pos = first ? b.start : 0;
    s.playing = true;
    s.currentId = b.id;
    s.lastId = 0;
    if (b.fromQueue && first) s.idDirty = true;
    decodeBuffer(s);
    if (b.looping && !s.decoded.empty()) {  // it plays again after this, before any buffer with a higher id
        b.played = true;
        enqueue(s, b);
    }
    if (first && !b.fromQueue) g_started++;
    return true;
}

// Plays one frame of a source into smp; returns how many samples it had (fewer when its buffers ran out). As in
// Azahar, the interpolation runs on across the join of two buffers: the next one starts where the position has got
// to, and its first sample is joined to the last one of the buffer before. (The game streams its music in buffers of
// 896 samples at 32000 Hz, a join every 28 ms; starting each buffer afresh made a small jump in the wave there.)
int render(Source& s, float (*smp)[2]) {
    int n = 0, starts = 0;
    while (n < kFrame) {
        const size_t len = s.decoded.size() / 2;
        if (s.pos > double(len) - 1.0) {  // past the last sample: on to the next buffer
            double over = 0.0;
            if (len) {
                over = s.pos - double(len);
                s.join[0] = float(s.decoded[(len - 1) * 2]), s.join[1] = float(s.decoded[(len - 1) * 2 + 1]);
            }
            // (A buffer without samples plays nothing; the count of buffers started without a sample in between
            // keeps empty ones from going on forever.)
            if (++starts > 16 || !dequeue(s)) {
                s.playing = false;
                break;
            }
            s.pos += over;
            continue;
        }
        float a[2], b[2], f;
        if (s.pos < 0.0) {  // between the buffer before and this one
            f = float(s.pos + 1.0);
            a[0] = s.join[0], a[1] = s.join[1];
            b[0] = float(s.decoded[0]), b[1] = float(s.decoded[1]);
        } else {
            const size_t p = size_t(s.pos), q = std::min(p + 1, len - 1);
            f = float(s.pos - double(p));
            a[0] = float(s.decoded[p * 2]), a[1] = float(s.decoded[p * 2 + 1]);
            b[0] = float(s.decoded[q * 2]), b[1] = float(s.decoded[q * 2 + 1]);
        }
        smp[n][0] = a[0] + (b[0] - a[0]) * f;
        smp[n][1] = a[1] + (b[1] - a[1]) * f;
        n++;
        starts = 0;
        s.pos += s.rate;
    }
    return n;
}

// Reads what the game changed in a source's configuration and clears its dirty flags, as the firmware does.
void configure(Source& s, u32 cfg, u32 coeffs) {
    const u32 dirty = memory::read<u32>(cfg);
    if (!dirty) return;
    g_sourceFlags |= dirty;
    if ((dirty & ~0x0E000000u) && g_dspLog > 0) {
        g_dspLog--;
        logf("dsp: src %d dirty %08X enable %u flags1 %04X embedded %08X len %08X flags2 %04X id %u queue %04X [%08X %08X id %u] rate %f "
             "gains %.3f %.3f %.3f %.3f / %.3f %.3f %.3f %.3f / %.3f %.3f %.3f %.3f",
             int(&s - g_src), dirty, memory::read<u8>(cfg + 0xA0), memory::read<u16>(cfg + 0xB4), dspWord32(cfg + 0xAC), dspWord32(cfg + 0xB0),
             memory::read<u16>(cfg + 0xBC), memory::read<u16>(cfg + 0xBE), memory::read<u16>(cfg + 0x4A), dspWord32(cfg + 0x4C), dspWord32(cfg + 0x50),
             memory::read<u16>(cfg + 0x5C), memory::read<float>(cfg + 0x34), memory::read<float>(cfg + 4), memory::read<float>(cfg + 8),
             memory::read<float>(cfg + 12), memory::read<float>(cfg + 16), memory::read<float>(cfg + 20), memory::read<float>(cfg + 24),
             memory::read<float>(cfg + 28), memory::read<float>(cfg + 32), memory::read<float>(cfg + 36), memory::read<float>(cfg + 40),
             memory::read<float>(cfg + 44), memory::read<float>(cfg + 48));
    }
    if (dirty & (1u << 29)) s = Source{};    // reset: the source starts afresh
    if (dirty & (1u << 4)) s.queue.clear();  // partial reset: the waiting buffers go
    if (dirty & (1u << 16)) s.enabled = memory::read<u8>(cfg + 0xA0) != 0;
    if (dirty & (1u << 28)) s.sync = memory::read<u16>(cfg + 0xA2);
    if (dirty & (1u << 18)) {
        const float r = memory::read<float>(cfg + 0x34);
        s.rate = r > 0.0f && r < 1000.0f ? r : 1.0f;
    }
    if (dirty & 4) for (int k = 0; k < 16; k++) s.coeff[k] = memory::read<s16>(coeffs + u32(k) * 2);
    for (int g = 0; g < 3; g++)
        if (dirty & (1u << (25 + g)))
            for (int c = 0; c < 4; c++) s.gain[g][c] = memory::read<float>(cfg + 4 + u32(g * 16 + c * 4));
    const u16 flags1 = memory::read<u16>(cfg + 0xB4);
    if (dirty & (1u | 1u << 30)) s.format = flags1 >> 2 & 3;  // (also with a new embedded buffer, as in Citra)
    if (dirty & (2u | 1u << 30)) s.channels = (flags1 & 3) == 2 ? 2 : 1;
    // (A buffer with a length below zero is left out, as Azahar does: this game sometimes works one out that way.)
    if (dirty & (1u << 30)) {  // the embedded buffer
        Buffer b;
        b.addr = dspWord32(cfg + 0xAC);
        b.length = dspWord32(cfg + 0xB0);
        b.format = s.format, b.channels = s.channels;
        b.yn1 = memory::read<s16>(cfg + 0xB8), b.yn2 = memory::read<s16>(cfg + 0xBA);
        const u16 flags2 = memory::read<u16>(cfg + 0xBC);
        b.adpcmDirty = flags2 & 1;
        b.looping = flags2 >> 1 & 1;
        b.id = memory::read<u16>(cfg + 0xBE);
        b.start = (dirty & (1u << 21)) ? dspWord32(cfg + 0xA4) : 0;
        if (s32(b.length) >= 0) enqueue(s, b);
    }
    if (dirty & (1u << 19)) {  // queued buffers
        const u16 which = memory::read<u16>(cfg + 0x4A);
        for (int k = 0; k < 4; k++) {
            if (!(which >> k & 1)) continue;
            const u32 e = cfg + 0x4C + u32(k) * 20;
            Buffer b;
            b.addr = dspWord32(e);
            b.length = dspWord32(e + 4);
            b.format = s.format, b.channels = s.channels;
            b.yn1 = memory::read<s16>(e + 10), b.yn2 = memory::read<s16>(e + 12);
            b.adpcmDirty = memory::read<u8>(e + 14) != 0;
            b.looping = memory::read<u8>(e + 15) != 0;
            b.id = memory::read<u16>(e + 16);
            b.fromQueue = true;
            if (s32(b.length) >= 0) enqueue(s, b);
        }
        memory::write<u16>(cfg + 0x4A, 0);
    }
    if ((dirty & 8) && s.playing && s.cur.format == 1) {
        // The PCM16 buffer playing now got longer (or shorter): its samples are read again, the place kept.
        const u32 length = dspWord32(cfg + 0xB0);
        if (length != s.cur.length) {
            s.cur.length = length;
            s.yn1 = s.startY1, s.yn2 = s.startY2;
            decodeBuffer(s);
        }
    }
    memory::write<u32>(cfg, 0);
}

void configureMixer(u32 dc) {
    const u32 dirty = memory::read<u32>(dc);
    if (!dirty) return;
    g_mixerFlags |= dirty;
    for (int g = 0; g < 3; g++)
        if (dirty & (g == 0 ? 1u << 16 : 1u << (23 + g))) {
            const float v = memory::read<float>(dc + 4 + u32(g) * 4);
            g_mixer.volume[g] = v >= 0.0f && v <= 8.0f ? v : g == 0 ? 1.0f : 0.0f;
        }
    if (dirty & (1u << 8)) g_mixer.aux[0] = memory::read<u16>(dc + 40) != 0;
    if (dirty & (1u << 9)) g_mixer.aux[1] = memory::read<u16>(dc + 42) != 0;
    if (dirty & (1u << 26)) g_mixer.format = memory::read<u16>(dc + 22);
    if (dirty & (1u << 27)) g_mixer.clipping = memory::read<u16>(dc + 24);
    memory::write<u32>(dc, 0);
}

s16 clamp16(float v) { return s16(v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : v); }

// One audio frame: mixes the sources and reports their state to the game.
void audioFrame() {
    if (!g_dsp || !g_dsp->on) return;
    g_dsp->frames++;
    // The game's sound library (nn::snd) keeps the frame counter itself: each frame it writes its settings and the
    // next counter value into one region and reads the voice states from the other. The DSP reads the region with the
    // newer counter and writes the states into the other one (as in Citra).
    const u16 c0 = memory::read<u16>(kRegion0 + kFrameCounter * 2), c1 = memory::read<u16>(kRegion1 + kFrameCounter * 2);
    bool first;
    if (c0 == 0xFFFF && c1 != 0xFFFE) first = false;
    else if (c1 == 0xFFFF && c0 != 0xFFFE) first = true;
    else first = c0 > c1;
    const u32 read = first ? kRegion0 : kRegion1, write = first ? kRegion1 : kRegion0;
    configureMixer(read + kDspConfiguration * 2);
    float mixes[3][kFrame][4] = {};
    for (int i = 0; i < kSources; i++) {
        Source& s = g_src[i];
        configure(s, read + kSourceConfigurations * 2 + u32(i) * kConfigSize, read + kAdpcmCoefficients * 2 + u32(i) * 32);
        if (s.enabled && !s.playing && !dequeue(s)) {
            // All its buffers have played: the source switches itself off and reports the one that played last.
            s.enabled = false;
            s.idDirty = true;
            s.lastId = s.currentId;
            s.currentId = 0;
        }
        if (s.enabled && s.playing) {
            float smp[kFrame][2];
            const int n = render(s, smp);
            for (int g = 0; g < 3; g++) {
                const float *to = s.gain[g], *from = s.lastGain[g];
                bool used = false, same = true;
                for (int c = 0; c < 4; c++) used |= to[c] != 0.0f || from[c] != 0.0f, same &= to[c] == from[c];
                if (!used) continue;
                for (int k = 0; k < n; k++) {
                    const float f = same ? 1.0f : float(k + 1) / kFrame;
                    float gn[4];
                    for (int c = 0; c < 4; c++) gn[c] = from[c] + (to[c] - from[c]) * f;
                    mixes[g][k][0] += gn[0] * smp[k][0];
                    mixes[g][k][1] += gn[1] * smp[k][1];
                    mixes[g][k][2] += gn[2] * smp[k][0];
                    mixes[g][k][3] += gn[3] * smp[k][1];
                }
            }
        }
        memcpy(s.lastGain, s.gain, sizeof s.gain);
        const u32 st = write + kSourceStatuses * 2 + u32(i) * kStatusSize;
        memory::write<u8>(st, s.enabled ? 1 : 0);
        memory::write<u8>(st + 1, s.idDirty ? 1 : 0);
        memory::write<u16>(st + 2, s.sync);
        const u32 bp = u32(std::clamp(s.pos, 0.0, double(s.cur.length)));  // (kept when the source stops, as the firmware does)
        memory::write<u16>(st + 4, u16(bp >> 16)), memory::write<u16>(st + 6, u16(bp));
        memory::write<u16>(st + 8, s.currentId);
        memory::write<u16>(st + 10, s.lastId);
        s.idDirty = false;
    }
    // The auxiliary buses the game takes: this frame's mix goes to the game, the one it processed comes back.
    for (int a = 0; a < 2; a++) {
        if (!g_mixer.aux[a]) continue;
        const u32 to = write + kIntermediateMix * 2 + u32(a) * kAuxBytes, from = read + kIntermediateMix * 2 + u32(a) * kAuxBytes;
        for (int c = 0; c < 4; c++)
            for (int k = 0; k < kFrame; k++) {
                const u32 o = u32(c * kFrame + k) * 4;
                const float v = mixes[a + 1][k][c];
                memory::write<s32>(to + o, s32(v > 2.0e9f ? 2.0e9f : v < -2.0e9f ? -2.0e9f : v));
                mixes[a + 1][k][c] = float(memory::read<s32>(from + o));
            }
    }
    if (g_dsp->frames % 2000 == 0) {
        int en = 0, pl = 0;
        for (auto& x : g_src) en += x.enabled, pl += x.playing;
        logf("dsp: frame %llu, counters %u/%u, %d sources enabled, %d playing, %u started since the last line", (unsigned long long)g_dsp->frames,
             c0, c1, en, pl, g_started);
        if (getenv("GM_DSPLOG")) {
            int aux = 0;
            for (auto& x : g_src)
                for (int g = 1; g < 3; g++)
                    for (float v : x.gain[g]) aux += x.enabled && v != 0.0f;
            logf("dsp: source flags used %08X, mixer flags used %08X, volumes %.3f %.3f %.3f, aux buses to the game %d %d, %d auxiliary gains in use, clipping mode %u, output format %u",
                 g_sourceFlags, g_mixerFlags, g_mixer.volume[0], g_mixer.volume[1], g_mixer.volume[2], g_mixer.aux[0], g_mixer.aux[1], aux, g_mixer.clipping, g_mixer.format);
            g_sourceFlags = g_mixerFlags = 0;
        }
        g_started = 0;
    }
    s16 out[kFrame * 2];
    for (int k = 0; k < kFrame; k++) {
        float l = 0.0f, r = 0.0f;
        for (int g = 0; g < 3; g++) {
            l += g_mixer.volume[g] * (mixes[g][k][0] + mixes[g][k][2]);
            r += g_mixer.volume[g] * (mixes[g][k][1] + mixes[g][k][3]);
        }
        if (g_mixer.clipping) {
            // Soft clipping, which the game asks for: the firmware's curve is not known (Citra and Azahar clip hard).
            // Here, where the sound would go beyond full scale it is turned down at once and back up over about
            // 60 ms, so it is never clipped.
            constexpr float kLimit = 32000.0f, kRelease = 1.0f / 1964.0f;
            const float peak = std::max(std::fabs(l), std::fabs(r));
            const float need = peak > kLimit ? kLimit / peak : 1.0f;
            g_mixer.gain = need < g_mixer.gain ? need : g_mixer.gain + (1.0f - g_mixer.gain) * kRelease;
            if (g_mixer.gain > 0.9999f) g_mixer.gain = 1.0f;  // (back to the sound unchanged)
            l *= g_mixer.gain, r *= g_mixer.gain;
        }
        out[k * 2] = clamp16(l), out[k * 2 + 1] = clamp16(r);
        memory::write<s16>(write + kFinalSamples * 2 + u32(k * 4), out[k * 2]);
        memory::write<s16>(write + kFinalSamples * 2 + u32(k * 4 + 2), out[k * 2 + 1]);
    }
    audio::push(out, kFrame);
    raise(2, 2);  // pipe interrupt on the audio pipe
}

struct Dsp : Service {
    Dsp() : Service("dsp::DSP") {}
    void handle(IpcRequest& r) override {
        DspState& s = *g_dsp;
        switch (r.command()) {
            case 0x0001:  // RecvData(register): 0 = the DSP is running, 1 = off or asleep
                reply(r, 2);
                r.buf[2] = s.on ? 0 : 1;
                return;
            case 0x0002:  // RecvDataIsReady
                reply(r, 2);
                r.buf[2] = 1;
                return;
            case 0x0007: case 0x0013: case 0x0014: case 0x0017: case 0x0021:
                // SetSemaphore, FlushDataCache, InvalidateDataCache, SetSemaphoreMask, ForceHeadphoneOut
                reply(r, 1);
                return;
            case 0x000C:  // ConvertProcessAddressFromDspDram(address in words)
                r.buf[2] = r.buf[1];  // (the reply header overwrites word 1)
                reply(r, 2);
                r.buf[2] = (r.buf[2] << 1) + kDspRam + 0x40000;
                return;
            case 0x000D: {  // WriteProcessPipe(channel, size, buffer)
                const u32 channel = r.buf[1], size = r.buf[2], data = r.buf[4];
                if (channel == 2 && size >= 1) {
                    const u8 command = memory::read<u8>(data);
                    if (command == 0) {  // initialise: answer with the structure addresses
                        s.pipe[2].clear();
                        for (auto& src : g_src) src = Source{};
                        g_mixer = Mixer{};
                        static const u16 kStructs[15] = {kFrameCounter, kSourceConfigurations, kSourceStatuses, kAdpcmCoefficients,
                                                         kDspConfiguration, kDspStatus, kFinalSamples, kIntermediateMix, kCompressor,
                                                         kDspDebug, kUnknown10, kUnknown11, kUnknown12, kUnknown13, kUnknown14};
                        writePipe16(2, 15);
                        for (u16 a : kStructs) writePipe16(2, u16(0x8000 + a));
                        s.on = true;
                        logf("dsp: the game started the sound processor");
                        if (getenv("GM_DSPLOG")) g_dspLog = atoi(getenv("GM_DSPLOG"));
                        raise(2, 2);
                    } else if (command == 1) {  // shut down
                        s.on = false;
                    }
                }
                reply(r, 1);
                return;
            }
            case 0x000F: {  // GetPipeReadableSize(channel, peer)
                const u32 channel = r.buf[1] & 3;
                reply(r, 2);
                r.buf[2] = u32(s.pipe[channel].size());
                return;
            }
            case 0x000E:    // ReadPipe
            case 0x0010: {  // ReadPipeIfPossible(channel, peer, size)
                std::vector<u8>& p = s.pipe[r.buf[1] & 3];
                const u32 want = r.buf[3] & 0xFFFF, n = std::min<u32>(want, u32(p.size()));
                const u32 out = memory::read<u32>(r.thread->cpu.tls + 0x184);
                if (n) memcpy(memory::ptr(out), p.data(), n);
                p.erase(p.begin(), p.begin() + n);
                reply(r, 2, 2);
                r.buf[2] = n;
                r.buf[3] = (want << 14) | 2;
                r.buf[4] = out;
                return;
            }
            case 0x0011: {  // LoadComponent(size, program mask, data mask, buffer) -> loaded
                const u32 size = r.buf[1];
                reply(r, 2, 2);
                r.buf[2] = 1;
                r.buf[3] = (size << 4) | 0xA;
                r.buf[4] = r.buf[5];
                logf("dsp: sound firmware loaded (%u bytes, replaced by the built-in mixer)", size);
                return;
            }
            case 0x0012:  // UnloadComponent
                s.on = false;
                reply(r, 1);
                return;
            case 0x0015: {  // RegisterInterruptEvents(type, channel, event)
                const u32 type = r.buf[1], channel = r.buf[2];
                logf("dsp: interrupt event registered: type %u channel %u handle %08X", type, channel, r.buf[4]);
                if (type < 3 && channel < 4) s.interrupts[type][channel] = getHandleAs<Event>(r.buf[4], Kind::Event);
                reply(r, 1);
                return;
            }
            case 0x0016:  // GetSemaphoreEventHandle
                reply(r, 1, 2);
                r.buf[2] = 0;
                r.buf[3] = addHandle(s.semaphoreEvent);
                return;
            case 0x001F:  // GetHeadphoneStatus
                reply(r, 2);
                r.buf[2] = 0;
                return;
            default: unimplemented(r);
        }
    }
};

}  // namespace

std::shared_ptr<Service> makeDsp() {
    delete g_dsp;
    g_dsp = new DspState;
    for (auto& src : g_src) src = Source{};
    g_mixer = Mixer{};
    g_started = g_sourceFlags = g_mixerFlags = 0;
    audio::clear();
    addPeriodic(kTicksPerSecond * 160 / 32728, audioFrame);
    return std::make_shared<Dsp>();
}

}  // namespace kernel
