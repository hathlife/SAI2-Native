// SAF content:// URI <-> shadow file (S:\saf\<lease_id>\<display_name>) lease table (WP3.2).

#include "saf_lease_table.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>

#if defined(__linux__) || defined(__ANDROID__)
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace recomp::dialog {

namespace {

void ensure_dir_tree(const std::string& dir) {
#if defined(__linux__) || defined(__ANDROID__)
    if (dir.empty()) return;
    std::string cur;
    for (size_t i = 0; i < dir.size(); ++i) {
        cur.push_back(dir[i]);
        if (dir[i] == '/' && cur.size() > 1) {
            mkdir(cur.c_str(), 0755);
        }
    }
    mkdir(dir.c_str(), 0755);
#else
    (void)dir;
#endif
}

uint64_t scan_max_lease_id(const std::string& root) {
    uint64_t max_id = 0;
#if defined(__linux__) || defined(__ANDROID__)
    DIR* dir = opendir(root.c_str());
    if (!dir) return 0;
    while (struct dirent* ent = readdir(dir)) {
        const char* name = ent->d_name;
        if (!name || name[0] == '\0' || name[0] == '.') continue;
        uint64_t val = 0;
        bool numeric = true;
        for (const char* p = name; *p != '\0'; ++p) {
            if (*p < '0' || *p > '9') {
                numeric = false;
                break;
            }
            const uint64_t digit = static_cast<uint64_t>(*p - '0');
            if (val > (UINT64_MAX - digit) / 10ULL) {
                numeric = false;
                break;
            }
            val = val * 10ULL + digit;
        }
        if (numeric && val > max_id) max_id = val;
    }
    closedir(dir);
#else
    (void)root;
#endif
    return max_id;
}

std::string to_lower_ascii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

} // namespace

SafLeaseTable& SafLeaseTable::instance() {
    static SafLeaseTable inst;
    return inst;
}

std::string SafLeaseTable::norm_key(const std::string& s) {
    std::string out = s;
    if (out.rfind("\\??\\", 0) == 0 || out.rfind("\\\\?\\", 0) == 0) {
        out = out.substr(4);
    }
    for (char& c : out) {
        if (c == '/') c = '\\';
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

void SafLeaseTable::set_shadow_root(std::string host_shadow_root) {
    std::lock_guard<std::mutex> lk(mu_);
    shadow_root_ = std::move(host_shadow_root);
    ensure_dir_tree(shadow_root_);
    const uint64_t max_id = scan_max_lease_id(shadow_root_);
    if (max_id < UINT64_MAX) {
        const uint64_t min_next = max_id + 1ULL;
        uint64_t cur = next_id_.load(std::memory_order_relaxed);
        while (cur < min_next && !next_id_.compare_exchange_weak(cur, min_next, std::memory_order_relaxed)) {
        }
    }
}

std::string SafLeaseTable::shadow_root() const {
    std::lock_guard<std::mutex> lk(mu_);
    return shadow_root_;
}

void SafLeaseTable::set_flush_callback(SafUriFlushCallback cb) {
    std::lock_guard<std::mutex> lk(mu_);
    flush_cb_ = std::move(cb);
}

void SafLeaseTable::set_dialog_prompt_callback(SafDialogPromptCallback cb) {
    std::lock_guard<std::mutex> lk(mu_);
    prompt_cb_ = std::move(cb);
}

std::string SafLeaseTable::sanitize_save_display_name(const std::string& raw_name,
                                                      const std::string& expected_ext) {
    std::string name = raw_name.empty() ? "untitled" : raw_name;
    std::string ext = expected_ext;
    if (!ext.empty() && ext[0] != '.') ext = "." + ext;
    const std::string low_name = to_lower_ascii(name);
    const std::string low_ext = to_lower_ascii(ext);
    // Strip OEM ROM ".sai2.bin" tampering (Appendix I.2.2)
    if (!low_ext.empty()) {
        const std::string bad_suffix = low_ext + ".bin";
        if (low_name.size() > bad_suffix.size() &&
            low_name.compare(low_name.size() - bad_suffix.size(), bad_suffix.size(), bad_suffix) == 0) {
            name.resize(name.size() - 4); // Remove ".bin"
            return name;
        }
    } else if (low_name.size() > 9 && low_name.compare(low_name.size() - 9, 9, ".sai2.bin") == 0) {
        name.resize(name.size() - 4);
        return name;
    }
    if (!low_ext.empty() &&
        (low_name.size() < low_ext.size() ||
         low_name.compare(low_name.size() - low_ext.size(), low_ext.size(), low_ext) != 0)) {
        name += ext;
    }
    return name;
}

SafLeaseEntry SafLeaseTable::stage_open_bytes(const std::string& content_uri, const std::string& display_name,
                                              const uint8_t* data, size_t size) {
    const uint64_t id = next_id_.fetch_add(1ULL, std::memory_order_relaxed);
    std::string root;
    {
        std::lock_guard<std::mutex> lk(mu_);
        root = shadow_root_;
    }
    const std::string lease_dir = root + "/" + std::to_string(id);
    ensure_dir_tree(lease_dir);

    SafLeaseEntry e{};
    e.lease_id = id;
    e.is_save = false;
    e.content_uri = content_uri;
    e.display_name = display_name.empty() ? "untitled.sai2" : display_name;
    e.shadow_host_path = lease_dir + "/" + e.display_name;
    e.shadow_win_path = "S:\\saf\\" + std::to_string(id) + "\\" + e.display_name;

    std::ofstream ofs(e.shadow_host_path, std::ios::binary | std::ios::trunc);
    if (ofs && data && size > 0) {
        ofs.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
    }
    ofs.close();

    std::lock_guard<std::mutex> lk(mu_);
    by_id_[id] = e;
    by_win_key_[norm_key(e.shadow_win_path)] = id;
    by_host_path_[e.shadow_host_path] = id;
    return e;
}

SafLeaseEntry SafLeaseTable::register_save_lease(const std::string& content_uri, const std::string& display_name,
                                                 const std::string& expected_ext) {
    const uint64_t id = next_id_.fetch_add(1ULL, std::memory_order_relaxed);
    std::string root;
    {
        std::lock_guard<std::mutex> lk(mu_);
        root = shadow_root_;
    }
    const std::string lease_dir = root + "/" + std::to_string(id);
    ensure_dir_tree(lease_dir);

    SafLeaseEntry e{};
    e.lease_id = id;
    e.is_save = true;
    e.content_uri = content_uri;
    e.display_name = sanitize_save_display_name(display_name, expected_ext);
    e.shadow_host_path = lease_dir + "/" + e.display_name;
    e.shadow_win_path = "S:\\saf\\" + std::to_string(id) + "\\" + e.display_name;
    e.dirty = true;

    std::lock_guard<std::mutex> lk(mu_);
    by_id_[id] = e;
    by_win_key_[norm_key(e.shadow_win_path)] = id;
    by_host_path_[e.shadow_host_path] = id;
    return e;
}

bool SafLeaseTable::find_by_path(const std::string& win_or_host_path, SafLeaseEntry& out) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto hit = by_host_path_.find(win_or_host_path);
    if (hit != by_host_path_.end()) {
        auto it = by_id_.find(hit->second);
        if (it != by_id_.end()) {
            out = it->second;
            return true;
        }
    }
    auto wit = by_win_key_.find(norm_key(win_or_host_path));
    if (wit != by_win_key_.end()) {
        auto it = by_id_.find(wit->second);
        if (it != by_id_.end()) {
            out = it->second;
            return true;
        }
    }
    return false;
}

bool SafLeaseTable::flush_if_leased(const std::string& win_or_host_path) {
    SafLeaseEntry entry{};
    SafUriFlushCallback cb;
    {
        std::lock_guard<std::mutex> lk(mu_);
        uint64_t id = 0;
        auto hit = by_host_path_.find(win_or_host_path);
        if (hit != by_host_path_.end()) {
            id = hit->second;
        } else {
            auto wit = by_win_key_.find(norm_key(win_or_host_path));
            if (wit != by_win_key_.end()) id = wit->second;
        }
        if (id == 0) return true; // Not a SAF lease -> no-op success
        auto it = by_id_.find(id);
        if (it == by_id_.end()) return true;
        it->second.dirty = true;
        entry = it->second;
        cb = flush_cb_;
    }

    std::ifstream ifs(entry.shadow_host_path, std::ios::binary | std::ios::ate);
    if (!ifs) return false;
    const std::streamsize sz = ifs.tellg();
    std::vector<uint8_t> bytes(static_cast<size_t>(std::max<std::streamsize>(0, sz)));
    ifs.seekg(0, std::ios::beg);
    if (sz > 0) ifs.read(reinterpret_cast<char*>(bytes.data()), sz);
    ifs.close();

    bool ok = true;
    if (cb) {
        ok = cb(entry, bytes);
    }
    if (ok) {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = by_id_.find(entry.lease_id);
        if (it != by_id_.end()) {
            it->second.flush_count++;
            it->second.dirty = false;
        }
    }
    return ok;
}

bool SafLeaseTable::flush_all_dirty() {
    std::vector<std::string> paths;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& kv : by_id_) {
            if (kv.second.dirty) paths.push_back(kv.second.shadow_win_path);
        }
    }
    bool all_ok = true;
    for (const auto& p : paths) {
        if (!flush_if_leased(p)) all_ok = false;
    }
    return all_ok;
}

