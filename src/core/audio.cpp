#include "core/audio.h"

#include <mutex>
#include <vector>

namespace audio {

namespace {
std::mutex g_mutex;
std::vector<s16> g_ring(kRate * 2 * 2);  // two seconds of stereo
size_t g_read = 0, g_count = 0;          // in samples (two per frame)
}  // namespace

void push(const s16* stereo, int frames) {
    std::lock_guard l(g_mutex);
    const size_t n = size_t(frames) * 2;
    for (size_t k = 0; k < n; k++) {
        if (g_count == g_ring.size()) {  // full: drop the oldest
            g_read = (g_read + 1) % g_ring.size();
            g_count--;
        }
        g_ring[(g_read + g_count) % g_ring.size()] = stereo[k];
        g_count++;
    }
}

int pull(s16* stereo, int frames) {
    std::lock_guard l(g_mutex);
    const size_t n = std::min(size_t(frames) * 2, g_count & ~size_t(1));
    for (size_t k = 0; k < n; k++) stereo[k] = g_ring[(g_read + k) % g_ring.size()];
    g_read = (g_read + n) % g_ring.size();
    g_count -= n;
    return int(n / 2);
}

int buffered() {
    std::lock_guard l(g_mutex);
    return int(g_count / 2);
}

void clear() {
    std::lock_guard l(g_mutex);
    g_read = g_count = 0;
}

}  // namespace audio
