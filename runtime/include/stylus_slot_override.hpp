#pragma once

#include "recomp_helpers.hpp"
#include "sai2_runtime_profile.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>

namespace recomp::wintab {

using recomp::apps::Sai2StylusSlotProfile;

// In-memory POC for SAI2's internal "tool button id" slots. All SAI2 addresses
// and structure offsets come from the PE-fingerprinted JSON runtime profile.
class StylusSlotOverride {
public:
    using Slots = std::array<uint32_t, 6>; // cur/prv for up to three slots

    struct State {
        bool supported = false;
        bool enabled = false;
        bool applied = false;
        bool has_backup = false;
        bool restore_pending = false;
        uint32_t eraser_bid = 0;
        uint32_t eraser_ref = 0;
        Slots backup{};
        Slots current{};
    };

    static StylusSlotOverride& instance() {
        static StylusSlotOverride inst;
        return inst;
    }

    State request(bool enabled, const Slots* backup = nullptr) noexcept {
        std::lock_guard<std::mutex> lk(mu_);
        enabled_ = enabled;
        if (backup != nullptr) {
            backup_ = *backup;
            has_backup_ = true;
        }
        applied_ = false;
        restore_pending_ = !enabled && has_backup_;
        needs_check_.store(enabled_ || restore_pending_, std::memory_order_release);
        return snapshot_locked();
    }

    State snapshot() const noexcept {
        std::lock_guard<std::mutex> lk(mu_);
        return snapshot_locked();
    }

    // Called only from guest HLE message-loop entry, after SAI has initialized
    // its workspace and before the fetched input message is dispatched.
    bool apply_if_needed() noexcept {
        if (!needs_check_.load(std::memory_order_acquire)) return false;
        std::lock_guard<std::mutex> lk(mu_);
        const recomp::apps::Sai2StylusSlotProfile* layout =
            recomp::apps::get_sai2_stylus_slot_profile();
        if (layout == nullptr) {
            supported_ = false;
            current_ = {};
            needs_check_.store(false, std::memory_order_release);
            return false;
        }
        supported_ = true;
        if (!slots_va_valid(*layout)) {
            current_ = {};
            return false;
        }
        current_ = read_slots(*layout);
        if (!enabled_) {
            if (!restore_pending_ || !has_backup_) {
                needs_check_.store(false, std::memory_order_release);
                return false;
            }
            write_alternate_slots(*layout, backup_);
            current_ = read_slots(*layout);
            applied_ = false;
            restore_pending_ = false;
            needs_check_.store(false, std::memory_order_release);
            return true;
        }
        if (applied_ && eraser_ref_ != 0 && slots_match_ref(*layout, current_, eraser_ref_)) {
            return false;
        }
        uint32_t bid = 0;
        if (!find_eraser_bid(*layout, bid)) return false;
        const uint32_t ref = static_cast<uint32_t>(layout->ref_tag) | bid;
        if (!has_backup_) {
            backup_ = current_;
            has_backup_ = true;
        }
        if (slots_match_ref(*layout, current_, ref)) {
            if (!applied_ || eraser_bid_ != bid) {
                eraser_bid_ = bid;
                eraser_ref_ = ref;
                applied_ = true;
                return true;
            }
            return false;
        }
        Slots next = current_;
        for (uint32_t slot = 0; slot < layout->slot_count; ++slot) {
            if ((layout->override_slot_mask & (1u << slot)) == 0) continue;
            next[slot * 2u] = ref;
            next[slot * 2u + 1u] = ref;
        }
        write_alternate_slots(*layout, next);
        current_ = read_slots(*layout);
        eraser_bid_ = bid;
        eraser_ref_ = ref;
        applied_ = true;
        restore_pending_ = false;
        return true;
    }

private:
    static bool is_valid_guest_va(uint64_t va, size_t bytes) noexcept {
        return va >= 0x10000ULL && va < recomp::kGuestVaLimit &&
               bytes <= recomp::kGuestVaLimit - va;
    }

    static bool slots_va_valid(const Sai2StylusSlotProfile& layout) noexcept {
        const size_t count =
            std::min<size_t>(6u, static_cast<size_t>(layout.slot_count) * 2u);
        return count != 0 && is_valid_guest_va(layout.slots_va, count * sizeof(uint32_t));
    }

