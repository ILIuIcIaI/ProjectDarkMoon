// Writes an RGBA picture (top-down, R in the lowest byte) as a compressed PNG, without a compression library. The file
// holds RGB when every alpha byte is 255 (screenshots) and RGBA otherwise. Safe to call from several threads at once.
#pragma once

#include <string>
#include <vector>

#include "common.h"

bool writePng(const fs::path& path, const u32* rgba, int width, int height);
