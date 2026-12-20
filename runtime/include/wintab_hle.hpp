#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace recomp::wintab {

inline constexpr uint32_t kWtDefBase = 0x7FF0u;
inline constexpr uint32_t kWtPacketMsg = kWtDefBase + 0u;
inline constexpr uint32_t kWtProximityMsg = kWtDefBase + 5u;
inline constexpr uint32_t kCxoSystem = 0x0001u;
inline constexpr uint32_t kCxoPen = 0x0002u;
inline constexpr uint32_t kCxoMessages = 0x0004u;
inline constexpr uint32_t kTpsProximity = 0x0001u;
inline constexpr uint32_t kTpsInvert = 0x0010u;

inline constexpr uint32_t kPkContext = 0x0001u;
inline constexpr uint32_t kPkStatus = 0x0002u;
inline constexpr uint32_t kPkTime = 0x0004u;
inline constexpr uint32_t kPkChanged = 0x0008u;
inline constexpr uint32_t kPkSerialNumber = 0x0010u;
inline constexpr uint32_t kPkCursor = 0x0020u;
inline constexpr uint32_t kPkButtons = 0x0040u;
inline constexpr uint32_t kPkX = 0x0080u;
inline constexpr uint32_t kPkY = 0x0100u;
inline constexpr uint32_t kPkZ = 0x0200u;
inline constexpr uint32_t kPkNormalPressure = 0x0400u;
inline constexpr uint32_t kPkTangentPressure = 0x0800u;
inline constexpr uint32_t kPkOrientation = 0x1000u;
inline constexpr uint32_t kPkRotation = 0x2000u;

inline constexpr uint32_t kSupportedPktData =
    kPkContext | kPkStatus | kPkTime | kPkChanged | kPkSerialNumber | kPkCursor |
    kPkButtons | kPkX | kPkY | kPkZ | kPkNormalPressure | kPkOrientation;

inline constexpr int32_t kSubpixelScale = 16;
inline constexpr int32_t kMaxPressure = 4096;

struct WinTabAxis {
    int32_t axMin;
    int32_t axMax;
    uint32_t axUnits;
    uint32_t axResolution;
};
static_assert(sizeof(WinTabAxis) == 16);

struct WinTabOrientation {
    int32_t orAzimuth;
    int32_t orAltitude;
    int32_t orTwist;
};
static_assert(sizeof(WinTabOrientation) == 12);

// Exact Win64 LOGCONTEXTW (212 bytes, 4-byte aligned)
struct LogContextW {
    char16_t lcName[40];
    uint32_t lcOptions;
    uint32_t lcStatus;
    uint32_t lcLocks;
    uint32_t lcMsgBase;
    uint32_t lcDevice;
    uint32_t lcPktRate;
    uint32_t lcPktData;
    uint32_t lcPktMode;
    uint32_t lcMoveMask;
    uint32_t lcBtnDnMask;
    uint32_t lcBtnUpMask;
    int32_t lcInOrgX, lcInOrgY, lcInOrgZ;
    int32_t lcInExtX, lcInExtY, lcInExtZ;
    int32_t lcOutOrgX, lcOutOrgY, lcOutOrgZ;
    int32_t lcOutExtX, lcOutExtY, lcOutExtZ;
    uint32_t lcSensX, lcSensY, lcSensZ;
    int32_t lcSysMode;
    int32_t lcSysOrgX, lcSysOrgY;
    int32_t lcSysExtX, lcSysExtY;
    uint32_t lcSysSensX, lcSysSensY;
};
static_assert(sizeof(LogContextW) == 212 && alignof(LogContextW) == 4);

struct RawStylusSample {
    uint32_t serial;
    uint32_t time_ms;
    float norm_x;
    float norm_y;
    float pressure;
    int32_t azimuth_10;
    int32_t altitude_10;
    uint32_t buttons;
    uint32_t cursor_id;
    uint32_t status_flags;
    bool is_state_edge;
};

template <size_t CapacityPow2>
class LockFreeStylusRing {
    static_assert((CapacityPow2 & (CapacityPow2 - 1)) == 0);

public:
    bool try_push(const RawStylusSample& s) noexcept {
        const size_t w = write_idx_.load(std::memory_order_relaxed);
        const size_t r = read_idx_.load(std::memory_order_acquire);
        const size_t free_slots = CapacityPow2 - (w - r);
        if (free_slots == 0 || (!s.is_state_edge && free_slots <= 2)) {
            return false;
        }
        buf_[w & (CapacityPow2 - 1)] = s;
        write_idx_.store(w + 1, std::memory_order_release);
        return true;
    }