    static bool slots_match_ref(const Sai2StylusSlotProfile& layout, const Slots& slots,
                                uint32_t ref) noexcept {
        for (uint32_t slot = 0; slot < layout.slot_count; ++slot) {
            if ((layout.override_slot_mask & (1u << slot)) == 0) continue;
            const size_t cur = slot * 2u;
            if (cur + 1u >= slots.size() || slots[cur] != ref || slots[cur + 1u] != ref) {
                return false;
            }
        }
        return true;
    }

    State snapshot_locked() const noexcept {
        State out{};
        out.supported = supported_;
        out.enabled = enabled_;
        out.applied = applied_;
        out.has_backup = has_backup_;
        out.restore_pending = restore_pending_;
        out.eraser_bid = eraser_bid_;
        out.eraser_ref = eraser_ref_;
        out.backup = backup_;
        out.current = current_;
        return out;
    }

    static Slots read_slots(const Sai2StylusSlotProfile& layout) noexcept {
        Slots out{};
        const size_t count =
            std::min<size_t>(out.size(), static_cast<size_t>(layout.slot_count) * 2u);
        for (size_t i = 0; i < count; ++i) {
            out[i] = recomp::mem_r<uint32_t>(layout.slots_va + i * sizeof(uint32_t));
        }
        return out;
    }

    static void write_alternate_slots(const Sai2StylusSlotProfile& layout,
                                      const Slots& values) noexcept {
        for (uint32_t slot = 0; slot < layout.slot_count; ++slot) {
            if ((layout.override_slot_mask & (1u << slot)) == 0) continue;
            for (uint32_t which = 0; which < 2; ++which) {
                const size_t index = slot * 2u + which;
                recomp::mem_w<uint32_t>(layout.slots_va + index * sizeof(uint32_t), values[index]);
            }
        }
    }

    static bool find_eraser_bid(const Sai2StylusSlotProfile& layout, uint32_t& bid_out) noexcept {
        if (!is_valid_guest_va(layout.workspace_index_va, sizeof(uint32_t))) return false;
        const uint32_t ws_index = recomp::mem_r<uint32_t>(layout.workspace_index_va);
        if (ws_index >= layout.workspace_capacity) return false;
        const uint64_t ws_entry_va =
            layout.workspace_table_va + static_cast<uint64_t>(ws_index) * layout.workspace_stride;
        if (!is_valid_guest_va(ws_entry_va, sizeof(uint64_t))) return false;
        const uint64_t ws = recomp::mem_r<uint64_t>(ws_entry_va);
        if (!is_valid_guest_va(ws + layout.workspace_tools_offset, sizeof(uint64_t)) ||
            !is_valid_guest_va(ws + layout.workspace_count_offset, sizeof(uint32_t))) {
            return false;
        }
        const uint64_t tools = recomp::mem_r<uint64_t>(ws + layout.workspace_tools_offset);
        const uint32_t count = recomp::mem_r<uint32_t>(ws + layout.workspace_count_offset);
        if (count == 0 || count > 256u || !is_valid_guest_va(tools, count * sizeof(uint64_t))) {
            return false;
        }
        for (uint32_t i = 0; i < count; ++i) {
            const uint64_t wrapper = recomp::mem_r<uint64_t>(tools + i * 8u);
            if (!is_valid_guest_va(wrapper + layout.tool_inner_offset, sizeof(uint64_t)) ||
                !is_valid_guest_va(wrapper + layout.tool_bid_offset, sizeof(uint32_t))) {
                continue;
            }
            const uint64_t inner = recomp::mem_r<uint64_t>(wrapper + layout.tool_inner_offset);
            if (!is_valid_guest_va(inner + layout.tool_name_offset, layout.tool_name_capacity)) {
                continue;
            }
            bool match = true;
            for (size_t n = 0; n < layout.eraser_name.size(); ++n) {
                const char expected = layout.eraser_name[n];
                const char actual = recomp::mem_r<char>(inner + layout.tool_name_offset + n);
                if (actual != expected) {
                    match = false;
                    break;
                }
                if (expected == '\0') break;
            }
            if (!match) continue;
            const uint32_t bid = recomp::mem_r<uint32_t>(wrapper + layout.tool_bid_offset);
            if (bid > layout.max_raw_bid) return false;
            bid_out = bid;
            return true;
        }
        return false;
    }

    std::atomic<bool> needs_check_{false};
    mutable std::mutex mu_;
    bool supported_ = false;
    bool enabled_ = false;
    bool applied_ = false;
    bool has_backup_ = false;
    bool restore_pending_ = false;
    uint32_t eraser_bid_ = 0;
    uint32_t eraser_ref_ = 0;
    Slots backup_{};
    Slots current_{};
};

} // namespace recomp::wintab
