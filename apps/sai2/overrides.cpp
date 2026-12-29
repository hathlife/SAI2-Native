// SAI 2 application-specific optional overrides (kept out of the generic x64 runtime core).
// WP3.1/WP3.4: wires userenv.dll hijack blocking, pre-boot .lpk .rdata patching,
// sai2.ini [Locale] clean-room INI routing, SAF CLSID locks, and PE-fingerprinted
// runtime state profiles (e.g., Text tool detection).

#include "lpk_patcher.hpp"
#include "module_manager.hpp"
#include "ntdll_kernel_hle.hpp"
#include "application_runtime.hpp"
#include "recomp_helpers.hpp"
#include "sai2_sfl_layout.hpp"
#include "win32_window_styles.hpp"

#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace recomp::apps {

struct AppOverrideHooks {
    const char* app_id = "sai2";
    bool intercept_sai2_ini_locale = true;
    bool block_hijack_userenv_dll = true;
    bool enforce_saf_file_dialogs = true;
};

struct TextToolSemanticLayout {
    bool supported = false;
    uint64_t builtin_table_rva = 0;
    uint32_t builtin_count = 0;
    uint64_t tool_inner_offset = 0;
    uint64_t tool_type_offset = 0;
    uint64_t tool_name_offset = 0;
    uint64_t tool_name_capacity = 0;
    uint32_t text_tool_type_id = 0;
    std::array<char, 33> text_tool_name{};
};

struct Sai2RuntimeProfile {
    bool enabled = false;
    uint32_t pe_timestamp = 0;
    uint32_t size_of_image = 0;
    uint64_t active_tool_ptr_rva = 0;
    uint64_t text_tool_vma = 0;
    uint64_t workspace_index_rva = 0;
    uint64_t workspace_table_rva = 0;
    std::string text_tool_status = "vma_only";
    std::string stylus_slot_status = "unavailable";
    std::string sfl_layout_status = "disabled";
    std::string sfl_menu_status = "disabled";
    std::string profile_name;
    std::string status = "unloaded";
};

static AppOverrideHooks g_sai2_hooks{};
static std::string g_lpk_dir;
static std::string g_profiles_dir;
static recomp::i18n::LpkApplyResult g_last_lpk_result{};
static Sai2RuntimeProfile g_active_profile{};
static TextToolSemanticLayout g_text_tool_semantic{};
static StylusSlotLayout g_stylus_slot_profile{};
static SflWindowInfoLayout g_sfl_window_info_layout{};
static SflMenuLayout g_sfl_menu_layout{};
static std::atomic<uint64_t> g_active_tool_ptr_va{0};
static std::atomic<uint32_t> g_active_tool_type_offset{0};