    bool try_pop(RawStylusSample& out) noexcept {
        const size_t r = read_idx_.load(std::memory_order_relaxed);
        const size_t w = write_idx_.load(std::memory_order_acquire);
        if (r == w) return false;
        out = buf_[r & (CapacityPow2 - 1)];
        read_idx_.store(r + 1, std::memory_order_release);
        return true;
    }

    bool empty() const noexcept {
        return read_idx_.load(std::memory_order_acquire) == write_idx_.load(std::memory_order_acquire);
    }

    void clear() noexcept {
        read_idx_.store(write_idx_.load(std::memory_order_acquire), std::memory_order_release);
    }

private:
    alignas(64) std::atomic<size_t> write_idx_{0};
    alignas(64) std::atomic<size_t> read_idx_{0};
    std::array<RawStylusSample, CapacityPow2> buf_{};
};

inline size_t calc_packet_stride(uint32_t pkt_data) noexcept {
    size_t off = 0;
    const size_t align = (pkt_data & kPkContext) ? 8u : 4u;
    if (pkt_data & kPkContext) off += 8;
    if (pkt_data & kPkStatus) off += 4;
    if (pkt_data & kPkTime) off += 4;
    if (pkt_data & kPkChanged) off += 4;
    if (pkt_data & kPkSerialNumber) off += 4;
    if (pkt_data & kPkCursor) off += 4;
    if (pkt_data & kPkButtons) off += 4;
    if (pkt_data & kPkX) off += 4;
    if (pkt_data & kPkY) off += 4;
    if (pkt_data & kPkZ) off += 4;
    if (pkt_data & kPkNormalPressure) off += 4;
    if (pkt_data & kPkTangentPressure) off += 4;
    if (pkt_data & kPkOrientation) off += 12;
    if (pkt_data & kPkRotation) off += 12;
    return (off + align - 1) & ~(align - 1);
}

inline void pack_wintab_packet(uint64_t hctx, const LogContextW& lc, const RawStylusSample& s, uint8_t* dst) noexcept {
    const uint32_t m = lc.lcPktData;
    const size_t stride = calc_packet_stride(m);
    std::memset(dst, 0, stride);
    auto put_u32 = [&](size_t& off, uint32_t v) {
        std::memcpy(dst + off, &v, 4);
        off += 4;
    };
    auto put_i32 = [&](size_t& off, int32_t v) {
        std::memcpy(dst + off, &v, 4);
        off += 4;
    };
    const double nx = std::clamp<double>(s.norm_x, 0.0, 1.0);
    const double ny = std::clamp<double>(s.norm_y, 0.0, 1.0);
    const int32_t out_x = lc.lcOutOrgX + static_cast<int32_t>(std::llround(nx * lc.lcOutExtX));
    const int32_t out_y = (lc.lcOutExtY < 0)
                              ? (lc.lcOutOrgY + static_cast<int32_t>(std::llround(ny * (-lc.lcOutExtY))))
                              : (lc.lcOutOrgY + static_cast<int32_t>(std::llround((1.0 - ny) * lc.lcOutExtY)));
    const uint32_t press = static_cast<uint32_t>(std::clamp<double>(s.pressure, 0.0, 1.0) * kMaxPressure);
    size_t off = 0;
    if (m & kPkContext) {
        std::memcpy(dst + off, &hctx, 8);
        off += 8;
    }
    if (m & kPkStatus) put_u32(off, s.status_flags);
    if (m & kPkTime) put_u32(off, s.time_ms);
    if (m & kPkChanged) put_u32(off, m);
    if (m & kPkSerialNumber) put_u32(off, s.serial);
    if (m & kPkCursor) put_u32(off, s.cursor_id);
    if (m & kPkButtons) put_u32(off, s.buttons);
    if (m & kPkX) put_i32(off, out_x);
    if (m & kPkY) put_i32(off, out_y);
    if (m & kPkZ) put_i32(off, 0);
    if (m & kPkNormalPressure) put_u32(off, press);
    if (m & kPkTangentPressure) put_u32(off, 0);
    if (m & kPkOrientation) {
        put_i32(off, s.azimuth_10);
        put_i32(off, s.altitude_10);
        put_i32(off, 0);
    }
    if (m & kPkRotation) {
        put_i32(off, 0);
        put_i32(off, 0);
        put_i32(off, 0);
    }
}

struct WinTabContext {
    uint64_t hctx = 0;
    uint64_t hwnd = 0;
    uint32_t owner_tid = 0;
    bool enabled = false;
    LogContextW lc{};
    LockFreeStylusRing<1024> ring;
    std::atomic<bool> wt_msg_pending{false};
    RawStylusSample last_popped{};
};

