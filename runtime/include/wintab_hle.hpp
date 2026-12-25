#pragma once

#include "stylus_mapping.hpp"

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

// WinTab 1.4 message & context constants
inline constexpr uint32_t kWtDefBase = 0x7FF0u;
inline constexpr uint32_t kWtPacketMsg = kWtDefBase + 0u;
inline constexpr uint32_t kWtProximityMsg = kWtDefBase + 5u;
inline constexpr uint32_t kCxoSystem = 0x0001u;
inline constexpr uint32_t kCxoPen = 0x0002u;
inline constexpr uint32_t kCxoMessages = 0x0004u;
inline constexpr uint32_t kTpsProximity = 0x0001u;
inline constexpr uint32_t kTpsInvert = 0x0010u;

// WTInfoW categories & indices (Appendix E.2)
inline constexpr uint32_t kWtiInterface = 1u;
inline constexpr uint32_t kWtiDefContext = 3u;
inline constexpr uint32_t kWtiDefSysCtx = 4u;
inline constexpr uint32_t kWtiDevices = 100u;
inline constexpr uint32_t kWtiCursors = 200u;

inline constexpr uint32_t kDvcName = 1u;
inline constexpr uint32_t kDvcHardware = 2u;
inline constexpr uint32_t kDvcNCsrTypes = 3u;
inline constexpr uint32_t kDvcFirstCsr = 4u;
inline constexpr uint32_t kDvcPktRate = 5u;
inline constexpr uint32_t kDvcPktData = 6u;
inline constexpr uint32_t kDvcPktMode = 7u;
inline constexpr uint32_t kDvcX = 12u;
inline constexpr uint32_t kDvcY = 13u;
inline constexpr uint32_t kDvcZ = 14u;
inline constexpr uint32_t kDvcNPressure = 15u;
inline constexpr uint32_t kDvcOrientation = 17u;

inline constexpr uint32_t kCsrName = 1u;
inline constexpr uint32_t kCsrActive = 2u;
inline constexpr uint32_t kCsrPktData = 3u;
inline constexpr uint32_t kCsrButtons = 4u;
inline constexpr uint32_t kCsrButtonBits = 5u;
inline constexpr uint32_t kCsrButtonMap = 7u;
inline constexpr uint32_t kCsrSysButtonMap = 8u;
inline constexpr uint32_t kCsrCapabilities = 19u;
inline constexpr uint32_t kCsrType = 20u;
inline constexpr uint32_t kCsrTypeStylus = 0x0822u;
inline constexpr uint32_t kCsrTypeEraser = 0x082Au;

// PACKET field bitmask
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
// SAI's WinTab driver advertises 14-bit pen pressure. Keep the full range for
// the high-precision WinTab channel; Windows Ink itself is capped at 1024.
inline constexpr int32_t kMaxPressure = 16384;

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

// Exact Win64 OSVERSIONINFOW (276 bytes) for GetVersionExW -> Windows 10 (0x0A00)
struct OsVersionInfoW64 {
    uint32_t dwOSVersionInfoSize;
    uint32_t dwMajorVersion;
    uint32_t dwMinorVersion;
    uint32_t dwBuildNumber;
    uint32_t dwPlatformId;
    char16_t szCSDVersion[128];
};
static_assert(sizeof(OsVersionInfoW64) == 276);

