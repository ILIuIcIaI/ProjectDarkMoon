// Plays the game's sound through waveOut at the DSP's own rate (Windows resamples), on a thread of its own.
// Six short buffers keep the delay low; when the game falls behind real time the sound fades out and in around the
// gap. When it runs ahead (fast forward, or catching up after a hold-up), it is shortened smoothly at its own pitch.
#include "shell/sound.h"

#include <windows.h>
#include <mmsystem.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <chrono>
#include <thread>
#include <vector>

#include "core/audio.h"
#include "shell/settings.h"
#include "shell/stretch.h"

namespace sound {

namespace {
constexpr int kBuffers = 6, kFrames = 640;
std::thread g_thread;
std::atomic<bool> g_quit{false};

void play() {
    // Above the game's threads: a buffer filled late is a gap the player hears.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    WAVEFORMATEX f{};
    f.wFormatTag = WAVE_FORMAT_PCM;
    f.nChannels = 2;
    f.nSamplesPerSec = audio::kRate;
    f.wBitsPerSample = 16;
    f.nBlockAlign = 4;
    f.nAvgBytesPerSec = audio::kRate * 4;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HWAVEOUT out = nullptr;
    if (const MMRESULT r = waveOutOpen(&out, WAVE_MAPPER, &f, (DWORD_PTR)ev, 0, CALLBACK_EVENT); r != MMSYSERR_NOERROR) {
        logf("sound: Windows has no sound output for the program (waveOut error %u); the game plays without sound", unsigned(r));
        CloseHandle(ev);
        return;
    }
    logf("sound: playing through Windows' default sound output (waveOut, %d Hz)", int(audio::kRate));
    std::vector<s16> data(size_t(kBuffers) * kFrames * 2);
    WAVEHDR hdr[kBuffers]{};
    // waveOutPrepareHeader clears WHDR_DONE, so a buffer counts as free when it was never written or Windows has
    // played it (WHDR_DONE set again).
    bool written[kBuffers] = {};
    for (int k = 0; k < kBuffers; k++) {
        hdr[k].lpData = (LPSTR)(data.data() + size_t(k) * kFrames * 2);
        hdr[k].dwBufferLength = kFrames * 4;
        waveOutPrepareHeader(out, &hdr[k], sizeof hdr[k]);
    }
    auto isFree = [&](int k) { return !written[k] || (hdr[k].dwFlags & WHDR_DONE) != 0; };
    // The game's sound on its way to Windows, stretched when too much of it waits (see stretch.h).
    Feed feed(audio::kRate);
    // Gaps: every buffer had played before this thread refilled one (the first pass excepted). Logged at most once
    // a minute, and in all at the end, with how much sound went out and its loudest sample.
    int gaps = 0, logged = 0, peak = 0;
    u64 sent = 0;
    bool first = true, failed = false, reported = false;
    auto nextLog = std::chrono::steady_clock::now();
    const auto started = nextLog;
    while (!g_quit) {
        int played = 0;
        for (int k = 0; k < kBuffers; k++) played += written[k] && (hdr[k].dwFlags & WHDR_DONE) != 0;
        if (played == kBuffers && !first) gaps++;
        first = false;
        if (!reported && std::chrono::steady_clock::now() - started >= std::chrono::seconds(30)) {
            reported = true;
            logf("sound: %.1f s of sound went to Windows in the first 30 s, loudest sample %d", double(sent) / audio::kRate, peak);
        }
        if (gaps > logged && std::chrono::steady_clock::now() >= nextLog) {
            logf("sound: %d gaps so far (waveOut ran out of sound)", gaps);
            logged = gaps;
            nextLog = std::chrono::steady_clock::now() + std::chrono::minutes(1);
        }
        bool queued = false;
        for (int k = 0; k < kBuffers; k++) {
            if (!isFree(k)) continue;
            s16* p = (s16*)hdr[k].lpData;
            s16 chunk[2048 * 2];
            for (int n; (n = audio::pull(chunk, 2048)) > 0;) feed.put(chunk, n);
            const int got = feed.take(p, kFrames);
            for (int i = 0; i < got * 2; i++) peak = std::max(peak, std::abs(int(p[i])));
            const int vol = g_settings.volume;
            if (vol < 100)
                for (int i = 0; i < kFrames * 2; i++) p[i] = s16(p[i] * vol / 100);
            hdr[k].dwFlags &= ~WHDR_DONE;
            if (const MMRESULT r = waveOutWrite(out, &hdr[k], sizeof hdr[k]); r != MMSYSERR_NOERROR) {
                if (!failed) logf("sound: Windows did not take the sound (waveOutWrite error %u)", unsigned(r));
                failed = true;
                written[k] = false;
                continue;
            }
            written[k] = true;
            sent += kFrames;
            queued = true;
        }
        if (!queued) WaitForSingleObject(ev, 20);
    }
    if (gaps) logf("sound: %d gaps in all (waveOut ran out of sound)", gaps);
    if (feed.stretched()) logf("sound: shortened smoothly %d times (fast forward or catching up)", feed.stretched());
    if (feed.shortfalls()) logf("sound: ran out %d times while playing (game behind, held up or paused), faded each time", feed.shortfalls());
    waveOutReset(out);
    for (auto& h : hdr) waveOutUnprepareHeader(out, &h, sizeof h);
    waveOutClose(out);
    CloseHandle(ev);
}
}  // namespace

void start() {
    if (g_thread.joinable()) return;
    g_quit = false;
    g_thread = std::thread(play);
}

void stop() {
    if (!g_thread.joinable()) return;
    g_quit = true;
    g_thread.join();
}

}  // namespace sound
