#include "shell/settings.h"

#include <windows.h>

#include <algorithm>
#include <cerrno>
#include <string>

Settings g_settings;
bool g_settingsReadOnly = false;

static const char* const kKeyNames[kInputCount] = {"A", "B", "X", "Y", "L", "R", "ZL", "ZR", "Start", "Select", "Up", "Down", "Left", "Right",
                                                   "CircleUp", "CircleDown", "CircleLeft", "CircleRight", "SwapScreens", "FastForward"};
static const wchar_t* const kNames[kInputCount] = {L"A", L"B", L"X", L"Y", L"L", L"R", L"ZL", L"ZR", L"Start", L"Select",
                                                   L"D-Pad Up", L"D-Pad Down", L"D-Pad Left", L"D-Pad Right",
                                                   L"Circle Pad Up", L"Circle Pad Down", L"Circle Pad Left", L"Circle Pad Right", L"Swap Screens",
                                                   L"Fast Forward"};

const wchar_t* inputName(int i) { return kNames[i]; }

void Settings::setDefaults() {
    *this = Settings{};
    keys[kInA] = VK_SPACE;
    keys[kInB] = VK_SHIFT;  // B makes Luigi run: easy to hold with the little finger
    keys[kInX] = 'R';
    keys[kInY] = 'F';
    keys[kInL] = 'Q';
    keys[kInR] = 'E';
    keys[kInZL] = 0;  // not used by the game (see offeredInput)
    keys[kInZR] = 0;
    keys[kInStart] = VK_RETURN;
    keys[kInSelect] = VK_BACK;
    keys[kInUp] = VK_UP;
    keys[kInDown] = VK_DOWN;
    keys[kInLeft] = VK_LEFT;
    keys[kInRight] = VK_RIGHT;
    keys[kInCircleUp] = 'W';
    keys[kInCircleDown] = 'S';
    keys[kInCircleLeft] = 'A';
    keys[kInCircleRight] = 'D';
    keys[kInSwapScreens] = VK_TAB;
    keys[kInFastForward] = 'C';  // held through cutscenes
}

namespace {

// Copies of the program running at the same time take turns with settings.ini: one copy's read, merge and replace
// must not interleave with another's, and a file that is open (for reading, too) cannot be replaced.
class FileLock {
    HANDLE mutex_ = CreateMutexW(nullptr, FALSE, L"Local\\ProjectDarkMoonSettings");
    bool owned_ = false;

public:
    FileLock() {
        const DWORD r = mutex_ ? WaitForSingleObject(mutex_, 2000) : WAIT_FAILED;
        owned_ = r == WAIT_OBJECT_0 || r == WAIT_ABANDONED;  // not had after two seconds: on without it
    }
    ~FileLock() {
        if (owned_) ReleaseMutex(mutex_);
        if (mutex_) CloseHandle(mutex_);
    }
};

// Reads settings.ini into s. Settings the file does not have (or no file) keep the value they have in s. False when
// the file is there but cannot be read at the moment (another program has it open without sharing it).
bool readFile(Settings& s) {
    FILE* f = _wfopen((userDir() / "settings.ini").c_str(), L"r");
    if (!f) return errno == ENOENT;
    char line[160];
    while (fgets(line, sizeof line, f)) {
        char k[64];
        char value[64];
        if (sscanf(line, "%63[^=]=%63s", k, value) != 2) continue;
        const std::string key = k;
        const int v = atoi(value);
        const float fv = (float)atof(value);
        if (key == "windowWidth") s.windowWidth = std::clamp(v, 200, 16384);
        else if (key == "windowHeight") s.windowHeight = std::clamp(v, 120, 16384);
        else if (key == "smoothing") s.smoothing = std::clamp(v, 0, 3);
        else if (key == "renderScale") s.renderScale = std::clamp(v, 0, 6);
        else if (key == "layout") s.layout.mode = std::clamp(v, 0, (int)layout::kModeCount - 1);
        else if (key == "swapScreens") s.layout.swap = v;
        else if (key == "fit") s.layout.fit = std::clamp(v, 0, (int)layout::kFitCount - 1);
        else if (key == "gap") s.layout.gap = std::clamp(v, 0, 240);
        else if (key == "smallCorner") s.layout.corner = std::clamp(v, 0, (int)layout::kCornerCount - 1);
        else if (key == "smallSize") s.layout.smallSize = std::clamp(fv, 0.1f, 0.9f);
        else if (key == "smallX") s.layout.smallX = std::clamp(fv, 0.0f, 1.0f);
        else if (key == "smallY") s.layout.smallY = std::clamp(fv, 0.0f, 1.0f);
        else if (key == "smallBorder") s.smallScreenBorder = v;
        else if (key == "secondX") s.secondX = v;
        else if (key == "secondY") s.secondY = v;
        else if (key == "secondW") s.secondW = std::clamp(v, 160, 16384);
        else if (key == "secondH") s.secondH = std::clamp(v, 120, 16384);
        else if (key == "secondOnTop") s.secondOnTop = v;
        else if (key == "volume") s.volume = std::clamp(v, 0, 100);
        else if (key == "musicVolume") s.musicVolume = std::clamp(v, 0, 100);
        else if (key == "effectsVolume") s.effectsVolume = std::clamp(v, 0, 100);
        else if (key == "voiceVolume") s.voiceVolume = std::clamp(v, 0, 100);
        else if (key == "useXInput") s.useXInput = v;
        else if (key == "fps60") s.fps60 = v;
        else
            for (int i = 0; i < kInputCount; i++)
                if (key == std::string("key") + kKeyNames[i]) s.keys[i] = v;
    }
    fclose(f);
    return true;
}

// Every setting as its line of settings.ini, in the file's order.
std::vector<std::string> lines(const Settings& s) {
    std::vector<std::string> l;
    const auto add = [&](const std::string& name, int v) { l.push_back(name + "=" + std::to_string(v)); };
    const auto addFloat = [&](const std::string& name, float v, int decimals) {
        char text[32];
        snprintf(text, sizeof text, "%.*f", decimals, v);
        l.push_back(name + "=" + text);
    };
    add("windowWidth", s.windowWidth);
    add("windowHeight", s.windowHeight);
    add("smoothing", s.smoothing);
    add("renderScale", s.renderScale);
    add("layout", s.layout.mode);
    add("swapScreens", s.layout.swap);
    add("fit", s.layout.fit);
    add("gap", s.layout.gap);
    add("smallCorner", s.layout.corner);
    addFloat("smallSize", s.layout.smallSize, 3);
    addFloat("smallX", s.layout.smallX, 4);
    addFloat("smallY", s.layout.smallY, 4);
    add("smallBorder", s.smallScreenBorder);
    add("secondX", s.secondX);
    add("secondY", s.secondY);
    add("secondW", s.secondW);
    add("secondH", s.secondH);
    add("secondOnTop", s.secondOnTop);
    add("volume", s.volume);
    add("musicVolume", s.musicVolume);
    add("effectsVolume", s.effectsVolume);
    add("voiceVolume", s.voiceVolume);
    add("useXInput", s.useXInput);
    for (int i = 0; i < kInputCount; i++) add(std::string("key") + kKeyNames[i], s.keys[i]);
    add("fps60", s.fps60);
    return l;
}

}  // namespace

