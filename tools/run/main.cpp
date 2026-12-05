// gmrun: runs the imported game without a window, for testing the kernel, the services and the CPU.
//   gmrun [game folder] [options]   (gmrun --help lists the options)
// Prints the log, then where every thread stands and what the game asked for that is not done yet. --build builds the
// game module first if it is missing or out of date (core/build/builder.h).
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <cstring>
#include <thread>

#include "core/arm/engine.h"
#include "core/arm/kit.h"
#include "core/build/builder.h"
#include "core/gpu/d3d11.h"
#include "core/gpu/pica.h"
#include "core/gpu/raster.h"
#include "core/kernel/gsp.h"
#include "core/kernel/kernel.h"
#include "core/audio.h"
#include "core/control.h"
#include "core/input.h"
#include "core/memory.h"
#include "core/patches.h"
#include "core/png.h"

#include "profiler.h"

namespace {

// Every option the loop in wmain takes (keep the two in step), for --help and for telling an unknown option from one
// that lacks its value.
struct Option {
    const char* name;  // with its value, if it takes one
    const char* text;
};
const Option kOptions[] = {
    {"--build", "builds the game module first if it is missing or out of date"},
    {"--seconds N", "runs N emulated seconds (default 5)"},
    {"--data FOLDER", "keeps saves and the other data there (default: test beside the game folder)"},
    {"--lang N", "the console's language as the 3DS numbers it (default 1, English)"},
    {"--fps60 0|1", "the 60 FPS correction of the game's frame limiter off or on (default 1)"},
    {"--svc", "logs the system calls (and the registers in the thread report)"},
    {"--ipc", "logs the service requests"},
    {"--use FIRST:END", "uses only entries FIRST to END-1 of the compiled function table, interprets the rest"},
    {"--sw", "draws with the software rasterizer instead of Direct3D 11"},
    {"--scale N", "Direct3D 11 draws at N times the 3DS resolution (1 to 8)"},
    {"--frameskip N", "draws one frame of N+1"},
    {"--draw-from T", "draws nothing before T emulated seconds (the game's logic does not need it)"},
    {"--debug-draws-at T", "logs the draws of the frame at T seconds"},
    {"--screens", "takes the screen pictures every drawn frame, as the window does"},
    {"--shot PREFIX", "writes PREFIX_top.png and PREFIX_bottom.png at the end"},
    {"--shots N", "with --shot, also every N seconds (PREFIX_<seconds>_top.png and _bottom.png)"},
    {"--wav FILE", "writes the game's sound into a WAV file"},
    {"--profile FILE", "writes where the program spends its time into FILE"},
    {"--tap BUTTON:T", "presses BUTTON for 0.2 s at T seconds (A B X Y L R START SELECT UP DOWN LEFT RIGHT)"},
    {"--every BUTTON:FROM-TO/STEP", "presses BUTTON for 0.2 s every STEP seconds from FROM to TO (A B X Y L R START; STEP above 0, at most a million presses)"},
    {"--stick X,Y:FROM-TO", "holds the Circle Pad at X,Y (-156 to 156) from FROM to TO seconds"},
    {"--touch X,Y:T", "touches the bottom screen at X,Y for 0.2 s at T seconds"},
    {"--mute", "accepted and ignored (gmrun plays no sound), as ProjectDarkMoon.exe takes it; the window's other options are not"},
};

void printUsage() {
    puts("gmrun: runs the imported game without a window, for testing the kernel, the services and the CPU. Prints the\n"
         "log, then where every thread stands and what the game asked for that is not done yet.\n"
         "\n"
         "usage: gmrun [game folder] [options]");
    printf("  %-28s %s\n", "game folder", "the imported game (default: userdata\\game beside gmrun.exe)");
    for (const Option& o : kOptions) printf("  %-28s %s\n", o.name, o.text);
    printf("  %-28s %s\n", "-h, --help, /?", "prints this text");
    puts("\n"
         "GM_DSPDUMP, GM_SHADERS and GM_INTERP_STATS set in the environment add reports at the end (GM_INTERP_STATS also\n"
         "adds the function starts it finds to entries-<hash>.txt in the recomp folder).\n"
         "Other option values are not checked. Exit code: 0; 1 after an unknown option, an option without its value, a\n"
         "wrong --every, a second game folder, a data folder that cannot be made, or when the game could not be built or\n"
         "started; 2 when the game stopped.");
}

// Whether an option of kOptions takes a value.
bool takesValue(const char* arg) {
    const size_t n = strlen(arg);
    for (const Option& o : kOptions)
        if (!strncmp(o.name, arg, n) && o.name[n] == ' ') return true;
    return false;
}

}  // namespace

