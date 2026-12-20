#include "user32_queue.hpp"

#include <cstring>

namespace recomp::gui {

bool WindowManager::try_synthesize_paint_or_timer(uint32_t tid, uint64_t f_hwnd, uint32_t lo, uint32_t hi,
                                                  WinMsg64* out) {
    if (!out) return false;
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& kv : windows_) {
        auto& w = kv.second;
        if (!w || w->owner_tid != tid || !w->visible || !w->needs_paint) continue;
        WinMsg64 synth{};
        synth.hwnd = w->hwnd;
        synth.message = kWmPaint;
        if (matches_filter(synth, f_hwnd, lo, hi)) {
            w->needs_paint = false;
            *out = synth;
            return true;
        }
    }
    return false;
}

} // namespace recomp::gui