namespace {

uint16_t read_u16_le(const std::vector<uint8_t>& buf, size_t off) noexcept {
    return static_cast<uint16_t>(buf[off]) |
           (static_cast<uint16_t>(buf[off + 1]) << 8u);
}

uint32_t read_u32_le(const std::vector<uint8_t>& buf, size_t off) noexcept {
    return static_cast<uint32_t>(buf[off]) |
           (static_cast<uint32_t>(buf[off + 1]) << 8u) |
           (static_cast<uint32_t>(buf[off + 2]) << 16u) |
           (static_cast<uint32_t>(buf[off + 3]) << 24u);
}

bool read_pe64_fingerprint(const std::vector<uint8_t>& raw_pe,
                           uint32_t& out_timestamp,
                           uint32_t& out_size_of_image) noexcept {
    if (raw_pe.size() < 0x40) return false;
    if (raw_pe[0] != 'M' || raw_pe[1] != 'Z') return false;
    const uint32_t e_lfanew = read_u32_le(raw_pe, 0x3C);
    if (static_cast<size_t>(e_lfanew) + 4 + 20 + 60 > raw_pe.size()) return false;
    if (std::memcmp(raw_pe.data() + e_lfanew, "PE\0\0", 4) != 0) return false;

    const size_t fh_off = static_cast<size_t>(e_lfanew) + 4;
    const uint16_t machine = read_u16_le(raw_pe, fh_off);
    const uint32_t timestamp = read_u32_le(raw_pe, fh_off + 4);
    const uint16_t opt_size = read_u16_le(raw_pe, fh_off + 16);
    if (machine != 0x8664u || opt_size < 60u) return false;

    const size_t opt_off = fh_off + 20;
    if (opt_off + 60 > raw_pe.size()) return false;
    const uint16_t magic = read_u16_le(raw_pe, opt_off);
    if (magic != 0x020Bu) return false; // PE32+

    const uint32_t size_of_image = read_u32_le(raw_pe, opt_off + 56);
    if (size_of_image == 0) return false;

    out_timestamp = timestamp;
    out_size_of_image = size_of_image;
    return true;
}

bool extract_json_string(const std::string& json, const char* key, std::string& out) {
    const std::string needle = std::string("\"") + key + "\"";
    size_t pos = json.find(needle);
    while (pos != std::string::npos) {
        size_t p = pos + needle.size();
        while (p < json.size() && std::isspace(static_cast<unsigned char>(json[p]))) ++p;
        if (p < json.size() && json[p] == ':') {
            ++p;
            while (p < json.size() && std::isspace(static_cast<unsigned char>(json[p]))) ++p;
            if (p >= json.size() || json[p] != '"') return false;
            ++p;
            const size_t start = p;
            while (p < json.size() && json[p] != '"') {
                if (json[p] == '\\' && p + 1 < json.size()) ++p;
                ++p;
            }
            if (p >= json.size()) return false;
            out = json.substr(start, p - start);
            return true;
        }
        pos = json.find(needle, pos + 1);
    }
    return false;
}

bool parse_u64_field(const std::string& text, uint64_t& out) noexcept {
    if (text.empty()) return false;
    errno = 0;
    char* end = nullptr;
    const unsigned long long val = std::strtoull(text.c_str(), &end, 0);
    if (errno != 0 || end == text.c_str() || *end != '\0') return false;
    out = static_cast<uint64_t>(val);
    return true;
}

bool bool_field(const std::string& json, const char* key, bool& out, bool& present) {
    std::string text;
    present = extract_json_string(json, key, text);
    if (!present) return true;
    uint64_t value = 0;
    if (!parse_u64_field(text, value) || value > 1) return false;
    out = value != 0;
    return true;
}

bool u64_field(const std::string& json, const char* key, uint64_t& out) {
    std::string text;
    return extract_json_string(json, key, text) && parse_u64_field(text, out);
}

bool sha256_matches(const std::string& expected_hex, const std::vector<uint8_t>& raw_pe) {
    if (expected_hex.size() != 64) return false;
    const auto actual = recomp::i18n::sha256_bytes(raw_pe.data(), raw_pe.size());
    static constexpr char kHex[] = "0123456789abcdef";
    for (size_t i = 0; i < actual.size(); ++i) {
        char hi = expected_hex[i * 2];
        char lo = expected_hex[i * 2 + 1];
        if (hi >= 'A' && hi <= 'F') hi = static_cast<char>(hi - 'A' + 'a');
        if (lo >= 'A' && lo <= 'F') lo = static_cast<char>(lo - 'A' + 'a');
        if (hi != kHex[actual[i] >> 4] || lo != kHex[actual[i] & 0xF]) return false;
    }
    return true;
}

// Parse and validate the optional SAI2 tool-slot layout. Missing fields mean
// the POC capability is unavailable on this build; malformed or unsafe values
// reject the layout without disabling the existing text-tool profile.
bool parse_stylus_slot_profile(const std::string& json, uintptr_t image_base,
                               uint64_t image_size, StylusSlotLayout& out,
                               uint64_t& out_ws_index_rva, uint64_t& out_ws_table_rva) {
    out = StylusSlotLayout{};
    out_ws_index_rva = 0;
    out_ws_table_rva = 0;
    bool present = false;
    bool enabled = false;
    if (!bool_field(json, "tool_slot_override_supported", enabled, present)) return false;
    if (!present || !enabled) return true;

    uint64_t slots_rva = 0, ws_index_rva = 0, ws_table_rva = 0;
    uint64_t ws_stride = 0, ws_tools_off = 0, ws_count_off = 0, ws_capacity = 0;
    uint64_t inner_off = 0, bid_off = 0, name_off = 0, name_capacity = 0;
    uint64_t ref_tag = 0, max_raw_bid = 0, slot_count64 = 0, slot_mask64 = 0;
    if (!u64_field(json, "tool_slot_slots_rva", slots_rva) ||
        !u64_field(json, "tool_slot_workspace_index_rva", ws_index_rva) ||
        !u64_field(json, "tool_slot_workspace_table_rva", ws_table_rva) ||
        !u64_field(json, "tool_slot_workspace_stride", ws_stride) ||
        !u64_field(json, "tool_slot_workspace_tools_offset", ws_tools_off) ||
        !u64_field(json, "tool_slot_workspace_count_offset", ws_count_off) ||
        !u64_field(json, "tool_slot_workspace_capacity", ws_capacity) ||
        !u64_field(json, "tool_slot_inner_offset", inner_off) ||
        !u64_field(json, "tool_slot_bid_offset", bid_off) ||
        !u64_field(json, "tool_slot_name_offset", name_off) ||
        !u64_field(json, "tool_slot_name_capacity", name_capacity) ||
        !u64_field(json, "tool_slot_ref_tag", ref_tag) ||
        !u64_field(json, "tool_slot_max_bid", max_raw_bid) ||
        !u64_field(json, "tool_slot_count", slot_count64) ||
        !u64_field(json, "tool_slot_override_mask", slot_mask64)) {
        return false;
    }
    std::string eraser_name;
    if (!extract_json_string(json, "tool_slot_eraser_name", eraser_name) ||
        eraser_name.empty() || eraser_name.size() >= out.eraser_name.size() ||
        eraser_name.size() >= name_capacity) {
        return false;
    }
    if (slot_count64 == 0 || slot_count64 > 3) return false;
    if (slot_mask64 == 0 || (slot_mask64 & ~((1ULL << slot_count64) - 1ULL)) != 0) return false;
    if (ws_stride == 0 || ws_stride >= 0x10000 || ws_capacity == 0 || ws_capacity > 256 ||
        ws_tools_off > ws_stride || ws_stride - ws_tools_off < 8 ||
        ws_count_off > ws_stride || ws_stride - ws_count_off < 4) {
        return false;
    }
    if (inner_off == 0 || inner_off >= 0x10000 || bid_off >= 0x10000 || name_off >= 0x10000 ||
        name_capacity == 0 || name_capacity > 32) {
        return false;
    }
    if (max_raw_bid == 0 || max_raw_bid > 0x0FFFFFFFULL || ref_tag > 0xFFFFFFFFULL ||
        (ref_tag & max_raw_bid) != 0) {
        return false;
    }

    auto range_ok = [image_size](uint64_t rva, uint64_t bytes) {
        return rva != 0 && rva <= image_size && bytes <= image_size - rva;
    };
    const uint64_t slot_bytes = slot_count64 * 2ULL * sizeof(uint32_t);
    const uint64_t ws_table_bytes = ws_capacity * ws_stride;
    if (!range_ok(slots_rva, slot_bytes) || !range_ok(ws_index_rva, sizeof(uint32_t)) ||
        !range_ok(ws_table_rva, ws_table_bytes)) {
        return false;
    }
    if (image_base == 0 || slots_rva > UINT64_MAX - image_base ||
        ws_index_rva > UINT64_MAX - image_base || ws_table_rva > UINT64_MAX - image_base) {
        return false;
    }

    out.supported = true;
    out.slots_va = static_cast<uint64_t>(image_base) + slots_rva;
    out.workspace_index_va = static_cast<uint64_t>(image_base) + ws_index_rva;
    out.workspace_table_va = static_cast<uint64_t>(image_base) + ws_table_rva;
    out.workspace_stride = ws_stride;
    out.workspace_tools_offset = ws_tools_off;
    out.workspace_count_offset = ws_count_off;
    out.workspace_capacity = ws_capacity;
    out.tool_inner_offset = inner_off;
    out.tool_bid_offset = bid_off;
    out.tool_name_offset = name_off;
    out.tool_name_capacity = name_capacity;
    out.ref_tag = ref_tag;
    out.max_raw_bid = max_raw_bid;
    out.slot_count = static_cast<uint32_t>(slot_count64);
    out.override_slot_mask = static_cast<uint32_t>(slot_mask64);
    for (size_t i = 0; i < eraser_name.size(); ++i) out.eraser_name[i] = eraser_name[i];
    out_ws_index_rva = ws_index_rva;
    out_ws_table_rva = ws_table_rva;
    return true;
}

bool is_valid_guest_va(uint64_t va, size_t bytes) noexcept {
    return va >= 0x10000ULL && va < recomp::kGuestVaLimit &&
           bytes <= recomp::kGuestVaLimit - va;
}

// Validate base_va before adding offset so NULL or wrapping high pointers can
// never alias into [0x10000, kGuestVaLimit).
bool is_valid_guest_field(uint64_t base_va, uint64_t offset, size_t bytes) noexcept {
    return is_valid_guest_va(base_va, 1u) &&
           offset < recomp::kGuestVaLimit &&
           base_va <= recomp::kGuestVaLimit - offset &&
           is_valid_guest_va(base_va + offset, bytes);
}

// Parse and validate semantic Text-tool binding (built-in tool pointer table +
// inner type/name offsets). Shares wrapper->inner and inner->name offsets with
// the workspace tool layout unless overridden explicitly.
bool parse_text_tool_semantic_layout(const std::string& json, uint64_t image_size,
                                     const StylusSlotLayout& slot_profile,
                                     TextToolSemanticLayout& out) {
    out = TextToolSemanticLayout{};
    bool present = false;
    bool enabled = false;
    if (!bool_field(json, "text_tool_semantic_supported", enabled, present)) return false;
    if (!present || !enabled) return true;

    uint64_t builtin_table_rva = 0, builtin_count64 = 0;
    uint64_t type_off = 0, type_id64 = 0;
    if (!u64_field(json, "text_tool_builtin_table_rva", builtin_table_rva) ||
        !u64_field(json, "text_tool_builtin_count", builtin_count64) ||
        !u64_field(json, "text_tool_type_offset", type_off) ||
        !u64_field(json, "text_tool_type_id", type_id64)) {
        return false;
    }
    std::string text_name;
    if (!extract_json_string(json, "text_tool_name", text_name) ||
        text_name.empty() || text_name.size() >= out.text_tool_name.size()) {
        return false;
    }

    uint64_t inner_off = slot_profile.supported ? slot_profile.tool_inner_offset : 0;
    uint64_t name_off = slot_profile.supported ? slot_profile.tool_name_offset : 0;
    uint64_t name_cap = slot_profile.supported ? slot_profile.tool_name_capacity : 0;
    std::string opt_str;
    if (extract_json_string(json, "text_tool_inner_offset", opt_str)) {
        if (!parse_u64_field(opt_str, inner_off)) return false;
    } else if (inner_off == 0 && extract_json_string(json, "tool_slot_inner_offset", opt_str)) {
        if (!parse_u64_field(opt_str, inner_off)) return false;
    }
    if (extract_json_string(json, "text_tool_name_offset", opt_str)) {
        if (!parse_u64_field(opt_str, name_off)) return false;
    } else if (name_off == 0 && extract_json_string(json, "tool_slot_name_offset", opt_str)) {
        if (!parse_u64_field(opt_str, name_off)) return false;
    }
    if (extract_json_string(json, "text_tool_name_capacity", opt_str)) {
        if (!parse_u64_field(opt_str, name_cap)) return false;
    } else if (name_cap == 0 && extract_json_string(json, "tool_slot_name_capacity", opt_str)) {
        if (!parse_u64_field(opt_str, name_cap)) return false;
    }

    if (builtin_count64 == 0 || builtin_count64 > 64u) return false;
    if (type_id64 == 0 || type_id64 > 0xFFFFu) return false;
    if (inner_off == 0 || inner_off >= 0x10000u || type_off >= 0x10000u ||
        name_off >= 0x10000u || name_cap == 0 || name_cap > 32u ||
        text_name.size() >= name_cap) {
        return false;
    }
    const uint64_t table_bytes = builtin_count64 * sizeof(uint64_t);
    if (builtin_table_rva == 0 || builtin_table_rva > image_size ||
        table_bytes > image_size - builtin_table_rva) {
        return false;
    }

    out.supported = true;
    out.builtin_table_rva = builtin_table_rva;
    out.builtin_count = static_cast<uint32_t>(builtin_count64);
    out.tool_inner_offset = inner_off;
    out.tool_type_offset = type_off;
    out.tool_name_offset = name_off;
    out.tool_name_capacity = name_cap;
    out.text_tool_type_id = static_cast<uint32_t>(type_id64);
    for (size_t i = 0; i < text_name.size(); ++i) out.text_tool_name[i] = text_name[i];
    return true;
}

bool inner_matches_text_tool(uint64_t inner_va, const TextToolSemanticLayout& sem) noexcept {
    if (!is_valid_guest_field(inner_va, sem.tool_type_offset, sizeof(uint32_t)) ||
        !is_valid_guest_field(inner_va, sem.tool_name_offset, sem.tool_name_capacity)) {
        return false;
    }
    const uint32_t tool_type = recomp::mem_r<uint32_t>(inner_va + sem.tool_type_offset);
    if (tool_type != sem.text_tool_type_id) return false;
    for (size_t i = 0; i < sem.text_tool_name.size(); ++i) {
        const char expected = sem.text_tool_name[i];
        const char actual = recomp::mem_r<char>(inner_va + sem.tool_name_offset + i);
        if (actual != expected) return false;
        if (expected == '\0') return true;
    }
    return false;
}

// Resolves active_tool against the active workspace tool list. Used only as a
// fallback when the built-in tool table has not yet initialized newtext; when
// active_tool matches a live workspace tool's inner pointer, sets out_is_text
// from its semantic type/name and returns true so stale text_tool_vma values
// cannot misclassify a workspace brush as Text.
bool resolve_active_tool_in_workspace(uint64_t image_base, uint64_t ws_index_rva,
                                      uint64_t ws_table_rva, uint64_t active_tool,
                                      const StylusSlotLayout& ws_layout,
                                      const TextToolSemanticLayout& sem,
                                      bool& out_is_text) noexcept {
    if (!ws_layout.supported || ws_index_rva == 0 || ws_table_rva == 0) return false;
    if (!is_valid_guest_field(image_base, ws_index_rva, sizeof(uint32_t))) return false;
    const uint32_t ws_index = recomp::mem_r<uint32_t>(image_base + ws_index_rva);
    if (ws_index >= ws_layout.workspace_capacity) return false;
    if (!is_valid_guest_field(image_base, ws_table_rva, sizeof(uint64_t))) return false;
    const uint64_t ws_table_va = image_base + ws_table_rva;
    const uint64_t ws_entry_offset = static_cast<uint64_t>(ws_index) * ws_layout.workspace_stride;
    if (!is_valid_guest_field(ws_table_va, ws_entry_offset, sizeof(uint64_t))) return false;
    const uint64_t ws = recomp::mem_r<uint64_t>(ws_table_va + ws_entry_offset);
    if (!is_valid_guest_field(ws, ws_layout.workspace_tools_offset, sizeof(uint64_t)) ||
        !is_valid_guest_field(ws, ws_layout.workspace_count_offset, sizeof(uint32_t))) {
        return false;
    }
    const uint64_t tools = recomp::mem_r<uint64_t>(ws + ws_layout.workspace_tools_offset);
    const uint32_t count = recomp::mem_r<uint32_t>(ws + ws_layout.workspace_count_offset);
    if (count == 0 || count > 256u || !is_valid_guest_va(tools, count * sizeof(uint64_t))) {
        return false;
    }
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t wrapper = recomp::mem_r<uint64_t>(tools + i * sizeof(uint64_t));
        if (!is_valid_guest_field(wrapper, ws_layout.tool_inner_offset, sizeof(uint64_t))) {
            continue;
        }
        const uint64_t inner = recomp::mem_r<uint64_t>(wrapper + ws_layout.tool_inner_offset);
        if (inner == active_tool) {
            out_is_text = inner_matches_text_tool(inner, sem);
            return true;
        }
    }
    return false;
}

