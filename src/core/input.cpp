#include "core/input.h"

#include <mutex>

namespace input {

static std::mutex g_mutex;
static State g_state;

void set(const State& s) {
    std::lock_guard l(g_mutex);
    g_state = s;
}

State get() {
    std::lock_guard l(g_mutex);
    return g_state;
}

}  // namespace input
