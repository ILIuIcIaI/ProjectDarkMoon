// The pictures on the two screens while the game itself does not draw.
#pragma once

namespace screens {

// Puts the pictures in place.
void update();
// The internal resolution asked for: the setting, or what fits the window when it is set to fit (once its size has
// settled). A weak PC may draw a fitting scale less finely (pica::gpuTier).
int currentScale();

}  // namespace screens