// Resolves active_tool against SAI2's static built-in tool pointer table
// (0..9), where newtext (type=5, name="newtext") lives. Checked before mutable
// workspace tool lists so periodic UI-thread polling avoids racing workspace
// edits once built-in tools are initialized.
bool resolve_active_tool_in_builtins(uint64_t image_base, uint64_t active_tool,
                                     const TextToolSemanticLayout& sem,
                                     bool& out_is_text) noexcept {
    const size_t table_bytes = static_cast<size_t>(sem.builtin_count) * sizeof(uint64_t);
    if (!is_valid_guest_field(image_base, sem.builtin_table_rva, table_bytes)) return false;
    const uint64_t table_va = image_base + sem.builtin_table_rva;

    bool saw_builtin_text_tool = false;
    for (uint32_t i = 0; i < sem.builtin_count; ++i) {
        const uint64_t wrapper = recomp::mem_r<uint64_t>(table_va + i * sizeof(uint64_t));
        if (!is_valid_guest_field(wrapper, sem.tool_inner_offset, sizeof(uint64_t))) {
            continue;
        }
        const uint64_t inner = recomp::mem_r<uint64_t>(wrapper + sem.tool_inner_offset);
        if (!is_valid_guest_va(inner, 1u)) continue;
        const bool is_text = inner_matches_text_tool(inner, sem);
        if (is_text) saw_builtin_text_tool = true;
        if (inner == active_tool) {
            out_is_text = is_text;
            return true;
        }
    }
    if (saw_builtin_text_tool) {
        out_is_text = false;
        return true;
    }
    return false;
}