inline bool hle_GetVersionExW(OsVersionInfoW64* info) noexcept {
    if (!info || info->dwOSVersionInfoSize < sizeof(OsVersionInfoW64)) return false;
    // Report Windows 10 (10.0.19045 / 0x0A00) so SAI 2 bypasses Vista/Win7 CLSID_RealTimeStylus COM!
    info->dwMajorVersion = 10u;
    info->dwMinorVersion = 0u;
    info->dwBuildNumber = 19045u;
    info->dwPlatformId = 2u; // VER_PLATFORM_WIN32_NT
    info->szCSDVersion[0] = 0;
    return true;
}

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
        while (lock_.test_and_set(std::memory_order_acquire)) {}
        size_t w = write_idx_.load(std::memory_order_relaxed);
        size_t r = read_idx_.load(std::memory_order_relaxed);
        size_t free_slots = CapacityPow2 - (w - r);
        if (free_slots == 0 && s.is_state_edge) {
            // Keep the newest DOWN/UP/CANCEL even after a long saturation: drop
            // one oldest queued sample to make room. Losing the lift packet
            // leaves SAI's WinTab stroke state stuck down forever.
            ++r;
            read_idx_.store(r, std::memory_order_release);
            ++free_slots;
        }
        // Reserve last 2 slots strictly for DOWN / UP / CANCEL edge packets so brush lifts never drop!
        if (free_slots == 0 || (!s.is_state_edge && free_slots <= 2)) {
            lock_.clear(std::memory_order_release);
            return false;
        }
        buf_[w & (CapacityPow2 - 1)] = s;
        write_idx_.store(w + 1, std::memory_order_release);
        lock_.clear(std::memory_order_release);
        return true;
    }

    bool try_pop(RawStylusSample& out) noexcept {
        while (lock_.test_and_set(std::memory_order_acquire)) {}
        const size_t r = read_idx_.load(std::memory_order_relaxed);
        const size_t w = write_idx_.load(std::memory_order_relaxed);
        if (r == w) {
            lock_.clear(std::memory_order_release);
            return false;
        }
        out = buf_[r & (CapacityPow2 - 1)];
        read_idx_.store(r + 1, std::memory_order_release);
        lock_.clear(std::memory_order_release);
        return true;
    }

    size_t size_approx() const noexcept {
        LockFreeStylusRing* self = const_cast<LockFreeStylusRing*>(this);
        while (self->lock_.test_and_set(std::memory_order_acquire)) {}
        const size_t n = write_idx_.load(std::memory_order_relaxed) - read_idx_.load(std::memory_order_relaxed);
        self->lock_.clear(std::memory_order_release);
        return n;
    }

    bool empty() const noexcept {
        return size_approx() == 0;
    }

    void clear() noexcept {
        while (lock_.test_and_set(std::memory_order_acquire)) {}
        read_idx_.store(write_idx_.load(std::memory_order_relaxed), std::memory_order_release);
        lock_.clear(std::memory_order_release);
    }

private:
    mutable std::atomic_flag lock_ = ATOMIC_FLAG_INIT;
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
    int32_t queue_size = 128;
    LogContextW lc{};
    LockFreeStylusRing<1024> ring;
    std::atomic<bool> wt_msg_pending{false};
    RawStylusSample last_popped{};
    // Recent serial lookup ring backing WTPacket(hctx, wSerial, lpPkt)
    std::mutex hist_mu;
    std::array<RawStylusSample, 256> serial_history{};
    void record_serial(const RawStylusSample& s) {
        std::lock_guard<std::mutex> lk(hist_mu);
        serial_history[s.serial & 255u] = s;
    }
    bool find_serial(uint32_t serial, RawStylusSample& out) {
        std::lock_guard<std::mutex> lk(hist_mu);
        const auto& slot = serial_history[serial & 255u];
        if (slot.serial == serial) {
            out = slot;
            return true;
        }
        return false;
    }
};

class WinTabManager {
public:
    static WinTabManager& instance() {
        static WinTabManager inst;
        return inst;
    }

    void set_logical_desktop(int32_t w, int32_t h) noexcept {
        const int32_t nw = w > 0 ? w : 1920;
        const int32_t nh = h > 0 ? h : 1080;
        desktop_w_.store(nw, std::memory_order_relaxed);
        desktop_h_.store(nh, std::memory_order_relaxed);
        // Keep already-open WinTab contexts synchronized when the Android
        // SurfaceView resizes (e.g., toggling the Kotlin top/bottom chrome).
        std::lock_guard<std::mutex> lk(mu_);
        for (auto& kv : contexts_) {
            if (!kv.second) continue;
            auto& lc = kv.second->lc;
            const bool neg_out_y = lc.lcOutExtY < 0;
            lc.lcInExtX = nw * kSubpixelScale;
            lc.lcInExtY = nh * kSubpixelScale;
            lc.lcOutExtX = nw * kSubpixelScale;
            lc.lcOutExtY = neg_out_y ? -(nh * kSubpixelScale) : (nh * kSubpixelScale);
            lc.lcSysExtX = nw;
            lc.lcSysExtY = nh;
        }
    }

