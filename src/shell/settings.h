// User settings, stored as a plain text file in userdata/settings.ini.
#pragma once
#include <array>
#include <string>
#include <vector>

#include "common.h"
#include "core/layout.h"

// The 3DS controls the keyboard can press, in the order the Controls window lists them.
enum PadInput {
    kInA, kInB, kInX, kInY, kInL, kInR, kInZL, kInZR, kInStart, kInSelect,
    kInUp, kInDown, kInLeft, kInRight,
    kInCircleUp, kInCircleDown, kInCircleLeft, kInCircleRight,
    kInSwapScreens,
    kInFastForward,  // held: the game runs as fast as the PC can (for cutscenes)
    kInputCount
};

struct Settings {
    // Video
    int windowWidth = 800;         // Client size of the main window.
    int windowHeight = 960;
    int smoothing = 1;             // 0 = sharp pixels, 1 = light, 2 = middle, 3 = strong.
    int renderScale = 0;           // How finely the 3D picture is drawn: 0 = to fit the window, else 1x to 6x.
    // Screen layout
    layout::Options layout;
    bool smallScreenBorder = true; // A thin frame around the small screen.
    int secondX = -1, secondY = -1, secondW = 640, secondH = 480;  // The bottom screen's own window.
    bool secondOnTop = true;       // That window stays above the main window.
    // Sound
    int volume = 100;              // Everything the game plays (the sound output scales the mixed sound by it).
    int musicVolume = 100;         // These three are not offered or used (the mixer cannot tell the game's sounds
    int effectsVolume = 100;       // apart yet); they are kept so settings.ini keeps its keys.
    int voiceVolume = 100;
    bool mute = false;             // Only from --mute, for test runs; not stored.
    // Controls: virtual-key code for each input.
    std::array<int, kInputCount> keys{};
    bool useXInput = true;
    // Game
    bool fps60 = true;             // 60 even frames a second (corrects the game's frame limiter); off: as the original code

    void setDefaults();
    void load();
    // Writes the settings changed since load() or the last save() into settings.ini. The others keep the values the
    // file has now, so copies of the program running at the same time do not undo each other's changes.
    void save();

private:
    std::vector<std::string> stored_;  // every line of settings.ini as this copy loaded or last saved it
};

extern Settings g_settings;
extern bool g_settingsReadOnly;  // test runs: settings.ini is not written
const wchar_t* inputName(int input);
// ZL and ZR came with the New 3DS; this game (2013) reads only L and R, so they are neither offered nor mapped (the
// settings.ini keys stay).
inline bool offeredInput(int input) { return input != kInZL && input != kInZR; }