// The SFL virtual-style word is private heap layout, validated independently
// for each PE build. Only the two documented bit groups may be touched.
bool parse_sfl_window_info_layout(const std::string& json, SflWindowInfoLayout& out) {
    out = SflWindowInfoLayout{};
    bool present = false;
    bool enabled = false;
    if (!bool_field(json, "sfl_layout_supported", enabled, present)) return false;
    if (!present || !enabled) return true;

    uint64_t style_offset = 0, caption_box_mask = 0, placement_mask = 0;
    if (!u64_field(json, "sfl_wininfo_style_offset", style_offset) ||
        !u64_field(json, "sfl_caption_box_mask", caption_box_mask) ||
        !u64_field(json, "sfl_placement_mask", placement_mask)) {
        return false;
    }
    constexpr uint64_t kMaxWinInfoOffset = 0x10000u;
    constexpr uint64_t kSafeCaptionMask =
        recomp::win32::kWsMinimizeBox | recomp::win32::kWsMaximizeBox;
    constexpr uint64_t kSafePlacementMask =
        recomp::win32::kWsMaximize | recomp::win32::kWsMinimize;
    if (style_offset < sizeof(uint32_t) || style_offset > kMaxWinInfoOffset ||
        (style_offset & 3u) != 0 ||
        caption_box_mask == 0 || (caption_box_mask & ~kSafeCaptionMask) != 0 ||
        placement_mask == 0 || (placement_mask & ~kSafePlacementMask) != 0) {
        return false;
    }
    out.supported = true;
    out.style_offset = static_cast<uint32_t>(style_offset);
    out.caption_box_mask = static_cast<uint32_t>(caption_box_mask);
    out.placement_mask = static_cast<uint32_t>(placement_mask);

    std::string flags_off_str, fs_mask_str, fs_off_str;
    const bool has_flags_off = extract_json_string(json, "sfl_wininfo_flags_offset", flags_off_str);
    const bool has_fs_mask = extract_json_string(json, "sfl_wininfo_fullscreen_flag_mask", fs_mask_str);
    const bool has_fs_off = extract_json_string(json, "sfl_wininfo_fullscreen_offset", fs_off_str);
    if (has_flags_off || has_fs_mask || has_fs_off) {
        uint64_t flags_off = 0, fs_mask = 0, fs_off = 0;
        if (!has_flags_off || !has_fs_mask || !has_fs_off ||
            !parse_u64_field(flags_off_str, flags_off) ||
            !parse_u64_field(fs_mask_str, fs_mask) ||
            !parse_u64_field(fs_off_str, fs_off) ||
            flags_off < sizeof(uint32_t) || flags_off > kMaxWinInfoOffset || (flags_off & 3u) != 0 ||
            fs_off < sizeof(uint32_t) || fs_off > kMaxWinInfoOffset ||
            fs_mask == 0 || fs_mask > 0xFFFFFFFFULL) {
            out = SflWindowInfoLayout{};
            return false;
        }
        out.fullscreen_supported = true;
        out.flags_offset = static_cast<uint32_t>(flags_off);
        out.fullscreen_flag_mask = static_cast<uint32_t>(fs_mask);
        out.fullscreen_offset = static_cast<uint32_t>(fs_off);
    }
    return true;
}

