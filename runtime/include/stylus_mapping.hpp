#pragma once

#include <array>
#include <cstdint>
#include <mutex>

namespace recomp::wintab {

// Host-side interpretation of physical stylus controls. Values are part of
// the Kotlin/JNI settings protocol; append new actions, never renumber.
enum class StylusAction : uint8_t {
    PassThrough = 0,
    Disabled = 1,
    Eraser = 2,
    RightClick = 3,
    MiddleClick = 4,
    KeyboardShortcut = 5,
};

inline constexpr uint8_t kStylusActionPassThrough = 0u;
inline constexpr uint8_t kStylusActionDisabled = 1u;
inline constexpr uint8_t kStylusActionEraser = 2u;
inline constexpr uint8_t kStylusActionRightClick = 3u;
inline constexpr uint8_t kStylusActionMiddleClick = 4u;
inline constexpr uint8_t kStylusActionKeyboardShortcut = 5u;
inline constexpr uint8_t kStylusModifierCtrl = 0x01u;
inline constexpr uint8_t kStylusModifierAlt = 0x02u;
inline constexpr uint8_t kStylusModifierShift = 0x04u;
inline constexpr uint8_t kStylusModifierWin = 0x08u;

// Chord wire encoding: low byte is a Windows virtual-key code (zero means
// modifiers only); high byte is the modifier mask above.
inline constexpr uint16_t stylus_key_chord(uint8_t vk, uint8_t modifiers) noexcept {
    return static_cast<uint16_t>((static_cast<uint16_t>(modifiers) << 8) | vk);
}

enum class StylusMappingPhase : uint8_t {
    Down,
    Move,
    Up,
    Cancel,
    Hover,
};

struct StylusMappingConfig {
    StylusAction primary = StylusAction::PassThrough;
    StylusAction secondary = StylusAction::PassThrough;
    StylusAction eraser_tip = StylusAction::PassThrough;
    uint16_t primary_chord = 0;
    uint16_t secondary_chord = 0;
};

struct StylusMappedInput {
    // Set when the physical eraser tip was remapped to a non-pen action.
    bool suppress_pen = false;
    // Effective pen tool after a side button mapped to Eraser is held.
    bool eraser = false;
    // Side buttons that remain ordinary WinTab/Windows Ink barrel inputs.
    uint32_t pen_buttons = 0;
    // Host-injected mouse actions: bit0 right button, bit1 middle button.
    uint32_t mouse_buttons = 0;
    // Which physical side-button sources currently hold a keyboard chord.
    uint32_t keyboard_mask = 0; // bit0 primary, bit1 secondary
    uint16_t primary_chord = 0;
    uint16_t secondary_chord = 0;
};

// Applies the user's action mapping to raw Android stylus state. Mapping is
// snapshotted for the lifetime of a pen contact and changes take effect on
// the next contact. RightClick/MiddleClick produce held-action masks; the
// pointer dispatcher turns their edges into WM_*BUTTON* messages.
class StylusMappingEngine {
public:
    static StylusMappingEngine& instance() {
        static StylusMappingEngine inst;
        return inst;
    }

    bool configure(StylusMappingConfig cfg) noexcept {
        if (!valid(cfg.primary, true) || !valid(cfg.secondary, true) ||
            !valid(cfg.eraser_tip, false)) {
            return false;
        }
        if ((cfg.primary == StylusAction::KeyboardShortcut && cfg.primary_chord == 0) ||
            (cfg.secondary == StylusAction::KeyboardShortcut && cfg.secondary_chord == 0)) {
            return false;
        }
        std::lock_guard<std::mutex> lk(mu_);
        config_ = cfg;
        return true;
    }

    bool configure(uint8_t primary, uint8_t secondary, uint8_t eraser_tip) noexcept {
        return configure(StylusMappingConfig{static_cast<StylusAction>(primary),
                                             static_cast<StylusAction>(secondary),
                                             static_cast<StylusAction>(eraser_tip)});
    }

