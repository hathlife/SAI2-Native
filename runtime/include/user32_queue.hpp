#pragma once

#include "recomp_helpers.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>

extern uint64_t call_guest_from_host(uint64_t guest_fn_rip, uint64_t a0 = 0, uint64_t a1 = 0,
                                     uint64_t a2 = 0, uint64_t a3 = 0);
extern uint32_t current_guest_tid() noexcept;

namespace recomp::gui {

inline constexpr uint32_t kWmQuit = 0x0012u;
inline constexpr uint32_t kWmPaint = 0x000Fu;
inline constexpr uint32_t kWmTimer = 0x0113u;
inline constexpr uint32_t kWmMouseMove = 0x0200u;

// Exact Win64 MSG layout (48 bytes)
struct WinMsg64 {
    uint64_t hwnd;    // +0x00
    uint32_t message; // +0x08
    uint32_t _pad0;   // +0x0C
    uint64_t wParam;  // +0x10
    int64_t lParam;   // +0x18
    uint32_t time;    // +0x20
    int32_t pt_x;     // +0x24
    int32_t pt_y;     // +0x28
    uint32_t _pad1;   // +0x2C
};

static_assert(sizeof(WinMsg64) == 48);

struct SentMessagePacket {
    uint64_t hwnd;
    uint32_t msg;
    uint64_t wparam;
    int64_t lparam;
    std::mutex done_mu;
    std::condition_variable done_cv;
    bool completed = false;
    int64_t result = 0;
};

struct WindowObject {
    uint64_t hwnd = 0;
    uint32_t owner_tid = 0;
    uint64_t wndproc_rip = 0;
    uint64_t parent_hwnd = 0;
    bool visible = false;
    bool needs_paint = false;
    int32_t x = 0, y = 0, w = 0, h = 0;
};

struct ThreadMessageQueue {
    std::mutex mu;
    std::condition_variable cv;
    std::deque<std::shared_ptr<SentMessagePacket>> sent_queue;
    std::deque<WinMsg64> posted_queue;
    bool quit_posted = false;
    int32_t quit_code = 0;

    void wake() { cv.notify_all(); }
};

class WindowManager {
public:
    static WindowManager& instance() {
        static WindowManager inst;
        return inst;
    }

    std::shared_ptr<ThreadMessageQueue> get_or_create_queue(uint32_t tid) {
        std::lock_guard<std::mutex> lk(mu_);
        auto& q = queues_[tid];
        if (!q) q = std::make_shared<ThreadMessageQueue>();
        return q;
    }

    void drain_sent_messages(ThreadMessageQueue& q) {
        for (;;) {
            std::shared_ptr<SentMessagePacket> pkt;
            {
                std::lock_guard<std::mutex> lk(q.mu);
                if (q.sent_queue.empty()) break;
                pkt = std::move(q.sent_queue.front());
                q.sent_queue.pop_front();
            }
            const int64_t res = dispatch_to_wndproc_unlocked(pkt->hwnd, pkt->msg, pkt->wparam, pkt->lparam);
            {
                std::lock_guard<std::mutex> dlk(pkt->done_mu);
                pkt->result = res;
                pkt->completed = true;
            }
            pkt->done_cv.notify_one();
        }
    }

    int64_t send_message(uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp) {
        uint32_t target_tid = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = windows_.find(hwnd);
            if (it == windows_.end()) return 0;
            target_tid = it->second->owner_tid;
        }
        const uint32_t my_tid = current_guest_tid();
        if (target_tid == my_tid) {
            return dispatch_to_wndproc_unlocked(hwnd, msg, wp, lp);
        }
        auto target_q = get_or_create_queue(target_tid);
        auto my_q = get_or_create_queue(my_tid);
        auto pkt = std::make_shared<SentMessagePacket>();
        pkt->hwnd = hwnd;
        pkt->msg = msg;
        pkt->wparam = wp;
        pkt->lparam = lp;
        {
            std::lock_guard<std::mutex> lk(target_q->mu);
            target_q->sent_queue.push_back(pkt);
        }
        target_q->wake();
        for (;;) {
            drain_sent_messages(*my_q);
            std::unique_lock<std::mutex> dlk(pkt->done_mu);
            if (pkt->completed) return pkt->result;
            pkt->done_cv.wait_for(dlk, std::chrono::milliseconds(1));
        }
    }

    void post_message(uint32_t target_tid, const WinMsg64& msg) {
        auto q = get_or_create_queue(target_tid);
        {
            std::lock_guard<std::mutex> lk(q->mu);
            if (msg.message == kWmMouseMove && !q->posted_queue.empty() &&
                q->posted_queue.back().message == kWmMouseMove && q->posted_queue.back().hwnd == msg.hwnd) {
                q->posted_queue.back() = msg;
            } else {
                q->posted_queue.push_back(msg);
            }
        }
        q->wake();
    }

    bool fetch_message(WinMsg64* out_msg, uint64_t filter_hwnd, uint32_t min_msg, uint32_t max_msg,
                       bool blocking, bool remove_msg) {
        auto q = get_or_create_queue(current_guest_tid());
        for (;;) {
            drain_sent_messages(*q);
            {
                std::lock_guard<std::mutex> lk(q->mu);
                for (auto it = q->posted_queue.begin(); it != q->posted_queue.end(); ++it) {
                    if (matches_filter(*it, filter_hwnd, min_msg, max_msg)) {
                        *out_msg = *it;
                        if (remove_msg) q->posted_queue.erase(it);
                        return true;
                    }
                }
                if (q->quit_posted) {
                    std::memset(out_msg, 0, sizeof(*out_msg));
                    out_msg->message = kWmQuit;
                    out_msg->wParam = static_cast<uint64_t>(q->quit_code);
                    if (remove_msg) q->quit_posted = false;
                    return true;
                }
            }
            if (try_synthesize_paint_or_timer(current_guest_tid(), filter_hwnd, min_msg, max_msg, out_msg)) {
                return true;
            }
            if (!blocking) return false;
            std::unique_lock<std::mutex> lk(q->mu);
            if (q->sent_queue.empty() && q->posted_queue.empty() && !q->quit_posted) {
                q->cv.wait_for(lk, std::chrono::milliseconds(8));
            }
        }
    }

    int64_t dispatch_to_wndproc_unlocked(uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp) {
        uint64_t proc_rip = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = windows_.find(hwnd);
            if (it == windows_.end()) return 0;
            proc_rip = it->second->wndproc_rip;
        }
        if (proc_rip == 0) return 0;
        return static_cast<int64_t>(
            call_guest_from_host(proc_rip, hwnd, msg, wp, static_cast<uint64_t>(lp)));
    }

private:
    static bool matches_filter(const WinMsg64& m, uint64_t f_hwnd, uint32_t lo, uint32_t hi) noexcept {
        if (f_hwnd != 0 && m.hwnd != f_hwnd) return false;
        if ((lo != 0 || hi != 0) && (m.message < lo || m.message > hi)) return false;
        return true;
    }

    bool try_synthesize_paint_or_timer(uint32_t tid, uint64_t f_hwnd, uint32_t lo, uint32_t hi, WinMsg64* out);

    std::mutex mu_;
    std::unordered_map<uint64_t, std::shared_ptr<WindowObject>> windows_;
    std::unordered_map<uint32_t, std::shared_ptr<ThreadMessageQueue>> queues_;
};

} // namespace recomp::gui