bool SafLeaseTable::release_lease(uint64_t lease_id) {
    std::string host_path;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = by_id_.find(lease_id);
        if (it == by_id_.end()) return false;
        host_path = it->second.shadow_host_path;
        by_win_key_.erase(norm_key(it->second.shadow_win_path));
        by_host_path_.erase(it->second.shadow_host_path);
        by_id_.erase(it);
    }
#if defined(__linux__) || defined(__ANDROID__)
    if (!host_path.empty()) unlink(host_path.c_str());
#endif
    return true;
}

size_t SafLeaseTable::active_lease_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return by_id_.size();
}

bool SafLeaseTable::invoke_dialog_prompt(bool is_save, const std::string& default_name,
                                         const std::string& default_ext, std::string& out_win_path) const {
    SafDialogPromptCallback cb;
    {
        std::lock_guard<std::mutex> lk(mu_);
        cb = prompt_cb_;
    }
    if (!cb) return false;
    return cb(is_save, default_name, default_ext, out_win_path);
}

void SafLeaseTable::reset_for_tests() {
    std::lock_guard<std::mutex> lk(mu_);
    by_id_.clear();
    by_win_key_.clear();
    by_host_path_.clear();
    flush_cb_ = nullptr;
    prompt_cb_ = nullptr;
    next_id_.store(1ULL, std::memory_order_relaxed);
}

} // namespace recomp::dialog
