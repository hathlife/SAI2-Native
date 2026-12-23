#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace recomp::io {

inline constexpr uint64_t kInvalidHandleValue = ~0ULL;

enum class HandleKind : uint8_t {
    File,
    Directory,
    FileMapping,
    FindSearch,
    Event,
    Mutex,
    Semaphore,
    Thread,
};

struct ByteRangeLock {
    uint64_t offset = 0;
    uint64_t length = 0;
    bool exclusive = true;
};

struct GuestHandleEntry {
    uint64_t handle = 0;
    HandleKind kind = HandleKind::File;
    int posix_fd = -1;
    std::string host_path;
    std::string guest_path;
    bool delete_on_close = false;
    bool writable = false;
    std::vector<ByteRangeLock> byte_locks;
    std::vector<std::string> find_entries;
    size_t find_cursor = 0;
};

class GuestHandleTable {
public:
    static GuestHandleTable& instance() {
        static GuestHandleTable inst;
        return inst;
    }

    uint64_t allocate(std::shared_ptr<GuestHandleEntry> entry) {
        std::lock_guard<std::mutex> lk(mu_);
        const uint64_t h = next_handle_;
        next_handle_ += 4;
        entry->handle = h;
        entries_[h] = std::move(entry);
        return h;
    }

    std::shared_ptr<GuestHandleEntry> lookup(uint64_t handle) const {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = entries_.find(handle);
        return (it != entries_.end()) ? it->second : nullptr;
    }

    bool close(uint64_t handle) {
        std::lock_guard<std::mutex> lk(mu_);
        return entries_.erase(handle) > 0;
    }

private:
    mutable std::mutex mu_;
    uint64_t next_handle_ = 0x0000000000000100ULL;
    std::unordered_map<uint64_t, std::shared_ptr<GuestHandleEntry>> entries_;
};

} // namespace recomp::io
