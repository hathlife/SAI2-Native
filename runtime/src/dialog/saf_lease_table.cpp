// SAF content:// URI <-> shadow file (S:\saf\<lease_id>\<display_name>) lease table (WP2.6).

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>

namespace recomp::dialog {

struct SafLeaseEntry {
    uint64_t lease_id = 0;
    bool is_save = false;
    std::string content_uri;
    std::string display_name;
    std::string shadow_host_path;
    std::string shadow_win_path;
};

class SafLeaseTable {
public:
    static SafLeaseTable& instance() {
        static SafLeaseTable inst;
        return inst;
    }

    SafLeaseEntry register_lease(bool is_save, std::string content_uri, std::string display_name,
                                 std::string shadow_host_path) {
        const uint64_t id = next_id_.fetch_add(1ULL, std::memory_order_relaxed);
        SafLeaseEntry e{};
        e.lease_id = id;
        e.is_save = is_save;
        e.content_uri = std::move(content_uri);
        e.display_name = std::move(display_name);
        e.shadow_host_path = std::move(shadow_host_path);
        e.shadow_win_path = "S:\\saf\\" + std::to_string(id) + "\\" + e.display_name;
        std::lock_guard<std::mutex> lk(mu_);
        by_win_path_[e.shadow_win_path] = e;
        return e;
    }

private:
    std::atomic<uint64_t> next_id_{1ULL};
    std::mutex mu_;
    std::unordered_map<std::string, SafLeaseEntry> by_win_path_;
};

uint64_t get_shell_item_vtbl_va() noexcept {
    // WP2.6 replaces this with the allocated low-39-bit IShellItem vtable slot array.
    return 0;
}

bool blocking_invoke_android_saf(bool /*is_save*/, const std::string& /*default_name*/,
                                 const std::string& /*default_ext*/, std::string& /*out_win_path*/) {
    // WP2.6 wires this to JNI -> SafDialogBridge.launchOpenDialog / launchSaveDialog.
    return false;
}

} // namespace recomp::dialog
