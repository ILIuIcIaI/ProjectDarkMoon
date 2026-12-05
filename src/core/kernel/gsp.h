// What the graphics service knows that the rest of the program needs: the framebuffer each screen shows.
#pragma once

#include <string>
#include <vector>

#include "common.h"

namespace gsp {

struct Framebuffer {
    bool valid = false;
    u32 left = 0, right = 0;  // game addresses
    u32 stride = 0, format = 0;
};

Framebuffer framebuffer(int screen);  // 0 top, 1 bottom
// The picture a screen shows now, top-down RGBA (400x240 top, 320x240 bottom). False when it has none yet.
bool screenImage(int screen, std::vector<u32>& rgba, int& width, int& height);
u64 frames();
u32 swaps(int screen);  // how often the game changed the screen's framebuffer (new pictures)
void logTransfers(int count);  // logs the next display transfers and texture copies
std::string report();

}  // namespace gsp