    LogContextW make_default_context(bool system_ctx) const noexcept {
        const int32_t w = desktop_w_.load(std::memory_order_relaxed);
        const int32_t h = desktop_h_.load(std::memory_order_relaxed);
        LogContextW lc{};
        static constexpr char16_t kCtxName[] = u"Android Stylus Context";
        std::memcpy(lc.lcName, kCtxName, sizeof(kCtxName));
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

    // Complete WTInfoW supporting Appendix E.2 queries (DVC_NAME avoids "microsoft device")
    uint32_t wt_info_w(uint32_t category, uint32_t index, void* out_buf) const noexcept {
        auto write_bytes = [&](const void* src, size_t n) noexcept -> uint32_t {
            if (out_buf) std::memcpy(out_buf, src, n);
            return static_cast<uint32_t>(n);
        };
        const int32_t w = desktop_w_.load(std::memory_order_relaxed);
        const int32_t h = desktop_h_.load(std::memory_order_relaxed);

        if (category == 1u /*WTI_INTERFACE*/) {
            switch (index) {
            case 1u /*IFC_WINTABID*/: {
                static constexpr char16_t kId[] = u"SAI2-Native WinTab 1.4";
                return write_bytes(kId, sizeof(kId));
            }
            case 2u /*IFC_SPECVERSION*/:
            case 3u /*IFC_IMPLVERSION*/: {
                const uint16_t ver = 0x0104u; // WinTab 1.4
                return write_bytes(&ver, sizeof(ver));
            }
            case 4u /*IFC_NDEVICES*/: {
                const uint32_t v = 1u;
                return write_bytes(&v, sizeof(v));
            }
            case 5u /*IFC_NCURSORS*/: {
                const uint32_t v = 2u;
                return write_bytes(&v, sizeof(v));
            }
            case 6u /*IFC_NCONTEXTS*/: {
                const uint32_t v = 16u;
                return write_bytes(&v, sizeof(v));
            }
            default:
                return 0;
            }
        }
        if (category == kWtiDefContext || category == kWtiDefSysCtx) {
            const LogContextW lc = make_default_context(category == kWtiDefSysCtx);
            return write_bytes(&lc, sizeof(lc));
        }
        if (category == kWtiDevices) {
            switch (index) {
            case kDvcName: {
                // Must NOT contain "microsoft device" so SAI 2 does not blacklist WinTab!
                static constexpr char16_t kDevName[] = u"Android Stylus Digitizer";
                return write_bytes(kDevName, sizeof(kDevName));
            }
            case kDvcHardware: {
                const uint32_t hardware = 0u;
                return write_bytes(&hardware, sizeof(hardware));
            }
            case kDvcNCsrTypes: {
                const uint32_t count = 2u; // pen + eraser, matching WTI_CURSORS + 0/1
                return write_bytes(&count, sizeof(count));
            }
            case kDvcFirstCsr: {
                const uint32_t first = 0u;
                return write_bytes(&first, sizeof(first));
            }
            case kDvcPktRate: {
                const uint32_t rate = 240u;
                return write_bytes(&rate, sizeof(rate));
            }
            case kDvcPktData: {
                const uint32_t pd = kSupportedPktData;
                return write_bytes(&pd, sizeof(pd));
            }
            case kDvcPktMode: {
                const uint32_t mode = 0u; // absolute X/Y/pressure
                return write_bytes(&mode, sizeof(mode));
            }
            case kDvcX: {
                const WinTabAxis ax{0, w * kSubpixelScale, 1u, 0x03E80000u};
                return write_bytes(&ax, sizeof(ax));
            }
            case kDvcY: {
                const WinTabAxis ax{0, h * kSubpixelScale, 1u, 0x03E80000u};
                return write_bytes(&ax, sizeof(ax));
            }
            case kDvcNPressure: {
                const WinTabAxis ax{0, kMaxPressure, 0u, 0u};
                return write_bytes(&ax, sizeof(ax));
            }
            case kDvcOrientation: {
                const WinTabAxis axes[3] = {
                    {0, 3599, 3u, 0x000A0000u},    // orAzimuth
                    {-900, 900, 3u, 0x000A0000u},  // orAltitude
                    {0, 3599, 3u, 0x000A0000u},    // orTwist
                };
                return write_bytes(axes, sizeof(axes));
            }
            default:
                return 0;
            }
        }
        if (category == kWtiCursors || category == kWtiCursors + 1u) {
            const bool is_eraser = (category == kWtiCursors + 1u);
            switch (index) {
            case kCsrName: {
                if (is_eraser) {
                    static constexpr char16_t kName[] = u"Eraser";
                    return write_bytes(kName, sizeof(kName));
                }
                static constexpr char16_t kName[] = u"Stylus";
                return write_bytes(kName, sizeof(kName));
            }
            case kCsrActive: {
                const int32_t active = 1;
                return write_bytes(&active, sizeof(active));
            }
            case kCsrPktData: {
                const uint32_t pd = kSupportedPktData;
                return write_bytes(&pd, sizeof(pd));
            }
            case kCsrButtons: {
                // Packets expose tip, primary side button, secondary side button.
                const uint8_t buttons = 3u;
                return write_bytes(&buttons, sizeof(buttons));
            }
            case kCsrButtonBits: {
                const uint8_t bits = 3u;
                return write_bytes(&bits, sizeof(bits));
            }
            case kCsrButtonMap: {
                std::array<uint8_t, 32> map{};
                for (uint8_t i = 0; i < 3u; ++i) map[i] = static_cast<uint8_t>(i + 1u);
                return write_bytes(map.data(), map.size());
            }
            case kCsrSysButtonMap: {
                std::array<uint8_t, 32> map{};
                return write_bytes(map.data(), map.size());
            }
            case kCsrCapabilities: {
                const uint32_t capabilities = 0u;
                return write_bytes(&capabilities, sizeof(capabilities));
            }
            case kCsrType: {
                const uint32_t ctype = is_eraser ? kCsrTypeEraser : kCsrTypeStylus;
                return write_bytes(&ctype, sizeof(ctype));
            }
            default:
                return 0;
            }
        }
        return 0;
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

    bool wt_get_w(uint64_t hctx, LogContextW* out_lc) {
        if (!out_lc) return false;
        std::lock_guard<std::mutex> lk(mu_);
        auto it = contexts_.find(hctx);
        if (it == contexts_.end() || !it->second) return false;
        *out_lc = it->second->lc;
        return true;
    }

    bool wt_set_w(uint64_t hctx, const LogContextW* in_lc) {
        if (!in_lc) return false;
        std::lock_guard<std::mutex> lk(mu_);
        auto it = contexts_.find(hctx);
        if (it == contexts_.end() || !it->second) return false;
        it->second->lc = *in_lc;
        it->second->lc.lcPktData &= kSupportedPktData;
        return true;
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

    bool wt_overlap(uint64_t hctx, bool to_top) {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = contexts_.find(hctx);
        if (it == contexts_.end()) return false;
        if (to_top && it->second->enabled) active_ctx_ = it->second;
        return true;
    }

    int32_t wt_queue_size_get(uint64_t hctx) {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = contexts_.find(hctx);
        return (it != contexts_.end()) ? it->second->queue_size : 0;
    }

    bool wt_queue_size_set(uint64_t hctx, int32_t n_pkts) {
        if (n_pkts <= 0 || n_pkts > 1024) return false;
        std::lock_guard<std::mutex> lk(mu_);
        auto it = contexts_.find(hctx);
        if (it == contexts_.end()) return false;
        it->second->queue_size = n_pkts;
        return true;
    }

    // Primary export #1 (WP2.6): WTPacket(hCtx, wSerial, lpPkt) — fetches single packet by serial
    bool wt_packet(uint64_t hctx, uint32_t serial, void* lp_pkt) {
        std::shared_ptr<WinTabContext> ctx;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = contexts_.find(hctx);
            if (it == contexts_.end()) return false;
            ctx = it->second;
        }
        // Drain matching sample from SPSC ring or history table
        RawStylusSample sample{};
        bool found = ctx->find_serial(serial, sample);
        bool drained = false;
        if (!found) {
            RawStylusSample tmp{};
            while (ctx->ring.try_pop(tmp)) {
                drained = true;
                ctx->last_popped = tmp;
                ctx->record_serial(tmp);
                if (tmp.serial == serial) {
                    sample = tmp;
                    found = true;
                    break;
                }
            }
        }
        if (drained) ctx->wt_msg_pending.store(false, std::memory_order_release);
        if (!found) return false;
        if (lp_pkt) {
            pack_wintab_packet(ctx->hctx, ctx->lc, sample, static_cast<uint8_t*>(lp_pkt));
        }
        return true;
    }

    // Primary export #2 (WP2.6): WTPacketsGet(hCtx, cMaxPkts, lpPkts) — batch SPSC drain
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
            ctx->record_serial(sample);
            if (dst) {
                pack_wintab_packet(ctx->hctx, ctx->lc, sample, dst + count * stride);
            }
            ++count;
        }
        // The consumer owns the follow-up wake decision. Never leave the
        // coalescing latch stuck true when only part of the queue was drained.
        if (count > 0) ctx->wt_msg_pending.store(false, std::memory_order_release);
        return count;
    }

