// SAI 2 application-specific optional overrides (kept out of the generic x64 runtime core).
// WP3.1/WP3.4: wires userenv.dll hijack blocking, pre-boot .lpk .rdata patching,
// sai2.ini [Locale] clean-room INI routing, SAF CLSID locks, and PE-fingerprinted
// runtime state profiles (e.g., Text tool detection).

#include "lpk_patcher.hpp"
#include "module_manager.hpp"
#include "ntdll_kernel_hle.hpp"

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

struct Sai2RuntimeProfile {
    bool enabled = false;
    uint32_t pe_timestamp = 0;
    uint32_t size_of_image = 0;
    uint64_t active_tool_ptr_rva = 0;
    uint64_t text_tool_vma = 0;
    std::string profile_name;
    std::string status = "unloaded";
};

static AppOverrideHooks g_sai2_hooks{};
static std::string g_lpk_dir;
static std::string g_profiles_dir;
static recomp::i18n::LpkApplyResult g_last_lpk_result{};
static Sai2RuntimeProfile g_active_profile{};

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

void load_sai2_profile_for_pe(const recomp::ldr::LoadedModule& mod,
                              const std::vector<uint8_t>& raw_pe) {
    g_active_profile = Sai2RuntimeProfile{};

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

        std::string ts_str, soi_str, rva_str, vma_str;
        if (!extract_json_string(content, "pe_timestamp", ts_str) ||
            !extract_json_string(content, "size_of_image", soi_str) ||
            !extract_json_string(content, "active_tool_ptr_rva", rva_str) ||
            !extract_json_string(content, "text_tool_vma", vma_str)) {
            continue;
        }

        uint64_t ts = 0, soi = 0, rva = 0, vma = 0;
        if (!parse_u64_field(ts_str, ts) || !parse_u64_field(soi_str, soi) ||
            !parse_u64_field(rva_str, rva) || !parse_u64_field(vma_str, vma)) {
            continue;
        }

        if (ts != pe_ts || soi != pe_soi) continue;
        if (rva == 0 || vma == 0 || rva > pe_soi ||
            pe_soi - rva < sizeof(uint64_t)) {
            g_active_profile.status = "profile_rva_oob";
            g_active_profile.profile_name = path.filename().string();
            return;
        }

        g_active_profile.enabled = true;
        g_active_profile.pe_timestamp = static_cast<uint32_t>(ts);
        g_active_profile.size_of_image = static_cast<uint32_t>(soi);
        g_active_profile.active_tool_ptr_rva = rva;
        g_active_profile.text_tool_vma = vma;
        g_active_profile.profile_name = path.filename().string();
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
    char buf[192];
    std::snprintf(buf, sizeof(buf),
                  "matched(%s ts=0x%08x soi=0x%x rva=0x%llx vma=0x%llx)",
                  g_active_profile.profile_name.c_str(),
                  g_active_profile.pe_timestamp,
                  g_active_profile.size_of_image,
                  static_cast<unsigned long long>(g_active_profile.active_tool_ptr_rva),
                  static_cast<unsigned long long>(g_active_profile.text_tool_vma));
    return buf;
}

bool is_sai2_text_tool_active(uint64_t image_base) noexcept {
    if (!g_active_profile.enabled || image_base == 0) return false;
    uint64_t active_tool = 0;
    std::memcpy(&active_tool,
                reinterpret_cast<const void*>(
                    static_cast<uintptr_t>(image_base + g_active_profile.active_tool_ptr_rva)),
                sizeof(active_tool));
    return active_tool == g_active_profile.text_tool_vma;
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
