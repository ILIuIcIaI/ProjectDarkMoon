#include "core/control.h"

#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>

#include "common.h"
#include "core/cart.h"
#include "core/gpu/d3d11.h"
#include "core/gpu/pica.h"
#include "core/kernel/gsp.h"
#include "core/kernel/kernel.h"
#include "core/memory.h"
#include "core/patches.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace core {

namespace {

std::mutex g_mutex;
State g_state = State::NoGame;
bool g_checked = false;
std::vector<std::string> g_report;

// The game runs on a thread of its own, one 3DS frame (1/60 s) at a time, kept to real time.
std::thread g_thread;
std::atomic<bool> g_quit{false}, g_paused{false}, g_ended{false}, g_fast{false}, g_patchesChanged{false};
std::mutex g_screenMutex;
std::vector<u32> g_screens[2];
int g_screenW[2] = {400, 320}, g_screenH[2] = {240, 240};
u64 g_screenFrame = 0;
std::string g_endReason;

void emulation(fs::path game) {
    std::string error;
    if (!kernel::boot(game, error)) {
        logf("start: %s", error.c_str());
        std::lock_guard l(g_screenMutex);
        g_endReason = error;
        g_ended = true;
        return;
    }
#ifdef _WIN32
    pica::startHardwareRenderer();
#endif
    using clock = std::chrono::steady_clock;
    const auto frame = std::chrono::nanoseconds(1000000000 / 60);
    auto next = clock::now();
    // How the game keeps up, logged every ten seconds. Counted for this run of the game only; a pause starts the count
    // again, so paused time is never taken for slow running.
    u64 drawn = 0, skippedTotal = 0, frames = 0;
    u32 swapsBefore = gsp::swaps(0);
    auto since = clock::now();
    // Every frame is drawn: a frame left out would lose pictures the game draws once and keeps (the map on the lower
    // screen, effects). Only taking the picture for the window is left out: when the game is behind real time (at most
    // three in a row) and every other frame in fast forward, which runs at twice real time.
    bool skipPicture = false;
    double runSecs = 0, pictureSecs = 0;  // in the counted time: running the game (with its drawing), taking pictures
    int skipped = 0;     // pictures left out in a row
    unsigned fastN = 0;  // fast forward: which frame's picture is taken
    pica::g_skipDraws = false;
    while (!g_quit) {
        if (g_paused) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            next = since = clock::now();
            drawn = skippedTotal = frames = 0;
            runSecs = pictureSecs = 0;
            swapsBefore = gsp::swaps(0);
            continue;
        }
        if (g_patchesChanged.exchange(false) && kernel::g_textSize)
            patches::applyToMemory(memory::ptr(kernel::g_textAddr), kernel::g_textAddr, kernel::g_textSize);
        const auto runStart = clock::now();
        if (!kernel::runFor(kernel::kTicksPerSecond / 60)) {
            std::lock_guard l(g_screenMutex);
            g_endReason = kernel::stopReason();
            g_ended = true;
            logf("%s", kernel::threadReport().c_str());
            logf("%s", kernel::missingReport().c_str());
            break;
        }
        // The pictures the screens show now (a frame without one leaves the last one on the screens).
        const auto pictureStart = clock::now();
        runSecs += std::chrono::duration<double>(pictureStart - runStart).count();
        if (skipPicture) goto pace;
        {
        std::vector<u32> img[2];
        int w[2], h[2];
        for (int s = 0; s < 2; s++) gsp::screenImage(s, img[s], w[s], h[s]);
        pictureSecs += std::chrono::duration<double>(clock::now() - pictureStart).count();
        {
            std::lock_guard l(g_screenMutex);
            for (int s = 0; s < 2; s++) g_screens[s].swap(img[s]), g_screenW[s] = w[s], g_screenH[s] = h[s];
            g_screenFrame++;
        }
        }
    pace:
        {
            frames++;
            (skipPicture ? skippedTotal : drawn)++;
            const double secs = std::chrono::duration<double>(clock::now() - since).count();
            if (secs >= 10) {
                const u32 sw = gsp::swaps(0);
                logf("speed: %llu frames in %.1f s (%.0f%% of real time), %llu shown, %llu not shown, %.0f new pictures a second; a frame took "
                     "%.1f ms (game and its drawing), a picture %.1f ms", (unsigned long long)frames, secs, 100.0 * double(frames) / 60.0 / secs,
                     (unsigned long long)drawn, (unsigned long long)skippedTotal, double(sw - swapsBefore) / secs, runSecs * 1000.0 / double(frames),
                     drawn ? pictureSecs * 1000.0 / double(drawn) : 0.0);
                runSecs = pictureSecs = 0;
                swapsBefore = sw;
                drawn = skippedTotal = frames = 0;
                since = clock::now();
            }
        }
        // Ahead of real time: wait. Behind: carry on, but do not try to catch up more than a few frames.
        const bool fast = g_fast;
        next += fast ? frame / 2 : frame;
        const auto now = clock::now();
        if (fast) {
            skipPicture = (++fastN & 1) != 0;
            skipped = 0;
        } else if (now > next + frame * 3 && skipped < 3) {
            // Clearly behind real time: the next picture is left out so the game keeps its speed. (A frame that merely
            // came late is caught up by the next ones.)
            skipPicture = true;
            skipped++;
        } else {
            skipPicture = false;
            skipped = 0;
        }
        if (next > now) std::this_thread::sleep_until(next);
        else if (now - next > frame * 8) next = now;
    }
    pica::g_skipDraws = false;
    kernel::shutdown();
#ifdef _WIN32
    pica::stopHardwareRenderer();
#endif
}

}  // namespace

