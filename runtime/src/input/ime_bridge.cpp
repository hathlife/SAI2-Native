// Android Win32InputConnection -> IMM32 message bridge skeleton (WP2.5).

#include "user32_queue.hpp"

#include <cstdint>
#include <string>

namespace recomp::input {

inline constexpr uint32_t kWmChar = 0x0102u;
inline constexpr uint32_t kWmImeStartComposition = 0x010Du;
inline constexpr uint32_t kWmImeEndComposition = 0x010Eu;
inline constexpr uint32_t kWmImeComposition = 0x010Fu;

void on_ime_commit_utf16(uint32_t target_tid, uint64_t hwnd, const char16_t* text, size_t len) {
    if (!text || len == 0) return;
    for (size_t i = 0; i < len; ++i) {
        gui::WinMsg64 msg{};
        msg.hwnd = hwnd;
        msg.message = kWmChar;
        msg.wParam = static_cast<uint64_t>(text[i]);
        gui::WindowManager::instance().post_message(target_tid, msg);
    }
}

} // namespace recomp::input