bool parse_sfl_menu_layout(const std::string& json, SflMenuLayout& out) {
    out = SflMenuLayout{};
    std::string text;
    if (!extract_json_string(json, "sfl_other_menu_id", text)) return true;
    uint64_t id = 0;
    if (!parse_u64_field(text, id)) return false;
    // SAI2's built-in FuncCat_* menu IDs live in 0x20000..0x27FFF and never
    // overlap our injected 0x28100..0x281FE host command range.
    if (id < 0x20000u || id > 0x27FFFu) return false;
    out.supported = true;
    out.other_menu_id = static_cast<uint32_t>(id);
    return true;
}

void load_sai2_profile_for_pe(const recomp::ldr::LoadedModule& mod,
                              const std::vector<uint8_t>& raw_pe) {
    g_active_profile = Sai2RuntimeProfile{};
    g_text_tool_semantic = TextToolSemanticLayout{};
    g_stylus_slot_profile = StylusSlotLayout{};
    g_sfl_window_info_layout = SflWindowInfoLayout{};
    g_sfl_menu_layout = SflMenuLayout{};
    g_active_tool_ptr_va.store(0, std::memory_order_release);
    g_active_tool_type_offset.store(0, std::memory_order_relaxed);

    uint32_t pe_ts = 0;
    uint32_t pe_soi = 0;
    if (!read_pe64_fingerprint(raw_pe, pe_ts, pe_soi)) {
        g_active_profile.status = "pe_header_invalid";
        return;
    }
    if (mod.size_of_image != pe_soi) {
        g_active_profile.status = "size_of_image_mismatch";
        return;
    }
    if (g_profiles_dir.empty()) {
        g_active_profile.status = "profiles_dir_unset";
        return;
    }

    std::error_code ec;
    if (!std::filesystem::exists(g_profiles_dir, ec) ||
        !std::filesystem::is_directory(g_profiles_dir, ec)) {
        g_active_profile.status = "profiles_dir_missing";
        return;
    }

    bool saw_any_json = false;
    for (const auto& entry : std::filesystem::directory_iterator(g_profiles_dir, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        const auto& path = entry.path();
        if (path.extension() != ".json") continue;
        saw_any_json = true;

        std::ifstream ifs(path);
        if (!ifs.is_open()) continue;
        std::ostringstream oss;
        oss << ifs.rdbuf();
        const std::string content = oss.str();

        std::string ts_str, soi_str, rva_str;
        if (!extract_json_string(content, "pe_timestamp", ts_str) ||
            !extract_json_string(content, "size_of_image", soi_str) ||
            !extract_json_string(content, "active_tool_ptr_rva", rva_str)) {
            continue;
        }

        uint64_t ts = 0, soi = 0, rva = 0;
        if (!parse_u64_field(ts_str, ts) || !parse_u64_field(soi_str, soi) ||
            !parse_u64_field(rva_str, rva)) {
            continue;
        }

        if (ts != pe_ts || soi != pe_soi) continue;
        g_active_profile.profile_name = path.filename().string();
        std::string sha_str;
        if (extract_json_string(content, "sha256", sha_str) &&
            !sha256_matches(sha_str, raw_pe)) {
            g_active_profile.status = "pe_sha256_mismatch";
            return;
        }
        if (rva == 0 || rva > pe_soi || pe_soi - rva < sizeof(uint64_t)) {
            g_active_profile.status = "profile_rva_oob";
            return;
        }

        uint64_t vma = 0;
        bool vma_malformed = false;
        std::string vma_str;
        if (extract_json_string(content, "text_tool_vma", vma_str)) {
            if (!parse_u64_field(vma_str, vma)) {
                vma_malformed = true;
                vma = 0;
            }
        }

        // Parse all optional capability layouts into locals before committing
        // any global state so an early rejection can never leave half-enabled
        // capabilities behind.
        StylusSlotLayout slot_profile{};
        uint64_t ws_index_rva = 0;
        uint64_t ws_table_rva = 0;
        std::string stylus_slot_status = "unavailable";
        if (!parse_stylus_slot_profile(content, mod.base, pe_soi, slot_profile,
                                       ws_index_rva, ws_table_rva)) {
            stylus_slot_status = "invalid";
        } else if (slot_profile.supported) {
            stylus_slot_status = "matched";
        }

        TextToolSemanticLayout text_semantic{};
        bool text_semantic_invalid = false;
        std::string text_tool_status = "vma_only";
        if (!parse_text_tool_semantic_layout(content, pe_soi, slot_profile, text_semantic)) {
            text_semantic_invalid = true;
            text_tool_status = vma != 0 ? "vma_only(semantic_invalid)" : "invalid";
        } else if (text_semantic.supported) {
            text_tool_status =
                vma != 0 ? "semantic+vma" : (vma_malformed ? "semantic(vma_invalid)" : "semantic");
        } else {
            text_tool_status = vma != 0 ? "vma_only" : (vma_malformed ? "vma_invalid" : "disabled");
        }
        if (!text_semantic.supported && vma == 0) {
            g_active_profile.status = text_semantic_invalid
                                          ? "text_tool_semantic_invalid"
                                          : (vma_malformed ? "text_tool_vma_invalid"
                                                           : "text_tool_config_missing");
            return;
        }

        SflWindowInfoLayout sfl_layout{};
        std::string sfl_layout_status = "disabled";
        if (!parse_sfl_window_info_layout(content, sfl_layout)) {
            sfl_layout_status = "invalid";
        } else if (sfl_layout.supported) {
            sfl_layout_status = sfl_layout.fullscreen_supported ? "matched+fs" : "matched";
        }

        SflMenuLayout sfl_menu{};
        std::string sfl_menu_status = "disabled";
        if (!parse_sfl_menu_layout(content, sfl_menu)) {
            sfl_menu_status = "invalid";
        } else if (sfl_menu.supported) {
            char mbuf[32];
            std::snprintf(mbuf, sizeof(mbuf), "matched(0x%x)", sfl_menu.other_menu_id);
            sfl_menu_status = mbuf;
        }

        if (slot_profile.supported) g_stylus_slot_profile = slot_profile;
        if (text_semantic.supported) g_text_tool_semantic = text_semantic;
        if (sfl_layout.supported) g_sfl_window_info_layout = sfl_layout;
        if (sfl_menu.supported) g_sfl_menu_layout = sfl_menu;
        if (text_semantic.supported && mod.base != 0 &&
            rva <= UINT64_MAX - static_cast<uint64_t>(mod.base)) {
            g_active_tool_type_offset.store(static_cast<uint32_t>(text_semantic.tool_type_offset),
                                            std::memory_order_relaxed);
            g_active_tool_ptr_va.store(static_cast<uint64_t>(mod.base) + rva,
                                       std::memory_order_release);
        }

        g_active_profile.enabled = true;
        g_active_profile.pe_timestamp = static_cast<uint32_t>(ts);
        g_active_profile.size_of_image = static_cast<uint32_t>(soi);
        g_active_profile.active_tool_ptr_rva = rva;
        g_active_profile.text_tool_vma = vma;
        g_active_profile.workspace_index_rva = ws_index_rva;
        g_active_profile.workspace_table_rva = ws_table_rva;
        g_active_profile.text_tool_status = std::move(text_tool_status);
        g_active_profile.stylus_slot_status = std::move(stylus_slot_status);
        g_active_profile.sfl_layout_status = std::move(sfl_layout_status);
        g_active_profile.sfl_menu_status = std::move(sfl_menu_status);
        g_active_profile.status = "matched";
        return;
    }

    char buf[96];
    std::snprintf(buf, sizeof(buf),
                  saw_any_json ? "no_matching_profile(ts=0x%08x,soi=0x%x)"
                               : "no_profile_files(ts=0x%08x,soi=0x%x)",
                  pe_ts, pe_soi);
    g_active_profile.status = buf;
}

} // namespace