State state() {
    std::lock_guard l(g_mutex);
    if (!g_checked) {
        g_checked = true;
        g_state = cart::isImported() ? State::Ready : State::NoGame;
    }
    return g_state;
}

void refresh() {
    std::lock_guard l(g_mutex);
    if (g_state == State::Running || g_state == State::Paused) return;
    g_state = cart::isImported() ? State::Ready : State::NoGame;
    g_checked = true;
}

bool start(std::string& error) {
    if (isRunning()) return true;
    cart::Info info;
    if (!cart::importedInfo(info)) {
        error = "No game is imported. Use File > Open Cartridge Image.";
        return false;
    }
    g_quit = false;
    g_paused = false;
    g_ended = false;
    g_endReason.clear();
    g_thread = std::thread(emulation, gameDir());
    std::lock_guard l(g_mutex);
    g_report = {info.productCode + ", " + info.region};
    g_state = State::Running;
    return true;
}

void stop() {
    if (g_thread.joinable()) {
        g_quit = true;
        g_thread.join();
    }
    std::lock_guard l(g_mutex);
    if (g_state == State::Running || g_state == State::Paused) g_state = State::Ready;
    g_report.clear();
}

void setFastForward(bool on) { g_fast = on; }

void setFps60(bool on) {
    // The switch takes effect at once in the compiled code; the words in the game's memory (for the interpreter)
    // are written by the game's own thread between frames, never while it loads or unloads the game.
    patches::set(patches::kFps60, on);
    g_patchesChanged = true;
}

void setPaused(bool paused) {
    std::lock_guard l(g_mutex);
    if (g_state == State::Running && paused) g_state = State::Paused;
    else if (g_state == State::Paused && !paused) g_state = State::Running;
    g_paused = g_state == State::Paused;
}

std::vector<std::string> bootReport() {
    std::lock_guard l(g_mutex);
    return g_report;
}

bool takeScreens(unsigned long long& seen, std::vector<unsigned>* rgba, int* width, int* height) {
    std::lock_guard l(g_screenMutex);
    if (g_screenFrame == seen) return false;
    seen = g_screenFrame;
    for (int s = 0; s < 2; s++) rgba[s] = g_screens[s], width[s] = g_screenW[s], height[s] = g_screenH[s];
    return true;
}

bool ended(std::string& reason) {
    if (!g_ended) return false;
    std::lock_guard l(g_screenMutex);
    reason = g_endReason;
    return true;
}

void keepFullSpeed() {
#ifdef _WIN32
    PROCESS_POWER_THROTTLING_STATE s{};
    s.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    s.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    s.StateMask = 0;  // off (Windows 10 before version 1709 does not know it and refuses: nothing slows it down there)
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &s, sizeof s);
#endif
}

}  // namespace core
