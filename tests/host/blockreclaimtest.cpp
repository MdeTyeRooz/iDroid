// SPDX-License-Identifier: GPL-3.0-or-later
//
// Host unit tests for gpu/host/block_reclaim.hpp (AsyncBlockReclaim).

#include "../../gpu/host/block_reclaim.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool ok, const char* what) {
  if (ok) {
    ++g_pass;
  } else {
    ++g_fail;
    fprintf(stderr, "FAIL: %s\n", what);
  }
}

void test_empty_fast_path() {
  AsyncBlockReclaim q;
  check(q.pending_count() == 0, "initially zero pending");
  check(!q.complete(42, 0), "complete() returns false when no async release is pending");
  q.wait_context(7);  // must return immediately for context with no in-flight items
  check(true, "wait_context returns immediately for idle context");
}

void test_basic_reclaim_and_out_of_order_completion() {
  AsyncBlockReclaim q;
  std::mutex mu;
  std::vector<AsyncBlockReclaim::Ready> done;

  std::thread worker([&] {
    for (;;) {
      AsyncBlockReclaim::Ready item{};
      uint64_t timed_out = 0;
      auto step = q.next_step(&item, &timed_out, std::chrono::milliseconds(500));
      if (step == AsyncBlockReclaim::Step::kStopped) break;
      if (step == AsyncBlockReclaim::Step::kReady) {
        {
          std::lock_guard<std::mutex> hold(mu);
          done.push_back(item);
        }
        q.finish_context_item(item.context);
      }
    }
  });

  q.register_pending(100, 1, 0x10000, 4096);
  q.register_pending(101, 1, 0x20000, 8192);
  q.register_pending(102, 2, 0x30000, 16384);
  check(q.pending_count() == 3, "3 pending after register");
  check(!q.complete(999, 0), "unrelated seqno is ignored");

  // Complete out of order (101 before 100, plus a non-OK status on 102).
  check(q.complete(101, 0), "complete seqno 101");
  check(q.complete(102, 7), "complete seqno 102 with non-OK status");
  check(!q.complete(101, 0), "duplicate complete returns false");
  q.wait_context(2);  // context 2 completes even while context 1 still has seqno 100 pending
  check(q.pending_count() == 1, "1 pending left after ctx 2 drained");

  check(q.complete(100, 0), "complete seqno 100");
  q.wait_context(1);
  check(q.pending_count() == 0, "0 pending after ctx 1 drained");

  q.stop();
  worker.join();

  check(done.size() == 3, "worker processed all 3 items");
  check(done[0].offset == 0x20000 && done[0].status == 0, "item 0 matches seqno 101");
  check(done[1].offset == 0x30000 && done[1].status == 7, "item 1 preserves non-OK status");
  check(done[2].offset == 0x10000 && done[2].status == 0, "item 2 matches seqno 100");
}

void test_wait_context_blocks_until_reclaim_finishes() {
  AsyncBlockReclaim q;
  std::atomic<bool> zero_started{false};
  std::atomic<bool> allow_finish{false};
  std::atomic<bool> waiter_done{false};

  std::thread worker([&] {
    AsyncBlockReclaim::Ready item{};
    uint64_t timed_out = 0;
    auto step = q.next_step(&item, &timed_out, std::chrono::milliseconds(500));
    check(step == AsyncBlockReclaim::Step::kReady, "worker got ready item");
    zero_started.store(true, std::memory_order_release);
    while (!allow_finish.load(std::memory_order_acquire))
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    q.finish_context_item(item.context);
    auto end = q.next_step(&item, &timed_out, std::chrono::milliseconds(500));
    check(end == AsyncBlockReclaim::Step::kStopped, "worker stopped cleanly");
  });

  q.register_pending(200, 5, 0x40000, 65536);
  std::thread closer([&] {
    q.wait_context(5);
    waiter_done.store(true, std::memory_order_release);
  });

  check(q.complete(200, 0), "complete seqno 200");
  while (!zero_started.load(std::memory_order_acquire))
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  check(!waiter_done.load(std::memory_order_acquire),
        "wait_context stays blocked while zero_block + finish_reclaim_block run");

  allow_finish.store(true, std::memory_order_release);
  closer.join();
  check(waiter_done.load(std::memory_order_acquire), "wait_context unblocks after finish_context_item");

  q.stop();
  worker.join();
}

void test_timeout_triggers_present_none_once() {
  AsyncBlockReclaim q;
  std::atomic<int> timeouts{0};
  std::atomic<uint64_t> timed_offset{0};

  std::thread worker([&] {
    for (;;) {
      AsyncBlockReclaim::Ready item{};
      uint64_t off = 0;
      auto step = q.next_step(&item, &off, std::chrono::milliseconds(25));
      if (step == AsyncBlockReclaim::Step::kStopped) break;
      if (step == AsyncBlockReclaim::Step::kTimedOut) {
        timeouts.fetch_add(1, std::memory_order_relaxed);
        timed_offset.store(off, std::memory_order_relaxed);
      } else {
        q.finish_context_item(item.context);
      }
    }
  });

  q.register_pending(300, 9, 0x80000, 4096);
  std::this_thread::sleep_for(std::chrono::milliseconds(90));
  check(timeouts.load() == 1, "present_none timeout fires exactly once per stuck release");
  check(timed_offset.load() == 0x80000, "timeout reports stuck block offset");

  check(q.complete(300, 0), "stuck release eventually completes");
  q.wait_context(9);
  q.stop();
  worker.join();
}

void test_surface_release_routing_and_timeout() {
  AsyncBlockReclaim q;
  std::atomic<uint32_t> timed_surface{0};
  std::atomic<uint32_t> completed_surface{0};
  std::atomic<uint32_t> completed_status{999};

  std::thread worker([&] {
    for (;;) {
      AsyncBlockReclaim::Ready item{};
      uint64_t off = 0;
      uint32_t surf = 0;
      auto step = q.next_step(&item, &off, std::chrono::milliseconds(20), &surf);
      if (step == AsyncBlockReclaim::Step::kStopped) break;
      if (step == AsyncBlockReclaim::Step::kTimedOut) {
        timed_surface.store(surf, std::memory_order_relaxed);
      } else {
        completed_surface.store(item.surface, std::memory_order_relaxed);
        completed_status.store(item.status, std::memory_order_relaxed);
        q.finish_context_item(item.context);
      }
    }
  });

  q.register_pending(400, 12, 0x90000, 16384, /*surface=*/777);
  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  check(timed_surface.load() == 777, "surface timeout reports stuck IOSurfaceID");

  check(q.complete(400, 5), "refused surface release completes with non-OK status");
  q.wait_context(12);
  check(completed_surface.load() == 777, "completed Ready preserves IOSurfaceID");
  check(completed_status.load() == 5, "completed Ready preserves non-OK status");

  q.stop();
  worker.join();
}

}  // namespace

int main() {
  test_empty_fast_path();
  test_basic_reclaim_and_out_of_order_completion();
  test_wait_context_blocks_until_reclaim_finishes();
  test_timeout_triggers_present_none_once();
  test_surface_release_routing_and_timeout();
  printf("blockreclaimtest: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail == 0 ? 0 : 1;
}
