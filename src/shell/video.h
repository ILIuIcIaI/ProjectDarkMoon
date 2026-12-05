// Shows the two 3DS screens in the main window, and the bottom screen in a window of its own when
// that layout is chosen, through Direct3D 11 (feature level 10 is enough, so old and weak graphics
// work, and without a graphics card Direct3D's own CPU renderer takes over).
#pragma once
#include <windows.h>

#include <string>

#include "common.h"
#include "core/layout.h"

namespace video {

bool init(HWND main);
void shutdown();
// True when Direct3D itself runs on the CPU, with no graphics card behind it.
bool isSoftwareDevice();
const std::wstring& adapterName();

// The bottom screen's own window.
bool attachSecondary(HWND window);
void detachSecondary();
void onResize(HWND window, int width, int height);

// A new picture for screen 0 (top) or 1 (bottom), top-down RGBA8, of any size.
void setScreen(int screen, const u32* rgba, int width, int height);
// Draws both windows with the current settings.
void present();
// Where the screens were last drawn, in client pixels, for the mouse.
layout::Placement mainPlacement();
layout::Rect secondaryRect();

// Saves the main window's picture as a PNG.
bool saveScreenshot(const std::wstring& path);

}  // namespace video

#include "core/png.h"
