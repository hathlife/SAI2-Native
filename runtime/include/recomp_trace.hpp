#pragma once

#include "recomp_helpers.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace recomp::trace {

inline constexpr char kTraceMagic[8] = {'R', 'C', 'T', 'R', 'A', 'C', 'E', '1'};
inline constexpr uint32_t kTraceKindBb = 1u;
inline constexpr uint32_t kTraceKindInsn = 2u;
inline constexpr size_t kDefaultBufferBytes = 1024u * 1024u; // 1 MiB flush buffer

// Binary record layout shared verbatim with tools/diff_oracle.py and tools/diff_compare.py.
struct TraceRecord {
    uint64_t rip;
    uint32_t kind;
    uint32_t flags_low;
    uint64_t state_hash;
};

static_assert(sizeof(TraceRecord) == 24);

inline uint64_t fnv1a_hash_context(const CPUContext& ctx, bool include_xmm = false) noexcept {
    constexpr uint64_t kOffset = 0xCBF29CE484222325ULL;
    constexpr uint64_t kPrime = 0x00000100000001B3ULL;
    uint64_t h = kOffset;
    auto mix = [&](uint64_t word) noexcept {
        h ^= word;
        h *= kPrime;
    };
    for (int i = 0; i < 16; ++i) {
        mix(ctx.gpr[i]);
    }
    mix(ctx.rflags & 0x8D5ULL);
    if (include_xmm) {
        for (int i = 0; i < 16; ++i) {
            uint64_t lo = 0, hi = 0;
            std::memcpy(&lo, &ctx.xmm[i], 8);
            std::memcpy(&hi, reinterpret_cast<const uint8_t*>(&ctx.xmm[i]) + 8, 8);
            mix(lo);
            mix(hi);
        }
    }
    return h;
}

class TraceWriter {
public:
    static constexpr size_t kCapacity = kDefaultBufferBytes / sizeof(TraceRecord);

    bool open(const char* path) noexcept {
        close();
        fp_ = std::fopen(path, "wb");
        if (!fp_) {
            return false;
        }
        std::fwrite(kTraceMagic, 1, sizeof(kTraceMagic), fp_);
        count_ = 0;
        return true;
    }

    void record(uint64_t rip, uint32_t kind, const CPUContext& ctx, bool include_xmm = false) noexcept {
        if (!fp_) {
            return;
        }
        if (count_ >= kCapacity) {
            flush();
        }
        buf_[count_++] = TraceRecord{
            rip,
            kind,
            static_cast<uint32_t>(ctx.rflags & 0xFFFFFFFFULL),
            fnv1a_hash_context(ctx, include_xmm),
        };
    }

    void flush() noexcept {
        if (fp_ && count_ > 0) {
            std::fwrite(buf_, sizeof(TraceRecord), count_, fp_);
            count_ = 0;
        }
    }

    void close() noexcept {
        flush();
        if (fp_) {
            std::fclose(fp_);
            fp_ = nullptr;
        }
    }

    ~TraceWriter() { close(); }

private:
    std::FILE* fp_ = nullptr;
    size_t count_ = 0;
    TraceRecord buf_[kCapacity]{};
};

} // namespace recomp::trace
