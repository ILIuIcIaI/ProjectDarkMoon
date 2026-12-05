// The game's sound output: stereo 16-bit frames at the 3DS DSP's rate. The DSP service pushes them, the shell
// plays them.
#pragma once

#include "common.h"

namespace audio {

constexpr int kRate = 32728;

void push(const s16* stereo, int frames);
// Takes up to `frames` frames; returns how many it had.
int pull(s16* stereo, int frames);
int buffered();
void clear();

}  // namespace audio