const AppOverrideHooks& get_active_app_overrides() noexcept {
    return g_sai2_hooks;
}

void set_sai2_lpk_directory(const std::string& dir) {
    g_lpk_dir = dir;
}

void set_sai2_profiles_directory(const std::string& dir) {
    g_profiles_dir = dir;
}

const recomp::i18n::LpkApplyResult& get_last_lpk_result() noexcept {
    return g_last_lpk_result;
}

std::string get_last_sai2_profile_summary() {
    if (!g_active_profile.enabled) {
        return "disabled(" + g_active_profile.status + ")";
    }
    char buf[448];
    std::snprintf(buf, sizeof(buf),
                  "matched(%s ts=0x%08x soi=0x%x rva=0x%llx vma=0x%llx text=%s slot=%s sfl=%s menu=%s)",
                  g_active_profile.profile_name.c_str(),
                  g_active_profile.pe_timestamp,
                  g_active_profile.size_of_image,
                  static_cast<unsigned long long>(g_active_profile.active_tool_ptr_rva),
                  static_cast<unsigned long long>(g_active_profile.text_tool_vma),
                  g_active_profile.text_tool_status.c_str(),
                  g_active_profile.stylus_slot_status.c_str(),
                  g_active_profile.sfl_layout_status.c_str(),
                  g_active_profile.sfl_menu_status.c_str());
    return buf;
}