class WinTabManager {
public:
    static WinTabManager& instance() {
        static WinTabManager inst;
        return inst;
    }

    void set_logical_desktop(int32_t w, int32_t h) noexcept {
        desktop_w_.store(w, std::memory_order_relaxed);
        desktop_h_.store(h, std::memory_order_relaxed);
    }

    LogContextW make_default_context(bool system_ctx) const noexcept {
        const int32_t w = desktop_w_.load(std::memory_order_relaxed);
        const int32_t h = desktop_h_.load(std::memory_order_relaxed);
        LogContextW lc{};
        lc.lcOptions = system_ctx ? (kCxoSystem | kCxoMessages) : kCxoMessages;
        lc.lcMsgBase = kWtDefBase;
        lc.lcPktRate = 240;
        lc.lcPktData = kSupportedPktData;
        lc.lcMoveMask = kPkX | kPkY | kPkNormalPressure | kPkOrientation;
        lc.lcBtnDnMask = 0xFFFFFFFFu;
        lc.lcBtnUpMask = 0xFFFFFFFFu;
        lc.lcInExtX = w * kSubpixelScale;
        lc.lcInExtY = h * kSubpixelScale;
        lc.lcOutExtX = w * kSubpixelScale;
        lc.lcOutExtY = system_ctx ? -(h * kSubpixelScale) : (h * kSubpixelScale);
        lc.lcSensX = 0x00010000u;
        lc.lcSensY = 0x00010000u;
        lc.lcSysExtX = w;
        lc.lcSysExtY = h;
        lc.lcSysSensX = 0x00010000u;
        lc.lcSysSensY = 0x00010000u;
        return lc;
    }

    uint64_t wt_open_w(uint64_t hwnd, uint32_t owner_tid, const LogContextW* in_lc, bool enable) {
        if (!in_lc) return 0;
        auto ctx = std::make_shared<WinTabContext>();
        std::lock_guard<std::mutex> lk(mu_);
        ctx->hctx = next_hctx_;
        next_hctx_ += 4;
        ctx->hwnd = hwnd;
        ctx->owner_tid = owner_tid;
        ctx->lc = *in_lc;
        ctx->lc.lcPktData &= kSupportedPktData;
        ctx->enabled = enable;
        contexts_[ctx->hctx] = ctx;
        if (enable) active_ctx_ = ctx;
        return ctx->hctx;
    }

    bool wt_close(uint64_t hctx) {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = contexts_.find(hctx);
        if (it == contexts_.end()) return false;
        if (active_ctx_ == it->second) active_ctx_.reset();
        contexts_.erase(it);
        return true;
    }

    bool wt_enable(uint64_t hctx, bool enable) {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = contexts_.find(hctx);
        if (it == contexts_.end()) return false;
        it->second->enabled = enable;
        if (enable)
            active_ctx_ = it->second;
        else if (active_ctx_ == it->second)
            active_ctx_.reset();
        return true;
    }

    int32_t wt_packets_get(uint64_t hctx, int32_t max_pkts, void* lp_pkts) {
        std::shared_ptr<WinTabContext> ctx;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = contexts_.find(hctx);
            if (it == contexts_.end()) return 0;
            ctx = it->second;
        }
        if (max_pkts <= 0) return 0;
        const size_t stride = calc_packet_stride(ctx->lc.lcPktData);
        auto* dst = static_cast<uint8_t*>(lp_pkts);
        int32_t count = 0;
        RawStylusSample sample{};
        while (count < max_pkts && ctx->ring.try_pop(sample)) {
            ctx->last_popped = sample;
            if (dst) {
                pack_wintab_packet(ctx->hctx, ctx->lc, sample, dst + count * stride);
            }
            ++count;
        }
        if (ctx->ring.empty()) {
            ctx->wt_msg_pending.store(false, std::memory_order_release);
        }
        return count;
    }

    std::shared_ptr<WinTabContext> active_context() {
        std::lock_guard<std::mutex> lk(mu_);
        return (active_ctx_ && active_ctx_->enabled) ? active_ctx_ : nullptr;
    }

    int32_t desktop_w() const noexcept { return desktop_w_.load(std::memory_order_relaxed); }
    int32_t desktop_h() const noexcept { return desktop_h_.load(std::memory_order_relaxed); }

private:
    std::mutex mu_;
    uint64_t next_hctx_ = 0x0000000060000100ULL;
    std::atomic<int32_t> desktop_w_{1920};
    std::atomic<int32_t> desktop_h_{1080};
    std::unordered_map<uint64_t, std::shared_ptr<WinTabContext>> contexts_;
    std::shared_ptr<WinTabContext> active_ctx_;
};

} // namespace recomp::wintab
