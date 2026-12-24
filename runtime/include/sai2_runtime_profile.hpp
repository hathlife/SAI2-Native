#pragma once

#include <array>
#include <cstdint>

namespace recomp::apps {

// Validated, image-base-resolved SAI2 tool-slot layout. All addresses here are
// guest virtual addresses; no SAI2-specific absolute address belongs in the
// generic stylus override implementation.
struct Sai2StylusSlotProfile {
    bool supported = false;
    uint64_t slots_va = 0;
    uint64_t workspace_index_va = 0;
    uint64_t workspace_table_va = 0;
    uint64_t workspace_stride = 0;
    uint64_t workspace_tools_offset = 0;
    uint64_t workspace_count_offset = 0;
    uint64_t workspace_capacity = 0;
    uint64_t tool_inner_offset = 0;
    uint64_t tool_bid_offset = 0;
    uint64_t tool_name_offset = 0;
    uint64_t tool_name_capacity = 0;
    uint64_t ref_tag = 0;
    uint64_t max_raw_bid = 0;
    uint32_t slot_count = 0;
    uint32_t override_slot_mask = 0;
    std::array<char, 33> eraser_name{};
};

// Returns nullptr until the matching PE profile has been loaded, or if its
// optional stylus-slot layout is absent/invalid.
const Sai2StylusSlotProfile* get_sai2_stylus_slot_profile() noexcept;

} // namespace recomp::apps