    std::shared_ptr<WinTabContext> active_context() {
        std::lock_guard<std::mutex> lk(mu_);
        return (active_ctx_ && active_ctx_->enabled) ? active_ctx_ : nullptr;
    }

    std::shared_ptr<WinTabContext> context_by_handle(uint64_t hctx) {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = contexts_.find(hctx);
        return it != contexts_.end() ? it->second : nullptr;
    }

    // Called by WTPacketsGet/WTPacket HLE after a partial drain. Claim one
    // coalesced wake for the samples still queued.
    bool wt_claim_remaining_wake(uint64_t hctx, uint32_t& serial_out) {
        const auto ctx = context_by_handle(hctx);
        if (!ctx || !(ctx->lc.lcOptions & kCxoMessages) || ctx->ring.empty()) return false;
        bool expected = false;
        if (!ctx->wt_msg_pending.compare_exchange_strong(expected, true,
                                                         std::memory_order_acq_rel)) return false;
        serial_out = ctx->last_popped.serial;
        return true;
    }

    int32_t desktop_w() const noexcept { return desktop_w_.load(std::memory_order_relaxed); }
    int32_t desktop_h() const noexcept { return desktop_h_.load(std::memory_order_relaxed); }

    void reset_for_tests() {
        std::lock_guard<std::mutex> lk(mu_);
        contexts_.clear();
        active_ctx_.reset();
    }

private:
    std::mutex mu_;
    uint64_t next_hctx_ = 0x0000000060000100ULL;
    std::atomic<int32_t> desktop_w_{1920};
    std::atomic<int32_t> desktop_h_{1080};
    std::unordered_map<uint64_t, std::shared_ptr<WinTabContext>> contexts_;
    std::shared_ptr<WinTabContext> active_ctx_;
};

