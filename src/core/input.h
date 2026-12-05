// The 3DS controls as the game sees them. The shell fills this from keyboard, gamepad and mouse;
// the HID service hands it to the game.
#pragma once
#include <atomic>

#include "common.h"

namespace input {

// Bits as in the 3DS HID pad register.
enum Button : u32 {
    kA = 1 << 0, kB = 1 << 1, kSelect = 1 << 2, kStart = 1 << 3,
    kRight = 1 << 4, kLeft = 1 << 5, kUp = 1 << 6, kDown = 1 << 7,
    kR = 1 << 8, kL = 1 << 9, kX = 1 << 10, kY = 1 << 11,
    kZL = 1 << 14, kZR = 1 << 15,
};

// One state as a whole, so the game never sees half of a change.
struct State {
    u32 buttons = 0;
    s16 circleX = 0, circleY = 0;  // Circle Pad, -156..156 as the hardware reports, up is positive.
    bool touching = false;
    u16 touchX = 0, touchY = 0;    // Touch screen pixels, 0..319 and 0..239.
    bool operator==(const State&) const = default;
};

void set(const State& s);
State get();

}  // namespace input
