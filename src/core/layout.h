// Where the two 3DS screens go in a window, for every screen layout. Pure arithmetic, shared by the
// Windows shell and any later one (a phone has the same choices).
#pragma once

namespace layout {

constexpr int kTopW = 400, kTopH = 240, kBottomW = 320, kBottomH = 240;

enum Mode {
    kStacked,           // Top screen above the bottom screen, as on the console.
    kSideBySide,        // Top screen left, bottom screen right.
    kLargeSmall,        // The top screen fills the window, the bottom screen sits small over a corner of it.
    kSeparateWindows,   // The top screen in the main window, the bottom screen in a window of its own.
    kSingleScreen,      // Only one screen; Swap Screens shows the other.
    kModeCount
};
enum Fit {
    kFitKeep,     // Keep the 3DS proportions, with bars where the window has another shape.
    kFitStretch,  // Fill the window whatever its shape.
    kFitInteger,  // Whole multiples of the 3DS pixels only: every pixel the same size.
    kFitCount
};
// Where the small screen of kLargeSmall sits over the large one.
enum Corner {
    kTopLeft, kTopCenter, kTopRight, kMiddleLeft, kMiddleRight, kBottomLeft, kBottomCenter, kBottomRight,
    kCustom,  // Where it was dragged to.
    kCornerCount
};

struct Options {
    int mode = kStacked;
    bool swap = false;       // The bottom screen takes the top screen's place, and the other way round.
    int fit = kFitKeep;
    int gap = 0;             // Between the screens in stacked and side by side, in 3DS pixels.
    int corner = kBottomRight;
    float smallSize = 0.30f; // Height of the small screen, as a part of the large screen's height.
    float smallX = 0.70f, smallY = 0.70f;  // kCustom: its top left corner, as parts of the large screen.
};

struct Rect {
    float x = 0, y = 0, w = 0, h = 0;
    bool visible = false;
    bool contains(float px, float py) const { return visible && px >= x && py >= y && px < x + w && py < y + h; }
};

struct Placement {
    Rect top, bottom;
    Rect large;              // kLargeSmall: the large screen, which the small one is placed relative to.
    bool bottomOnTop = false; // Draw the bottom screen after the top screen (it overlaps it).
};

// The main window, of the given client size.
Placement place(const Options& o, float width, float height);
// The bottom screen's own window (kSeparateWindows): the screen the main window does not show.
Rect placeSecondary(const Options& o, float width, float height);
// Whether the main window shows the top screen in kSeparateWindows and kSingleScreen.
inline bool mainShowsTop(const Options& o) { return !o.swap; }
// The client size of the main window at 1x the 3DS screens, for the Window Size menu.
void naturalSize(const Options& o, int& width, int& height);
// A point in a screen's rectangle as 3DS touch screen pixels (0..319, 0..239). False outside it.
bool toTouch(const Rect& bottom, float px, float py, int& tx, int& ty);
// The small screen's top left corner as kCustom stores it, for a rectangle dragged to x, y.
void customFromRect(const Placement& p, float x, float y, float& smallX, float& smallY);

}  // namespace layout
