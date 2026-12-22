#pragma once

#include <atomic>
#include <cstdint>

namespace recomp::host {

// The current Android shell is a permanently immersive fullscreen HUD. Its
// guest window is a fixed drawing surface, so desktop-style minimize/restore
// and caption dragging of SAI's primary window are not presented as actions.
// A future maintenance Activity or windowed shell can select NativeWindowed
// before boot without reverting the underlying Win32 placement machinery.
enum class HostPresentationMode : uint8_t {
    AndroidFullscreenHud,
    NativeWindowed,
};

inline constexpr bool allows_primary_caption_actions(HostPresentationMode mode) noexcept {
    return mode == HostPresentationMode::NativeWindowed;
}

inline constexpr bool allows_primary_caption_drag(HostPresentationMode mode) noexcept {
    return mode == HostPresentationMode::NativeWindowed;
}

inline std::atomic<HostPresentationMode>& host_presentation_mode_storage() noexcept {
    static std::atomic<HostPresentationMode> mode{HostPresentationMode::AndroidFullscreenHud};
    return mode;
}

inline HostPresentationMode host_presentation_mode() noexcept {
    return host_presentation_mode_storage().load(std::memory_order_acquire);
}

inline void set_host_presentation_mode(HostPresentationMode mode) noexcept {
    host_presentation_mode_storage().store(mode, std::memory_order_release);
}

} // namespace recomp::host