bool is_sai2_text_tool_active(uint64_t image_base) noexcept {
    if (!g_active_profile.enabled ||
        !is_valid_guest_field(image_base, g_active_profile.active_tool_ptr_rva, sizeof(uint64_t))) {
        return false;
    }
    const uint64_t active_ptr_va = image_base + g_active_profile.active_tool_ptr_rva;
    const uint64_t active_tool = recomp::mem_r<uint64_t>(active_ptr_va);
    if (!is_valid_guest_va(active_tool, 1u)) return false;

    if (g_text_tool_semantic.supported) {
        bool is_text = false;
        if (resolve_active_tool_in_builtins(image_base, active_tool,
                                            g_text_tool_semantic, is_text)) {
            return is_text;
        }
        if (resolve_active_tool_in_workspace(image_base, g_active_profile.workspace_index_rva,
                                             g_active_profile.workspace_table_rva, active_tool,
                                             g_stylus_slot_profile, g_text_tool_semantic,
                                             is_text)) {
            return is_text;
        }
    }
    return g_active_profile.text_tool_vma != 0 && active_tool == g_active_profile.text_tool_vma;
}

const StylusSlotLayout* get_application_stylus_slot_layout() noexcept {
    return g_stylus_slot_profile.supported ? &g_stylus_slot_profile : nullptr;
}

