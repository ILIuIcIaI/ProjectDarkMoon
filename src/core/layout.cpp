#include "core/layout.h"

#include <algorithm>
#include <cmath>

namespace layout {

namespace {

// Fits content of size cw x ch into the window, as the fit mode says, centred. sx and sy are the
// scale applied to the content in each direction.
void fitInto(int fit, float cw, float ch, float ww, float wh, float& x, float& y, float& sx, float& sy) {
    if (ww <= 0 || wh <= 0) {
        x = y = 0, sx = sy = 0;
        return;
    }
    if (fit == kFitStretch) {
        sx = ww / cw, sy = wh / ch;
    } else {
        float s = std::min(ww / cw, wh / ch);
        if (fit == kFitInteger && s >= 1) s = std::floor(s);
        sx = sy = s;
    }
    x = std::round((ww - cw * sx) / 2);
    y = std::round((wh - ch * sy) / 2);
}

Rect rect(float x, float y, float w, float h) {
    Rect r;
    r.x = x, r.y = y, r.w = w, r.h = h, r.visible = w > 0 && h > 0;
    return r;
}

// One screen alone in the window.
Rect single(int fit, bool top, float ww, float wh) {
    const float cw = top ? kTopW : kBottomW, ch = top ? kTopH : kBottomH;
    float x, y, sx, sy;
    fitInto(fit, cw, ch, ww, wh, x, y, sx, sy);
    return rect(x, y, cw * sx, ch * sy);
}

}  // namespace

Placement place(const Options& o, float ww, float wh) {
    Placement p;
    // The screen in the top screen's place and the one in the bottom screen's place.
    Rect* first = o.swap ? &p.bottom : &p.top;
    Rect* second = o.swap ? &p.top : &p.bottom;
    const float firstW = o.swap ? kBottomW : kTopW, secondW = o.swap ? kTopW : kBottomW;
    const float gap = (float)std::clamp(o.gap, 0, 240);
    switch (o.mode) {
        case kStacked: {
            const float cw = std::max(firstW, secondW), ch = kTopH + gap + kBottomH;
            float x, y, sx, sy;
            fitInto(o.fit, cw, ch, ww, wh, x, y, sx, sy);
            *first = rect(x + (cw - firstW) / 2 * sx, y, firstW * sx, kTopH * sy);
            *second = rect(x + (cw - secondW) / 2 * sx, y + (kTopH + gap) * sy, secondW * sx, kBottomH * sy);
            break;
        }
        case kSideBySide: {
            const float cw = firstW + gap + secondW, ch = kTopH;
            float x, y, sx, sy;
            fitInto(o.fit, cw, ch, ww, wh, x, y, sx, sy);
            *first = rect(x, y, firstW * sx, kTopH * sy);
            *second = rect(x + (firstW + gap) * sx, y, secondW * sx, kBottomH * sy);
            break;
        }
        case kLargeSmall: {
            const bool topLarge = !o.swap;
            Rect large = single(o.fit, topLarge, ww, wh);
            // The small screen keeps the shape the large one has: stretched alike when the large one is.
            const float largeNativeW = topLarge ? kTopW : kBottomW, largeNativeH = kTopH;
            const float stretch = (large.w / largeNativeW) / (large.h / largeNativeH);
            const float smallNativeW = topLarge ? kBottomW : kTopW, smallNativeH = kBottomH;
            const float h = std::round(large.h * std::clamp(o.smallSize, 0.1f, 0.9f));
            const float w = std::round(h * smallNativeW / smallNativeH * stretch);
            const float margin = std::round(std::min(large.w, large.h) * 0.02f);
            float x = 0, y = 0;
            const float left = large.x + margin, right = large.x + large.w - margin - w, center = large.x + (large.w - w) / 2;
            const float upper = large.y + margin, lower = large.y + large.h - margin - h, middle = large.y + (large.h - h) / 2;
            switch (o.corner) {
                case kTopLeft: x = left, y = upper; break;
                case kTopCenter: x = center, y = upper; break;
                case kTopRight: x = right, y = upper; break;
                case kMiddleLeft: x = left, y = middle; break;
                case kMiddleRight: x = right, y = middle; break;
                case kBottomLeft: x = left, y = lower; break;
                case kBottomCenter: x = center, y = lower; break;
                case kBottomRight: x = right, y = lower; break;
                default:
                    x = large.x + std::clamp(o.smallX, 0.0f, 1.0f) * large.w;
                    y = large.y + std::clamp(o.smallY, 0.0f, 1.0f) * large.h;
                    x = std::clamp(x, large.x, std::max(large.x, large.x + large.w - w));
                    y = std::clamp(y, large.y, std::max(large.y, large.y + large.h - h));
                    break;
            }
            const Rect small = rect(std::round(x), std::round(y), w, h);
            p.large = large;
            if (topLarge) p.top = large, p.bottom = small, p.bottomOnTop = true;
            else p.bottom = large, p.top = small;
            break;
        }
        case kSeparateWindows:
        case kSingleScreen:
        default:
            if (mainShowsTop(o)) p.top = single(o.fit, true, ww, wh);
            else p.bottom = single(o.fit, false, ww, wh);
            break;
    }
    return p;
}

Rect placeSecondary(const Options& o, float ww, float wh) { return single(o.fit, !mainShowsTop(o), ww, wh); }

void naturalSize(const Options& o, int& w, int& h) {
    const int gap = std::clamp(o.gap, 0, 240);
    switch (o.mode) {
        case kStacked: w = kTopW, h = kTopH + gap + kBottomH; break;
        case kSideBySide: w = kTopW + gap + kBottomW, h = kTopH; break;
        default: w = mainShowsTop(o) || o.mode == kLargeSmall ? kTopW : kBottomW, h = kTopH; break;
    }
}

bool toTouch(const Rect& r, float px, float py, int& tx, int& ty) {
    if (!r.contains(px, py)) return false;
    tx = std::clamp((int)((px - r.x) / r.w * kBottomW), 0, kBottomW - 1);
    ty = std::clamp((int)((py - r.y) / r.h * kBottomH), 0, kBottomH - 1);
    return true;
}

void customFromRect(const Placement& p, float x, float y, float& smallX, float& smallY) {
    const Rect& l = p.large;
    if (l.w <= 0 || l.h <= 0) return;
    smallX = std::clamp((x - l.x) / l.w, 0.0f, 1.0f);
    smallY = std::clamp((y - l.y) / l.h, 0.0f, 1.0f);
}

}  // namespace layout
