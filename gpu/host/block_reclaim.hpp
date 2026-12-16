// SPDX-License-Identifier: GPL-3.0-or-later
//
// Asynchronous block reclamation queue for gpu-host's kRgfxAccelMethodFree (4/0x102) and
// kRgfxAccelMethodSurfaceBlockRelease (4/0x8).
//
// In synchronous mode, a client freeing a memory block (4/0x102) or releasing the last hold on an
// IOSurface block (4/0x8) blocked its gpu-client-N RPC thread for up to 200-410 ms waiting for
// RGFX_CMD_BLOCK_RELEASE to retire on the GPU and then running madvise(MADV_REMOVE) / memset.
// For 4/0x102 the guest kernel already unmaps the VA pages beforehand; for 4/0x8 all concurrent
// surface_block / surface_lock / surface_gone / surfaces_release_unheld callers already wait on
// `b.releasing` / `surfaces_.count(surface)` via `surface_changed_`. The host therefore only
// needs to:
//   1. Remove the block from the client's table (or mark `b.releasing = true` for 4/0x8) and post
//      RGFX_CMD_BLOCK_RELEASE strictly in-order onto ring0_submit() (preserving control-ring
//      ordering with subsequent commands).
//   2. Reserve a slot in reclaiming_blocks_ (begin_reclaim) before returning kIOReturnSuccess so
//      concurrent allocators wait on take_block_wait() instead of failing with kIOReturnNoMemory.
//   3. Have service_loop() hand the matching RGFX_EVT_COMPLETE to AsyncBlockReclaim::complete()
//      without blocking or holding Host::lock_.
//   4. Have a dedicated background thread (gpu-reclaim) run zero_block() + finish_reclaim_block()
//      (or erase/unmark the surface block for 4/0x8, or cancel_reclaim_block() on non-OK status),
//      and invoke present_none() if any release waits >= 200 ms.
//   5. Have close_context() call wait_context(c.context) after RGFX_CMD_CONTEXT_CLOSE and before
//      surfaces_release_unheld() so any refused async surface release clears `releasing` for retry
//      and no in-flight release can race with a reused context id.
//
// Lock discipline: AsyncBlockReclaim::lock_ is a leaf lock — no callback or other Host mutex is
// ever acquired while holding it.

#ifndef IDROID_GPU_HOST_BLOCK_RECLAIM_HPP
#define IDROID_GPU_HOST_BLOCK_RECLAIM_HPP

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <unordered_map>

class AsyncBlockReclaim {
 public:
  using Clock = std::chrono::steady_clock;

  struct Ready {
    uint32_t context = 0;
    uint64_t offset = 0;
    uint64_t bytes = 0;
    uint32_t status = 0;
    uint32_t surface = 0;  // 0 for kRgfxAccelMethodFree (4/0x102), IOSurfaceID for 4/0x8
  };

  enum class Step { kStopped, kReady, kTimedOut };

  // Called under Host::post_lock_ BEFORE advancing ring0_submit()'s producer pointer so the
  // device cannot complete `seqno` before it is visible in `pending_`.
  void register_pending(uint64_t seqno, uint32_t context, uint64_t offset, uint64_t bytes,
                        uint32_t surface = 0) {
    {
      std::lock_guard<std::mutex> hold(lock_);
      pending_.emplace(seqno, Pending{context, offset, bytes, surface, Clock::now(), false});
      ++in_flight_[context];
      pending_count_.fetch_add(1, std::memory_order_release);
    }
    cv_.notify_one();
  }

  // Called from service_loop() on RGFX_EVT_COMPLETE with no other lock held.
  // Fast-paths out with a single atomic load when no async block release is in flight.
  bool complete(uint64_t seqno, uint32_t status) {
    if (pending_count_.load(std::memory_order_acquire) == 0) return false;
    {
      std::lock_guard<std::mutex> hold(lock_);
      auto it = pending_.find(seqno);
      if (it == pending_.end()) return false;
      ready_.push_back(Ready{it->second.context, it->second.offset, it->second.bytes, status,
                             it->second.surface});
      pending_.erase(it);
      pending_count_.fetch_sub(1, std::memory_order_relaxed);
    }
    cv_.notify_one();
    return true;
  }

  // Blocks the gpu-reclaim worker thread until either:
  //   - kReady: a completed release is popped into *out_ready (lock_ released on return),
  //   - kTimedOut: a pending release waited >= timeout without asking present_none yet
  //                (its offset is stored in *out_timed_out_offset, and its surface id in
  //                *out_timed_out_surface if non-null; lock_ released on return),
  //   - kStopped: stop() was called and no pending/ready items remain.
  Step next_step(Ready* out_ready, uint64_t* out_timed_out_offset,
                 std::chrono::milliseconds timeout = std::chrono::milliseconds(200),
                 uint32_t* out_timed_out_surface = nullptr) {
    std::unique_lock<std::mutex> hold(lock_);
    for (;;) {
      if (!ready_.empty()) {
        *out_ready = ready_.front();
        ready_.pop_front();
        return Step::kReady;
      }
      const auto now = Clock::now();
      bool has_deadline = false;
      Clock::time_point earliest{};
      for (auto& [seqno, item] : pending_) {
        if (item.asked_present_none) continue;
        const auto deadline = item.posted_at + timeout;
        if (now >= deadline) {
          item.asked_present_none = true;
          *out_timed_out_offset = item.offset;
          if (out_timed_out_surface) *out_timed_out_surface = item.surface;
          return Step::kTimedOut;
        }
        if (!has_deadline || deadline < earliest) {
          has_deadline = true;
          earliest = deadline;
        }
      }
      if (stopped_ && pending_.empty()) return Step::kStopped;
      if (has_deadline) {
        cv_.wait_until(hold, earliest);
      } else {
        cv_.wait(hold);
      }
    }
  }

  // Called by gpu-reclaim AFTER zero_block() + finish_reclaim_block()/cancel_reclaim_block().
  void finish_context_item(uint32_t context) {
    bool drained = false;
    {
      std::lock_guard<std::mutex> hold(lock_);
      auto it = in_flight_.find(context);
      if (it != in_flight_.end()) {
        if (--it->second == 0) {
          in_flight_.erase(it);
          drained = true;
        }
      }
    }
    if (drained) done_cv_.notify_all();
  }

  // Called by close_context() with no lock held, after RGFX_CMD_CONTEXT_CLOSE and before
  // surfaces_release_unheld() / recycling the context slot.
  void wait_context(uint32_t context) {
    std::unique_lock<std::mutex> hold(lock_);
    done_cv_.wait(hold, [&] {
      auto it = in_flight_.find(context);
      return it == in_flight_.end() || it->second == 0;
    });
  }

  // Signals the worker thread to exit once all pending and ready items have drained.
  void stop() {
    {
      std::lock_guard<std::mutex> hold(lock_);
      stopped_ = true;
    }
    cv_.notify_all();
  }

  size_t pending_count() const { return pending_count_.load(std::memory_order_acquire); }

 private:
  struct Pending {
    uint32_t context = 0;
    uint64_t offset = 0;
    uint64_t bytes = 0;
    uint32_t surface = 0;
    Clock::time_point posted_at{};
    bool asked_present_none = false;
  };

  std::mutex lock_;
  std::condition_variable cv_;
  std::condition_variable done_cv_;
  std::map<uint64_t, Pending> pending_;
  std::deque<Ready> ready_;
  std::unordered_map<uint32_t, size_t> in_flight_;
  std::atomic<size_t> pending_count_{0};
  bool stopped_ = false;
};

#endif  // IDROID_GPU_HOST_BLOCK_RECLAIM_HPP