    StylusMappingConfig config() const noexcept {
        std::lock_guard<std::mutex> lk(mu_);
        return config_;
    }

    void reset_state() noexcept {
        std::lock_guard<std::mutex> lk(mu_);
        contact_active_ = false;
        contact_eraser_ = false;
        active_config_ = config_;
    }

    StylusMappedInput map(bool raw_eraser, uint32_t raw_buttons, StylusMappingPhase phase) noexcept {
        std::lock_guard<std::mutex> lk(mu_);
        raw_buttons &= 0x3u;
        if (phase == StylusMappingPhase::Down) {
            active_config_ = config_;
            contact_active_ = true;
        }
        const StylusMappingConfig cfg = contact_active_ ? active_config_ : config_;
        StylusMappedInput out = map_unlocked(cfg, raw_eraser, raw_buttons, phase);
        if (contact_active_ && phase != StylusMappingPhase::Down) {
            out.eraser = contact_eraser_;
        }
        if (phase == StylusMappingPhase::Down) {
            contact_eraser_ = out.eraser;
        }
        if (phase == StylusMappingPhase::Up || phase == StylusMappingPhase::Cancel) {
            contact_active_ = false;
            contact_eraser_ = false;
        }
        return out;
    }

private:
    static bool valid(StylusAction action, bool allow_keyboard) noexcept {
        const uint8_t value = static_cast<uint8_t>(action);
        return value <= (allow_keyboard ? kStylusActionKeyboardShortcut
                                        : kStylusActionMiddleClick);
    }

    static StylusMappedInput map_unlocked(const StylusMappingConfig& cfg, bool raw_eraser,
                                          uint32_t raw_buttons, StylusMappingPhase phase) noexcept {
        StylusMappedInput out{};
        const bool held_now = phase != StylusMappingPhase::Cancel;
        const bool raw_eraser_contact = phase == StylusMappingPhase::Down || phase == StylusMappingPhase::Move;
        if (raw_eraser) {
            switch (cfg.eraser_tip) {
            case StylusAction::Disabled:
                out.suppress_pen = true;
                return out;
            case StylusAction::RightClick:
            case StylusAction::MiddleClick:
                out.suppress_pen = true;
                if (raw_eraser_contact) {
                    out.mouse_buttons = cfg.eraser_tip == StylusAction::RightClick ? 0x1u : 0x2u;
                }
                return out;
            default:
                out.eraser = true;
                break;
            }
        }

        auto map_button = [&](StylusAction action, uint32_t raw_bit) {
            if ((raw_buttons & raw_bit) == 0) return;
            switch (action) {
            case StylusAction::PassThrough:
                out.pen_buttons |= raw_bit;
                break;
            case StylusAction::Eraser:
                out.eraser = true;
                break;
            case StylusAction::RightClick:
                if (held_now) out.mouse_buttons |= 0x1u;
                break;
            case StylusAction::MiddleClick:
                if (held_now) out.mouse_buttons |= 0x2u;
                break;
            case StylusAction::KeyboardShortcut:
                if (held_now) {
                    if (raw_bit == 0x1u) {
                        out.keyboard_mask |= 0x1u;
                        out.primary_chord = cfg.primary_chord;
                    } else {
                        out.keyboard_mask |= 0x2u;
                        out.secondary_chord = cfg.secondary_chord;
                    }
                }
                break;
            case StylusAction::Disabled:
                break;
            }
        };
        // A right/middle eraser tip was handled above and never reaches here.
        map_button(cfg.primary, 0x1u);
        map_button(cfg.secondary, 0x2u);
        if (phase == StylusMappingPhase::Cancel) {
            out.mouse_buttons = 0;
        }
        return out;
    }

    mutable std::mutex mu_;
    StylusMappingConfig config_{};
    StylusMappingConfig active_config_{};
    bool contact_active_ = false;
    bool contact_eraser_ = false;
};

} // namespace recomp::wintab