int wmain(int argc, wchar_t** wargv) {
    // The options as UTF-8; folders and files are taken from the wide arguments, so they may hold any character.
    std::vector<std::string> args;
    for (int i = 0; i < argc; i++) args.push_back(narrow(wargv[i]));
    std::vector<const char*> argvList;
    for (const std::string& a : args) argvList.push_back(a.c_str());
    const char* const* argv = argvList.data();
    // Before anything else: gameDir() already makes the userdata folder.
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h") || !strcmp(argv[i], "/?") || !strcmp(argv[i], "-?")) {
            printUsage();
            return 0;
        }
    core::keepFullSpeed();  // (speeds measured here do not depend on whether Windows thinks gmrun is in the background)
    fs::path game;  // (gameDir() makes the userdata folder: taken only once the options are known to be right)
    bool buildFirst = false;
    double seconds = 5;
    fs::path shot;  // --shot prefix: writes prefix_top.png and prefix_bottom.png at the end
    // --tap BUTTON:seconds presses a button for a fifth of a second at that emulated time (A B X Y L R START SELECT
    // UP DOWN LEFT RIGHT); --touch x,y:seconds touches the bottom screen; --shots N writes screenshots every N seconds.
    struct Tap {
        double at;
        u32 buttons;
        int tx = -1, ty = -1;
        double length = 0.2;
        int sx = 0, sy = 0;  // Circle Pad
    };
    std::vector<Tap> taps;
    double shotEvery = 0;
    int frameskip = 0;
    fs::path profile;  // --profile file: where the program spends its time
    bool software = false;  // --sw: the software rasterizer instead of Direct3D 11
    double drawFrom = 0, debugAt = 0;  // --debug-draws-at T: logs the draws of the frame at T  // --draw-from T: no drawing before T (the game's logic does not need it)
    fs::path wav;  // --wav file: writes the game's sound
    std::vector<s16> sound;  // --frameskip N: draws one frame of N+1
    bool screens = false;    // --screens: takes the screen pictures every drawn frame, as the window does
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = atof(argv[++i]);
        else if (!strcmp(argv[i], "--build")) buildFirst = true;
        else if (!strcmp(argv[i], "--svc")) kernel::g_options.traceSvc = true;
        else if (!strcmp(argv[i], "--shot") && i + 1 < argc) shot = wargv[++i];
        else if (!strcmp(argv[i], "--shots") && i + 1 < argc) shotEvery = atof(argv[++i]);
        else if (!strcmp(argv[i], "--frameskip") && i + 1 < argc) frameskip = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--data") && i + 1 < argc) kernel::g_options.dataFolder = wargv[++i];
        else if (!strcmp(argv[i], "--wav") && i + 1 < argc) wav = wargv[++i];
        else if (!strcmp(argv[i], "--sw")) software = true;
        else if (!strcmp(argv[i], "--screens")) screens = true;
        else if (!strcmp(argv[i], "--fps60") && i + 1 < argc) patches::g_on[patches::kFps60] = atoi(argv[++i]) != 0;
        else if (!strcmp(argv[i], "--scale") && i + 1 < argc) pica::setRenderScale(atoi(argv[++i]));
        else if (!strcmp(argv[i], "--profile") && i + 1 < argc) profile = wargv[++i];
        else if (!strcmp(argv[i], "--draw-from") && i + 1 < argc) drawFrom = atof(argv[++i]);
        else if (!strcmp(argv[i], "--debug-draws-at") && i + 1 < argc) debugAt = atof(argv[++i]);
        else if (!strcmp(argv[i], "--tap") && i + 1 < argc) {
            const std::string t = argv[++i];
            const size_t c = t.find(':');
            static const struct { const char* n; u32 b; } kB[] = {{"A", input::kA}, {"B", input::kB}, {"X", input::kX}, {"Y", input::kY}, {"L", input::kL},
                {"R", input::kR}, {"START", input::kStart}, {"SELECT", input::kSelect}, {"UP", input::kUp}, {"DOWN", input::kDown},
                {"LEFT", input::kLeft}, {"RIGHT", input::kRight}};
            u32 b = 0;
            for (auto& k : kB)
                if (t.substr(0, c) == k.n) b = k.b;
            taps.push_back({atof(t.c_str() + c + 1), b});
        } else if (!strcmp(argv[i], "--stick") && i + 1 < argc) {  // --stick x,y:from-to (Circle Pad, -156..156)
            Tap t{};
            double from = 0, to = 0;
            sscanf(argv[++i], "%d,%d:%lf-%lf", &t.sx, &t.sy, &from, &to);
            t.at = from, t.length = to - from, t.buttons = 0;
            taps.push_back(t);
        } else if (!strcmp(argv[i], "--every") && i + 1 < argc) {  // --every BUTTON:from-to/step
            char name[16] = {};
            double from = 0, to = 0, step = 1;
            sscanf(argv[++i], "%15[^:]:%lf-%lf/%lf", name, &from, &to, &step);
            static const struct { const char* n; u32 b; } kE[] = {{"A", input::kA}, {"B", input::kB}, {"START", input::kStart}, {"X", input::kX},
                {"Y", input::kY}, {"R", input::kR}, {"L", input::kL}};
            u32 b = 0;
            for (auto& k : kE)
                if (!strcmp(name, k.n)) b = k.b;
            const double presses = std::floor((to - from) / step);  // after the first one
            if (!(step > 0) || !(presses < 1e6)) {  // (also NaN)
                fprintf(stderr, "--every needs a STEP above 0 and at most a million presses (see --help)\n");
                return 1;
            }
            for (long long k = 0; presses >= 0 && k <= (long long)presses; k++) taps.push_back({from + double(k) * step, b});
        } else if (!strcmp(argv[i], "--touch") && i + 1 < argc) {
            int x = 0, y = 0;
            double at = 0;
            sscanf(argv[++i], "%d,%d:%lf", &x, &y, &at);
            taps.push_back({at, 0, x, y});
        }
        else if (!strcmp(argv[i], "--ipc")) kernel::g_options.traceIpc = true;
        else if (!strcmp(argv[i], "--mute")) {}
        else if (!strcmp(argv[i], "--lang") && i + 1 < argc) kernel::g_options.language = u8(atoi(argv[++i]));
        else if (!strcmp(argv[i], "--use") && i + 1 < argc) {  // --use first:end, entries of the compiled function table
            unsigned long long a = 0, b = 0;
            sscanf(argv[++i], "%llu:%llu", &a, &b);
            arm::limitFunctions(size_t(a), size_t(b));
        }
        else if (argv[i][0] == '-') {  // never the game folder (nor a folder test beside it)
            if (takesValue(argv[i])) fprintf(stderr, "%s needs a value (see --help)\n", argv[i]);
            else fprintf(stderr, "unknown option: %s (see --help)\n", argv[i]);
            return 1;
        } else if (!game.empty()) {
            fprintf(stderr, "only one game folder, please: %s and %s (see --help)\n", narrow(game.wstring()).c_str(), argv[i]);
            return 1;
        } else {
            game = wargv[i];
        }
    }
    if (game.empty()) game = gameDir();
    if (kernel::g_options.dataFolder.empty()) kernel::g_options.dataFolder = fs::absolute(game).parent_path() / "test";
    if (std::error_code ec; !fs::create_directories(kernel::g_options.dataFolder, ec) && ec) {
        fprintf(stderr, "cannot make the folder %s: %s\n", narrow(kernel::g_options.dataFolder.wstring()).c_str(), ec.message().c_str());
        return 1;
    }
    g_logSink = [](const char* line) {
        fputs(line, stdout);
        fputc('\n', stdout);
    };
    std::string error;
    if (buildFirst) {  // on a thread of its own, polled as a window would
        build::Progress progress;
        const std::atomic<bool> cancel{false};
        std::atomic<bool> finished{false};
        bool built = false;
        std::thread builder([&] {
            built = build::build(game, progress, cancel, error);
            finished = true;
        });
        for (std::string shown;; std::this_thread::sleep_for(std::chrono::milliseconds(100))) {
            const bool last = finished;
            if (progress.text() != shown) printf("build: %s\n", (shown = progress.text()).c_str()), fflush(stdout);
            if (last) break;
        }
        builder.join();
        if (!built) {
            fprintf(stderr, "%s\n", error.c_str());
            return 1;
        }
    }
    if (!kernel::boot(game, error)) {
        fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    if (!software) pica::startHardwareRenderer();
    const u64 total = u64(seconds * double(kernel::kTicksPerSecond));
    const auto started = std::chrono::steady_clock::now();
    if (!profile.empty()) profiler::start();
    double nextShot = shotEvery;
    while (kernel::now() < total && kernel::runFor(kernel::kTicksPerSecond / 60)) {
        const double t = double(kernel::now()) / double(kernel::kTicksPerSecond);
        static int frameNo = 0;
        pica::g_skipDraws = t < drawFrom || (frameskip > 0 && (++frameNo % (frameskip + 1)) != 0);
        static bool debugged = false;
        if (debugAt > 0 && t >= debugAt && !debugged) debugged = true, pica::g_debugDraws = 1500;
        static bool logged = false;
        if (drawFrom > 0 && t >= drawFrom && !logged) logged = true, gsp::logTransfers(16);
        input::State in;
        for (const Tap& tp : taps)
            if (t >= tp.at && t < tp.at + tp.length) {
                in.buttons |= tp.buttons;
                if (tp.tx >= 0) in.touching = true, in.touchX = u16(tp.tx), in.touchY = u16(tp.ty);
                if (tp.sx || tp.sy) in.circleX = s16(tp.sx), in.circleY = s16(tp.sy);
            }
        input::set(in);
        if (screens && !pica::g_skipDraws && t >= drawFrom) {
            std::vector<u32> img;
            int w = 0, h = 0;
            for (int sc = 0; sc < 2; sc++) gsp::screenImage(sc, img, w, h);
        }
        if (!wav.empty()) {
            s16 buf[4096];
            int n;
            while ((n = audio::pull(buf, 2048)) > 0) sound.insert(sound.end(), buf, buf + n * 2);
        }
        if (shotEvery > 0 && t >= nextShot && !shot.empty()) {
            for (int sc = 0; sc < 2; sc++) {
                std::vector<u32> img;
                int w = 0, h = 0;
                gsp::screenImage(sc, img, w, h);
                char name[64];
                snprintf(name, sizeof name, "_%03d_%s.png", int(nextShot), sc ? "bottom" : "top");
                writePng(fs::path(shot) += name, img.data(), w, h);
            }
            nextShot += shotEvery;
        }
    }
    if (!wav.empty()) {
        FILE* f = _wfopen(wav.c_str(), L"wb");
        if (f) {
            const u32 bytes = u32(sound.size() * 2), rate = audio::kRate;
            const u32 hdr[11] = {0x46464952, 36 + bytes, 0x45564157, 0x20746D66, 16, 0x00020001, rate, rate * 4, 0x00100004, 0x61746164, bytes};
            fwrite(hdr, 4, 11, f);
            fwrite(sound.data(), 2, sound.size(), f);
            fclose(f);
        }
        s16 peak = 0;
        for (s16 v : sound) peak = std::max<s16>(peak, s16(v < 0 ? -v : v));
        printf("sound: %.1f s written, peak %d\n", double(sound.size()) / 2 / audio::kRate, peak);
    }
    if (!profile.empty()) profiler::stop(profile);
    const double host = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    g_logSink = nullptr;
    printf("\n%.3f emulated seconds%s%s\n", double(kernel::now()) / double(kernel::kTicksPerSecond), kernel::stopped() ? ", stopped: " : "",
           kernel::stopReason().c_str());
    printf("%.1f million instructions run, %.0f%% of the time idle\n", double(kernel::now() - kernel::idleTicks()) / 1e6,
           100.0 * double(kernel::idleTicks()) / double(kernel::now() ? kernel::now() : 1));
    printf("%.1f s on this PC, %.0f million instructions per second\n", host, double(kernel::now() - kernel::idleTicks()) / 1e6 / host);
    printf("%zu compiled functions loaded; %llu calls into them, %.1f million instructions interpreted\n", arm::functionCount(),
           (unsigned long long)arm::g_stats.compiledCalls, double(arm::g_stats.interpretedInstructions) / 1e6);
    puts(gsp::report().c_str());
    printf("GPU time: %.1f s draws (%.1f s vertex shader), %.1f s rasterizing, %.1f s transfers and fills\n", pica::stats().drawSeconds,
           pica::stats().shaderSeconds, pica::stats().rasterSeconds, pica::stats().transferSeconds);
    printf("  of the draws: %.1f s until the state is taken, %.1f s until the indices are read\n", pica::stats().beginSeconds, pica::stats().indexSeconds);
    for (int sc = 0; sc < 2 && !shot.empty(); sc++) {
        std::vector<u32> img;
        int w = 0, h = 0;
        const bool has = gsp::screenImage(sc, img, w, h);
        const gsp::Framebuffer fb = gsp::framebuffer(sc);
        printf("framebuffer %d: left %08X right %08X stride %u format %08X\n", sc, fb.left, fb.right, fb.stride, fb.format);
        writePng(fs::path(shot) += (sc ? "_bottom.png" : "_top.png"), img.data(), w, h);
        printf("%s screen: %s\n", sc ? "bottom" : "top", has ? "written" : "no framebuffer yet");
    }
    {  // where the game wrote into DSP memory
        u32 first = 0, last = 0, count = 0;
        for (u32 a = 0x1FF00000; a < 0x1FF80000; a += 2)
            if (memory::read<u16>(a)) {
                if (!first) first = a;
                last = a, count++;
            }
        printf("DSP memory: %u nonzero halfwords, %08X..%08X\n", count, first, last);
        if (getenv("GM_DSPDUMP"))
            for (u32 a = 0x1FF00000; a < 0x1FF80000; a += 2)
                if (memory::read<u16>(a)) printf("  %08X: %04X\n", a, memory::read<u16>(a));
    }
    if (getenv("GM_SHADERS")) fputs(pica::shaderReport().c_str(), stdout);
    if (pica::hwRenderer()) fputs(pica::hwRenderer()->report().c_str(), stdout);
    if (getenv("GM_INTERP_STATS")) {
        fputs(arm::interpreterReport().c_str(), stdout);
        char entriesName[64];
        snprintf(entriesName, sizeof entriesName, "entries-%016llX.txt", (unsigned long long)kernel::g_codeHash);
        arm::saveDiscovered(arm::recompFolder(game) / entriesName);
    }
    fputs(kernel::threadReport().c_str(), stdout);
    fputs(kernel::missingReport().c_str(), stdout);
    return kernel::stopped() ? 2 : 0;
}
