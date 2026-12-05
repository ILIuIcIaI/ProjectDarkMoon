#include "shell/screens.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <vector>

#include "common.h"
#include "core/control.h"
#include "core/gpu/d3d11.h"
#include "core/layout.h"
#include "shell/settings.h"
#include "shell/video.h"

namespace screens {

namespace {

// How many times the 3DS resolution the larger of the two screens is shown at now.
float shownScale() {
    const layout::Placement p = video::mainPlacement();
    float need = 1;
    for (const layout::Rect* r : {&p.top, &p.bottom})
        if (r->visible) need = std::max({need, r->w / layout::kTopW, r->h / layout::kTopH});
    const layout::Rect second = video::secondaryRect();
    if (second.visible) need = std::max({need, second.w / layout::kBottomW, second.h / layout::kBottomH});
    return need;
}

}  // namespace

int currentScale() {
    static int applied = 0;
    if (g_settings.renderScale > 0) {
        applied = 0;  // a switch back to fitting the window takes effect at once
        return g_settings.renderScale;
    }
    // To fit: enough pixels for the larger screen, once the window has kept its size for half a second (while it is
    // dragged, every new scale would have the card read back and draw again all its pictures). Direct3D on the
    // processor draws at 1x.
    using clock = std::chrono::steady_clock;
    static float seen = 0;
    static clock::time_point since;
    const float need = shownScale();
    const clock::time_point now = clock::now();
    if (need != seen) seen = need, since = now;
    if (!applied || now - since >= std::chrono::milliseconds(500))
        applied = video::isSoftwareDevice() ? 1 : std::clamp((int)std::ceil(need - 0.05f), 1, 6);
    return applied;
}

// Until the game draws, both screens are black, as on a console switched on without a game. Then they show what
// the game's framebuffers hold.
void update() {
    pica::setRenderScale(currentScale(), g_settings.renderScale == 0);  // the card draws as finely as the window needs (or as chosen)
    static bool cleared = false;
    static unsigned long long seen = 0;
    if (!cleared) {
        cleared = true;
        const std::vector<u32> top(size_t(layout::kTopW) * layout::kTopH, 0xFF000000u), bottom(size_t(layout::kBottomW) * layout::kBottomH, 0xFF000000u);
        video::setScreen(0, top.data(), layout::kTopW, layout::kTopH);
        video::setScreen(1, bottom.data(), layout::kBottomW, layout::kBottomH);
    }
    std::vector<unsigned> img[2];
    int w[2], h[2];
    if (core::takeScreens(seen, img, w, h))
        for (int s = 0; s < 2; s++)
            if (!img[s].empty()) video::setScreen(s, img[s].data(), w[s], h[s]);
}

}  // namespace screens