// Platform-neutral stylus input packet (fed by AGDK GameActivityMotionEvent, JNI, or unit tests)
enum class InputToolType : uint8_t { Finger = 0, Stylus = 1, Eraser = 2, Mouse = 3 };
enum class InputAction : uint8_t { Down = 0, Move = 1, Up = 2, Cancel = 3, HoverEnter = 4, HoverMove = 5, HoverExit = 6 };

struct HistoricalPoint {
    float phys_x = 0.0f;
    float phys_y = 0.0f;
    float pressure = 0.0f;
    float tilt_rad = 0.0f;
    float orient_rad = 0.0f;
    uint32_t time_ms = 0;
};

struct NormalizedMotionPacket {
    InputToolType tool = InputToolType::Stylus;
    InputAction action = InputAction::Move;
    int32_t device_id = 0;
    int32_t pointer_id = 0;
    uint32_t android_buttons = 0; // bit0=primary stylus btn, bit1=secondary stylus btn
    float phys_x = 0.0f;
    float phys_y = 0.0f;
    float pressure = 0.0f;
    float tilt_rad = 0.0f;
    float orient_rad = 0.0f;
    uint64_t time_ms = 0;
    const HistoricalPoint* history = nullptr;
    size_t history_count = 0;
    // Host action-mapping result, populated at the JNI boundary. A physical
    // eraser tip remapped to RightClick/MiddleClick suppresses the pen packet
    // and delivers held mouse actions through GuestPointerDispatcher instead.
    // Kept after the original aggregate members so existing packet fixtures
    // remain source-compatible.
    uint32_t mapped_mouse_buttons = 0; // bit0=right, bit1=middle
    bool suppress_pen = false;
    uint32_t mapped_keyboard_mask = 0; // bit0=primary, bit1=secondary
    uint16_t mapped_primary_chord = 0;
    uint16_t mapped_secondary_chord = 0;
};

// Implemented in runtime/src/input/agdk_stylus_bridge.cpp
class StylusInputRouter {
public:
    static StylusInputRouter& instance();
    void set_surface_metrics(float surface_w, float surface_h, float dpi_scale) noexcept;
    // Returns true if event was routed/consumed, false if rejected (e.g., palm rejection / wrong session)
    bool process_packet(const NormalizedMotionPacket& pkt);
    bool has_active_stylus() const noexcept { return stylus_down_; }
    // Finger gestures are limited to touch-only operation. A hovering pen is
    // included because it already owns palm rejection in process_packet().
    bool stylus_proximity_active() const noexcept { return stylus_down_ || stylus_in_proximity_; }
    void reset_for_tests() noexcept;

private:
    StylusInputRouter() = default;
    float surface_w_ = 1920.0f;
    float surface_h_ = 1080.0f;
    float dpi_scale_ = 1.0f;
    int32_t active_dev_id_ = -1;
    int32_t active_ptr_id_ = -1;
    bool stylus_down_ = false;
    bool stylus_in_proximity_ = false;
    bool last_stylus_eraser_ = false;
    float last_stylus_x_ = 0.0f;
    float last_stylus_y_ = 0.0f;
    float last_stylus_pressure_ = 0.0f;
    float last_stylus_tilt_ = 0.0f;
    float last_stylus_orient_ = 0.0f;
    uint64_t last_stylus_ms_ = 0;
    std::atomic<uint32_t> next_serial_{1u};
};

} // namespace recomp::wintab