SflWindowInfoLayout get_sai2_sfl_window_info_layout() noexcept {
    return g_sfl_window_info_layout;
}

void set_sai2_sfl_window_info_layout_for_tests(const SflWindowInfoLayout& layout) noexcept {
    g_sfl_window_info_layout = layout;
}

SflMenuLayout get_sai2_sfl_menu_layout() noexcept {
    return g_sfl_menu_layout;
}

void set_sai2_sfl_menu_layout_for_tests(const SflMenuLayout& layout) noexcept {
    g_sfl_menu_layout = layout;
}

bool is_sai2_brush_circle_tool_active() noexcept {
    const uint64_t active_ptr_va = g_active_tool_ptr_va.load(std::memory_order_acquire);
    if (!is_valid_guest_va(active_ptr_va, sizeof(uint64_t))) {
        return false;
    }
    const uint32_t type_offset = g_active_tool_type_offset.load(std::memory_order_relaxed);
    if (type_offset == 0u || type_offset >= 0x10000u) {
        return false;
    }
    const uint64_t active_tool = recomp::mem_r<uint64_t>(active_ptr_va);
    if (!is_valid_guest_field(active_tool, type_offset, sizeof(uint32_t))) {
        return false;
    }
    const uint32_t tool_type_id = recomp::mem_r<uint32_t>(active_tool + type_offset);
    return is_sai2_brush_circle_tool_type_id(tool_type_id);
}

void set_sai2_active_tool_type_layout_for_tests(const Sai2ActiveToolTypeLayout& layout) noexcept {
    g_active_tool_ptr_va.store(0, std::memory_order_release);
    g_active_tool_type_offset.store(layout.tool_type_offset, std::memory_order_relaxed);
    g_active_tool_ptr_va.store(layout.active_tool_ptr_va, std::memory_order_release);
}

void register_app_overrides() noexcept {
    recomp::os::register_core_hle_modules_and_exports();
    auto& mm = recomp::ldr::ModuleManager::instance();
    if (g_sai2_hooks.block_hijack_userenv_dll) {
        mm.block_hijack_dll("userenv.dll");
    }
    mm.set_pre_boot_patch_hook(
        [](const recomp::ldr::LoadedModule& mod, const std::vector<uint8_t>& raw_pe) {
            if (mod.is_dll) return;
            load_sai2_profile_for_pe(mod, raw_pe);
            if (g_lpk_dir.empty()) return;
            const std::string loc = recomp::os::get_active_locale();
            std::string lpk_path;
            if (loc == "zh-cn") {
                lpk_path = g_lpk_dir + "/sai2_zh_cn.lpk";
            } else if (loc == "zh-tw") {
                lpk_path = g_lpk_dir + "/sai2_zh_tw.lpk";
            }
            g_last_lpk_result = recomp::i18n::apply_lpk_rdata_patch(
                mod, raw_pe, lpk_path.empty() ? nullptr : lpk_path.c_str());
        });
}

} // namespace recomp::apps
