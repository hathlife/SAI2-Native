#pragma once

#include <array>
#include <cstdint>
#include <mutex>

namespace recomp::os {

inline constexpr uint32_t kMaxFlsSlots = 128u;
inline constexpr uint32_t kFlsOutOfIndexes = 0xFFFFFFFFu;

struct FlsSlot {
    bool allocated = false;
    uint64_t callback_rip = 0; // Optional Guest PFLS_CALLBACK_FUNCTION
};

struct ThreadFlsState {
    std::array<uint64_t, kMaxFlsSlots> values{};
};

// Manages Win32 FLS slots and runs Guest destructor callbacks on thread exit.
class FlsManager {
public:
    static FlsManager& instance() {
        static FlsManager inst;
        return inst;
    }

    uint32_t alloc(uint64_t callback_rip) {
        std::lock_guard<std::mutex> lk(mu_);
        for (uint32_t i = 0; i < kMaxFlsSlots; ++i) {
            if (!slots_[i].allocated) {
                slots_[i].allocated = true;
                slots_[i].callback_rip = callback_rip;
                return i;
            }
        }
        return kFlsOutOfIndexes;
    }

    bool free(uint32_t idx) {
        if (idx >= kMaxFlsSlots) return false;
        std::lock_guard<std::mutex> lk(mu_);
        if (!slots_[idx].allocated) return false;
        slots_[idx] = FlsSlot{};
        return true;
    }

    uint64_t get_callback(uint32_t idx) const {
        if (idx >= kMaxFlsSlots) return 0;
        std::lock_guard<std::mutex> lk(mu_);
        return slots_[idx].allocated ? slots_[idx].callback_rip : 0;
    }

    void run_thread_exit_callbacks(ThreadFlsState& state);

private:
    mutable std::mutex mu_;
    std::array<FlsSlot, kMaxFlsSlots> slots_{};
};

} // namespace recomp::os