void Settings::load() {
    setDefaults();
    {
        FileLock lock;
        (void)readFile(*this);  // (not read: the defaults)
    }
    stored_ = lines(*this);
}

void Settings::save() {
    if (g_settingsReadOnly) return;
    const std::vector<std::string> mine = lines(*this);
    const fs::path dir = userDir(), file = dir / "settings.ini";
    // Named for this process: a copy that did not get the lock in time may be writing its own at the same moment.
    const fs::path tmp = dir / ("settings.ini." + std::to_string(GetCurrentProcessId()) + ".tmp");
    FileLock lock;
    // A settings.ini the player made read-only stays as it is.
    const DWORD attrs = GetFileAttributesW(file.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY)) return;
    // Another copy of the program may have changed settings since this one loaded or last saved them: the file keeps
    // those, and takes from this copy only what it changed (everything when it never loaded). Something else (a virus
    // scanner, say) can have the file open for a moment; while it cannot be read, nothing is written (that would undo
    // the other copy's changes) and the change goes out with the next save.
    Settings disk = *this;
    bool read = readFile(disk);
    for (int tries = 0; !read && tries < 5; tries++) {
        Sleep(10);
        disk = *this;
        read = readFile(disk);
    }
    if (!read) return;
    std::vector<std::string> out = lines(disk);
    for (size_t i = 0; i < out.size(); i++)
        if (stored_.size() != out.size() || mine[i] != stored_[i]) out[i] = mine[i];
    // Written to a temporary name first and then put in its place in one step, so settings.ini is never seen cut off.
    FILE* f = _wfopen(tmp.c_str(), L"w");
    if (!f) return;
    for (const std::string& l : out) fprintf(f, "%s\n", l.c_str());
    bool ok = !ferror(f);
    if (fclose(f) != 0) ok = false;
    std::error_code ec;
    if (ok) {
        fs::rename(tmp, file, ec);
        // Something else can have the file open for a moment (not long: the game waits for this).
        for (int tries = 0; ec && tries < 5; tries++) {
            Sleep(10);
            fs::rename(tmp, file, ec);
        }
    }
    if (!ok || ec) {
        fs::remove(tmp, ec);
        return;
    }
    stored_ = mine;
}
