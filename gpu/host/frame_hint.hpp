// SPDX-License-Identifier: GPL-3.0-or-later

// The host's part of each frame, timed against the panel's refresh for Android's performance
// hints (APerformanceHint, API 33).
//
// A frame of the compositor's crosses this process in stages: its command buffers, which the
// library takes from the guest, turns into Vulkan work and submits; their completion, which
// the guest's swap waits for; and the swap's present, whose surface the window draws. Each stage
// is short, and each runs on a thread of this process that wakes for it, on a CPU the kernel's
// governor keeps slow while each thread's load looks light. The compositor draws into two
// surfaces, and starts a frame only once the frame two before is off its surface: where the
// stages add up to more than a refresh, the next frame starts a refresh late.
//
// So this process keeps one hint session of its threads, the way a game's renderer does, and
// reports for each present the window drew how long the frame took from the compositor's swap
// (ikernel's SwapEnd) to the window's picture of it. The target is three quarters of the
// refresh period. After an idle gap or a run of sparse updates the first active report
// requests extra headroom (and notifies API
// 36+ PowerHAL of both CPU and GPU workload increases via APerformanceHint_notifyWorkloadIncrease),
// while the log keeps the measured time. A Pixel 11 Pro (PowerVR CXTP-48-1536) dragging its Home Screen
// at 120 Hz showed 83 to 93 frames a second
// with no session (--no-frame-hint) and 100 to 109 with one over this process's threads
// (**measured** 2026-12-11, docs/gpu/powervr.md); one over a single stage's threads did little,
// one of no thread of this process's (the GPU's headroom alone) nothing, and one over the
// compositor's threads in the guest no more than this one.
//
// This is an ordinary session. Try every thread first, even on devices that advertise a
// smaller limit for graphics pipeline sessions. Some devices refuse the full set (47 threads
// on a OnePlus CPH2651) but accept the advertised count (5). After a refusal, try that count if
// smaller, then halve down to one. Prefer the thread reporting the frame, then the window and
// core translation/display threads (`reims-vgpu.wind`, `m2v-submit`, `m2v-complete`,
// `gpu-service`, `display-link`), then frame-critical vGPU control/queue/lane/surface threads
// (`rvg-control`, `rvg-refresh`, `rvg-ring0-*`, `rvg-queue-*`, `rvg-lane-*`, `rvg-helper*`, `rvg-surfaces-*`),
// then the host's own threads, then the library's background workers (its shader compile pool and
// age timers): under a cap of five neither early-TID vGPU threads nor workers displace core frame
// threads.
//
// Never hand over more than 32 ids, however many threads there are: a refusal is recoverable,
// but one vendor's powerhal copies the ids into a 128-byte field (32 ids) without checking the
// count first, and a session of 45 overflowed it into a host kernel panic (#983). Over 32 the
// preferred order is tried truncated, and a refusal still falls back as below.
//
// Guest processes come and go with their threads. Scan at most once every two seconds and
// retry only when the full set changes, including after a refusal. API 34 can update a live
// session with setThreads. API 33 needs a new session.
#pragma once
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

class FrameHint {
  using GetManager = void* (*)();
  using CreateSession = void* (*)(void* manager, const int32_t* tids, size_t size, int64_t target_ns);
  using UpdateTarget = int (*)(void* session, int64_t target_ns);
  using ReportActual = int (*)(void* session, int64_t actual_ns);
  using CloseSession = void (*)(void* session);
  using SetThreads = int (*)(void* session, const pid_t* tids, size_t size);
  using MaxThreads = int (*)(void* manager);
  using NotifyWorkloadIncrease = int (*)(void* session, bool cpu, bool gpu, const char* debug_name);
  using ReportActual2 = int (*)(void* session, void* work_duration);
  using WdCreate = void* (*)();
  using WdRelease = void (*)(void* wd);
  using WdSetI64 = void (*)(void* wd, int64_t val);
  using CreateUsingConfig = int (*)(void* manager, void* config, void** session_out);
  using CfgCreate = void* (*)();
  using CfgRelease = void (*)(void* config);
  using CfgSetTids = int (*)(void* config, const pid_t* tids, size_t size);
  using CfgSetTarget = void (*)(void* config, int64_t target_ns);
  using CfgSetBool = void (*)(void* config, bool enabled);

 public:
  // What a thread is, for the fallback ranking: the window that draws the frame, a core
  // translation/display thread, a frame-critical vGPU control/queue/lane/surface thread, the
  // host's other threads, and the library's background workers.
  enum class ThreadKind { kWindow, kFrame, kVgpu, kHost, kLibrary };

  struct Thread {
    int32_t tid = 0;
    std::string comm;
  };

  // Includes 30 Hz animation and excludes the idle Home Screen's ~100 ms updates.
  static bool active_interval(int64_t gap_ns) { return gap_ns > 0 && gap_ns <= 50000000; }

  // Accept numbered workers and the unnumbered names proposed in #1802.
  static ThreadKind classify_comm(const char* comm) {
    const auto matches_worker = [comm](const char* prefix, size_t length) {
      return strncmp(comm, prefix, length) == 0 &&
             (comm[length] == '-' || comm[length] == '\n' || comm[length] == '\0');
    };
    if (strncmp(comm, "reims-vgpu.wind", 15) == 0) return ThreadKind::kWindow;
    if (strncmp(comm, "m2v-submit", 10) == 0 || strncmp(comm, "m2v-complete", 12) == 0 ||
        strncmp(comm, "gpu-service", 11) == 0 || strncmp(comm, "display-link", 12) == 0)
      return ThreadKind::kFrame;
    if (strncmp(comm, "rvg-control", 11) == 0 || strncmp(comm, "rvg-refresh", 11) == 0 ||
        strncmp(comm, "rvg-ring0-", 10) == 0 || matches_worker("rvg-queue", 9) ||
        matches_worker("rvg-lane", 8) || matches_worker("rvg-helper", 10) ||
        strncmp(comm, "rvg-surfaces-", 13) == 0)
      return ThreadKind::kVgpu;
    if (strncmp(comm, "reims-vgpu", 10) == 0 || strncmp(comm, "rvg-", 4) == 0)
      return ThreadKind::kLibrary;
    return ThreadKind::kHost;
  }

  // The hint service's functions, this process's threads and clock, and what each of those
  // threads is: the platform's below, a test's where it gives them.
  struct Seams {
    std::vector<int32_t> (*threads)() = nullptr;
    int64_t (*now)() = nullptr;
    int32_t (*self)() = nullptr;
    ThreadKind (*thread_kind)(int32_t tid) = nullptr;
    CreateSession create = nullptr;
    UpdateTarget update_target = nullptr;
    ReportActual report = nullptr;
    CloseSession close = nullptr;
    SetThreads set_threads = nullptr;
    MaxThreads max_threads = nullptr;
    NotifyWorkloadIncrease notify_workload_increase = nullptr;
  };

  // `say` writes a line of the host's log.
  explicit FrameHint(void (*say)(const char* fmt, ...)) : say_(say) { defaults(); }

  ~FrameHint() {
    if (session_ && seams_.close) seams_.close(session_);
    if (work_duration_ && wd_release_) wd_release_(work_duration_);
  }

  // A test's: the service and the process as `seams` gives them, with `manager` its own.
  FrameHint(void (*say)(const char* fmt, ...), const Seams& seams, void* manager)
      : say_(say), seams_(seams), manager_(manager) {
    defaults();
    loaded_ = true;
  }

  // The placement scan has already read every comm. Pass its result to the
  // reporting thread, which owns the session and knows its own priority in it.
  // Queue creation must not wait for an Android hint call.
  void offer_threads(std::vector<Thread> threads) {
    if (threads.empty()) return;
    std::sort(threads.begin(), threads.end(), [](const Thread& a, const Thread& b) { return a.tid < b.tid; });
    std::unique_lock<std::mutex> hold(lock_, std::try_to_lock);
    if (!hold) return;
    pending_at_ = seams_.now();
    pending_.swap(threads);
  }

  // A present against a refresh of `period_ns`: `actual_ns` after the compositor's swap for a
  // frame the window drew (`drawn`), or the elapsed time until the present wait timed out. Both
  // durations reach the hint service (so ADPF reacts to stalls); only confirmed draws enter the
  // logged swap-to-picture statistics. Nothing for a time of none, or one a second or more (a
  // guest that stood still, not a frame).
  void report(int64_t actual_ns, int64_t period_ns, int64_t start_ns = 0, bool drawn = true,
              bool placement_scans = false) {
    if (actual_ns <= 0 || period_ns <= 0 || actual_ns >= kSecondNs) return;
    std::lock_guard<std::mutex> hold(lock_);
    if (!load()) return;
    const int64_t now = seams_.now();
    if (threads_at_ < 0 || now - threads_at_ >= kThreadRefreshNs) {
      // Start with a live scan. After idle, keep reporting on the old session
      // until a new placement scan arrives instead of walking /proc at resume.
      if (!placement_scans || threads_at_ < 0)
        update_threads(now, seams_.threads(), nullptr);
      else if (pending_at_ > threads_at_ && now - pending_at_ <= 500000000) {
        std::vector<int32_t> ids;
        ids.reserve(pending_.size());
        for (const Thread& t : pending_) ids.push_back(t.tid);
        update_threads(now, std::move(ids), pending_.data());
      }
    }
    if (!session_) return;
    const int64_t effective_target = (period_ns * 3) / 4;
    if (effective_target != target_ns_ && seams_.update_target(session_, effective_target) == 0)
      target_ns_ = effective_target;
    int64_t reported_ns = actual_ns;
    // The Home Screen can keep sending small updates at 10 Hz. No single gap
    // reaches the idle threshold there. Request headroom once when the cadence
    // picks up, never for the idle updates themselves. A slow frame that spent
    // most of the interval drawing is still work, so it breaks the idle run.
    const int64_t gap = last_report_at_ < 0 ? 0 : now - last_report_at_;
    const bool active = active_interval(gap);
    const bool resume = gap > kIdleGapNs ||
        (active && sparse_since_ >= 0 && last_report_at_ - sparse_since_ > kIdleGapNs);
    if (gap <= 0 || active || gap > kIdleGapNs || actual_ns > gap / 2)
      sparse_since_ = -1;
    else if (sparse_since_ < 0)
      sparse_since_ = last_report_at_;
    if (resume) {
      reported_ns = std::max(actual_ns, effective_target * 2);
      if (seams_.notify_workload_increase)
        seams_.notify_workload_increase(session_, true, true, "idroid-resume");
    }
    last_report_at_ = now;
    if (work_duration_ && report2_) {
      const int64_t start_ts = start_ns > 0 ? start_ns : std::max<int64_t>(1, now - actual_ns);
      wd_set_start_(work_duration_, start_ts);
      wd_set_total_(work_duration_, reported_ns);
      wd_set_cpu_(work_duration_, reported_ns);
      wd_set_gpu_(work_duration_, reported_ns);
      if (report2_(session_, work_duration_) != 0) seams_.report(session_, reported_ns);
    } else {
      seams_.report(session_, reported_ns);
    }
    note(now, actual_ns, drawn);
  }

 private:
  static constexpr int64_t kSecondNs = 1000000000;
  static constexpr int64_t kThreadRefreshNs = 2 * kSecondNs;
  static constexpr int64_t kIdleGapNs = 250000000;
  static constexpr size_t kTimes = 256;  // the frames of a second the summary's median is of
  // The most ids a session is ever handed (see the header): a vendor field of 128 bytes.
  static constexpr size_t kMaxSessionThreads = 32;

  // What a test leaves out: the platform's own.
  void defaults() {
    if (!seams_.threads) seams_.threads = &FrameHint::process_threads;
    if (!seams_.now) seams_.now = &FrameHint::now_ns;
    if (!seams_.self) seams_.self = &FrameHint::self_tid;
    if (!seams_.thread_kind) seams_.thread_kind = &FrameHint::thread_kind;
  }

  static int64_t now_ns() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * kSecondNs + ts.tv_nsec;
  }

  static int32_t self_tid() { return static_cast<int32_t>(syscall(SYS_gettid)); }

  static bool thread_comm(int32_t tid, char (&comm)[64]) {
    char path[48];
    snprintf(path, sizeof path, "/proc/self/task/%d/comm", tid);
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    const ssize_t n = read(fd, comm, sizeof comm - 1);
    close(fd);
    return n > 0;
  }

  // What `tid` is, from one comm read: `reims-vgpu.wind` draws the window; the translator's
  // submit and completion threads and this host's service and display threads carry the frame;
  // `reims-vgpu.graphics-*` control, refresh, ring0, queue, lane, and surface threads (shortened
  // on Linux to `rvg-*` inside `thread_times.rs`) form their own tier below core frame threads so
  // early TIDs cannot evict them on capped devices; the rest of the library's `rvg-*` /
  // `reims-vgpu*` threads are background workers.
  static ThreadKind thread_kind(int32_t tid) {
    char comm[64] = {};
    if (!thread_comm(tid, comm)) return ThreadKind::kHost;
    return classify_comm(comm);
  }

  // Whether the hint service's functions and manager are here: looked up once.
  bool load() {
    if (loaded_) return manager_ != nullptr;
    loaded_ = true;
    void* lib = dlopen("libandroid.so", RTLD_NOW);
    if (!lib) return false;
    auto get_manager = reinterpret_cast<GetManager>(dlsym(lib, "APerformanceHint_getManager"));
    seams_.create = reinterpret_cast<CreateSession>(dlsym(lib, "APerformanceHint_createSession"));
    seams_.update_target = reinterpret_cast<UpdateTarget>(dlsym(lib, "APerformanceHint_updateTargetWorkDuration"));
    seams_.report = reinterpret_cast<ReportActual>(dlsym(lib, "APerformanceHint_reportActualWorkDuration"));
    seams_.close = reinterpret_cast<CloseSession>(dlsym(lib, "APerformanceHint_closeSession"));
    seams_.set_threads = reinterpret_cast<SetThreads>(dlsym(lib, "APerformanceHint_setThreads"));
    // Introduced in API 36.
    seams_.max_threads =
        reinterpret_cast<MaxThreads>(dlsym(lib, "APerformanceHint_getMaxGraphicsPipelineThreadsCount"));
    seams_.notify_workload_increase = reinterpret_cast<NotifyWorkloadIncrease>(
        dlsym(lib, "APerformanceHint_notifyWorkloadIncrease"));
    // Introduced in API 35: reports GPU work duration alongside CPU/total so vendor GPU DVFS
    // (such as MediaTek GED/FPSGO on Mali) can boost offscreen Vulkan workloads.
    auto r2 = reinterpret_cast<ReportActual2>(dlsym(lib, "APerformanceHint_reportActualWorkDuration2"));
    auto wc = reinterpret_cast<WdCreate>(dlsym(lib, "AWorkDuration_create"));
    auto wr = reinterpret_cast<WdRelease>(dlsym(lib, "AWorkDuration_release"));
    auto ws = reinterpret_cast<WdSetI64>(dlsym(lib, "AWorkDuration_setWorkPeriodStartTimestampNanos"));
    auto wt = reinterpret_cast<WdSetI64>(dlsym(lib, "AWorkDuration_setActualTotalDurationNanos"));
    auto wcpu = reinterpret_cast<WdSetI64>(dlsym(lib, "AWorkDuration_setActualCpuDurationNanos"));
    auto wgpu = reinterpret_cast<WdSetI64>(dlsym(lib, "AWorkDuration_setActualGpuDurationNanos"));
    if (r2 && wc && ws && wt && wcpu && wgpu) {
      work_duration_ = wc();
      if (work_duration_) {
        report2_ = r2;
        wd_release_ = wr;
        wd_set_start_ = ws;
        wd_set_total_ = wt;
        wd_set_cpu_ = wcpu;
        wd_set_gpu_ = wgpu;
        say_("the frame hint: using API 35 reportActualWorkDuration2 (CPU+GPU)");
      }
    }
    // Introduced in API 36: graphics pipeline session config so vendor PowerHAL / GPU DVFS
    // treats offscreen Vulkan host sessions as graphics pipelines.
    auto cuc = reinterpret_cast<CreateUsingConfig>(dlsym(lib, "APerformanceHint_createSessionUsingConfig"));
    auto cc = reinterpret_cast<CfgCreate>(dlsym(lib, "ASessionCreationConfig_create"));
    auto cr = reinterpret_cast<CfgRelease>(dlsym(lib, "ASessionCreationConfig_release"));
    auto ct = reinterpret_cast<CfgSetTids>(dlsym(lib, "ASessionCreationConfig_setTids"));
    auto cd = reinterpret_cast<CfgSetTarget>(dlsym(lib, "ASessionCreationConfig_setTargetWorkDurationNanos"));
    auto cg = reinterpret_cast<CfgSetBool>(dlsym(lib, "ASessionCreationConfig_setGraphicsPipeline"));
    if (cuc && cc && cr && ct && cd && cg) {
      create_using_config_ = cuc;
      cfg_create_ = cc;
      cfg_release_ = cr;
      cfg_set_tids_ = ct;
      cfg_set_target_ = cd;
      cfg_set_gfx_ = cg;
    }
    if (!get_manager || !seams_.create || !seams_.update_target || !seams_.report || !seams_.close) {
      say_("the frame hint: this Android has no performance hints");
      return false;
    }
    manager_ = get_manager();
    if (!manager_) {
      say_("the frame hint: no performance hint manager");
      return false;
    }
    return true;
  }

  // An optional fallback size for a refused session.
  size_t platform_limit() {
    if (!seams_.max_threads || !manager_) return 0;
    const int max = seams_.max_threads(manager_);
    return max > 0 ? static_cast<size_t>(max) : 0;
  }

  // This process's threads, in order.
  static std::vector<int32_t> process_threads() {
    std::vector<int32_t> tids;
    DIR* dir = opendir("/proc/self/task");
    if (!dir) return tids;
    while (dirent* e = readdir(dir))
      if (e->d_name[0] >= '0' && e->d_name[0] <= '9') tids.push_back(atoi(e->d_name));
    closedir(dir);
    std::sort(tids.begin(), tids.end());
    return tids;
  }

  // Rank threads only on fallback: the thread reporting the frame, the window thread that
  // draws it, the core translation/display threads, the frame-critical vGPU threads, the host's
  // other threads, then the library's background workers. Within each group keep current members
  // ahead of new arrivals, so a new thread of a tier can replace a lower tier without displacing a
  // peer.
  std::vector<int32_t> preferred(const Thread* snapshot) const {
    std::vector<int32_t> held_window, fresh_window, held_frame, fresh_frame, held_vgpu,
        fresh_vgpu, held_host, fresh_host, held_library, fresh_library;
    std::vector<int32_t> chosen;
    const int32_t self = seams_.self();
    for (size_t i = 0; i < all_.size(); ++i) {
      const int32_t tid = all_[i];
      if (tid == self) {
        chosen.push_back(tid);
        continue;
      }
      const bool held = std::binary_search(tids_.begin(), tids_.end(), tid);
      std::vector<int32_t>* list = nullptr;
      switch (snapshot ? classify_comm(snapshot[i].comm.c_str()) : seams_.thread_kind(tid)) {
        case ThreadKind::kWindow:
          list = held ? &held_window : &fresh_window;
          break;
        case ThreadKind::kFrame:
          list = held ? &held_frame : &fresh_frame;
          break;
        case ThreadKind::kVgpu:
          list = held ? &held_vgpu : &fresh_vgpu;
          break;
        case ThreadKind::kLibrary:
          list = held ? &held_library : &fresh_library;
          break;
        case ThreadKind::kHost:
          list = held ? &held_host : &fresh_host;
          break;
      }
      list->push_back(tid);
    }
    for (const auto* list : {&held_window, &fresh_window, &held_frame, &fresh_frame, &held_vgpu,
                             &fresh_vgpu, &held_host, &fresh_host, &held_library, &fresh_library})
      chosen.insert(chosen.end(), list->begin(), list->end());
    return chosen;
  }

  // A refused setThreads leaves the previous session in place.
  bool try_threads(const std::vector<int32_t>& want, size_t count) {
    if (session_) {
      if (seams_.set_threads(session_, want.data(), count) != 0) return false;
    } else {
      const int64_t init_target = target_ns_ ? target_ns_ : kSecondNs / 60;
      if (create_using_config_ && !gfx_failed_) {
        void* cfg = cfg_create_();
        if (cfg) {
          const int r1 = cfg_set_tids_(cfg, want.data(), count);
          cfg_set_target_(cfg, init_target);
          cfg_set_gfx_(cfg, true);
          void* out = nullptr;
          const int r4 = (r1 == 0) ? create_using_config_(manager_, cfg, &out) : -1;
          cfg_release_(cfg);
          if (r4 == 0 && out) {
            session_ = out;
            graphics_pipeline_ = true;
            say_("the frame hint: created API 36 graphics pipeline session (%zu threads)", count);
          } else {
            gfx_failed_ = true;
            say_("the frame hint: API 36 graphics pipeline session failed (r1=%d,r4=%d), falling back",
                 r1, r4);
          }
        }
      }
      if (!session_) {
        session_ = seams_.create(manager_, want.data(), count, init_target);
        if (!session_) return false;
      }
    }
    tids_.assign(want.begin(), want.begin() + count);
    std::sort(tids_.begin(), tids_.end());
    refused_ = false;
    if (count < want.size()) say_("the frame hint: the session takes %zu of the %zu threads", count, want.size());
    return true;
  }

  void update_threads(int64_t now, std::vector<int32_t> all, const Thread* snapshot) {
    threads_at_ = now;
    if (all.empty() || all == all_) return;
    all_ = std::move(all);
    if (session_ && all_ == tids_) return;

    size_t n = all_.size();
    std::vector<int32_t> ranked;
    // API 36 graphics-pipeline sessions enforce `getMaxGraphicsPipelineThreadsCount()` (often 5).
    // Prefer the top ranked graphics/frame threads up to that limit so PowerHAL accepts the
    // graphics-pipeline session instead of rejecting 32 threads and falling back to CPU-only.
    const size_t gfx_cap =
        (create_using_config_ && !gfx_failed_) || graphics_pipeline_ ? platform_limit() : 0;
    const size_t limit = gfx_cap > 0 && gfx_cap < kMaxSessionThreads ? gfx_cap : kMaxSessionThreads;
    if (n > limit) {
      ranked = preferred(snapshot);
      n = limit;
      // A short-lived background worker can change the census without
      // changing any of the session members. Avoid a Binder call or API 33 rebuild.
      if (session_ && tids_.size() == n &&
          std::all_of(ranked.begin(), ranked.begin() + n, [this](int32_t id) {
            return std::binary_search(tids_.begin(), tids_.end(), id);
          }))
        return;
    }
    if (session_ && !seams_.set_threads) {
      seams_.close(session_);
      session_ = nullptr;
      graphics_pipeline_ = false;
    }

    if (try_threads(ranked.empty() ? all_ : ranked, n)) return;
    const size_t first = n;  // the largest count actually handed over, for the refusal line
    if (n > 1) {
      if (ranked.empty()) ranked = preferred(snapshot);
      const size_t cap = platform_limit();
      while (n > 1) {
        n = cap && cap < n ? cap : (n + 1) / 2;
        if (try_threads(ranked, n)) return;
      }
    }
    if (!session_) tids_.clear();
    refused(first);
  }

  // The log's one line for a refused session, for as long as none is taken.
  void refused(size_t asked) {
    if (refused_) return;
    refused_ = true;
    say_("the frame hint: the session of %zu threads was refused", asked);
  }

  // Once a second while presents are reported: the confirmed draws' median and longest time from
  // swap to picture, the target, and how many presents timed out without a draw.
  void note(int64_t now, int64_t actual_ns, bool drawn) {
    if (drawn) {
      if (times_.size() < kTimes) times_.push_back(actual_ns);
    } else {
      ++timed_out_;
    }
    if (!since_) since_ = now;
    if (now - since_ < kSecondNs) return;
    const double seconds = (now - since_) / 1e9;
    if (!times_.empty()) {
      std::sort(times_.begin(), times_.end());
      say_("the frame hint: %zu frames in %.2f s took %.1f ms from swap to picture at the median (longest %.1f) "
           "against %.2f ms; %zu threads",
           times_.size(), seconds, times_[times_.size() / 2] / 1e6, times_.back() / 1e6,
           target_ns_ / 1e6, tids_.size());
    } else {
      say_("the frame hint: 0 frames drawn in %.2f s against %.2f ms; %zu threads", seconds,
           target_ns_ / 1e6, tids_.size());
    }
    if (timed_out_)
      say_("the frame hint: %zu presents timed out waiting for the window's draw in %.2f s",
           timed_out_, seconds);
    times_.clear();
    timed_out_ = 0;
    since_ = now;
  }

  void (*say_)(const char* fmt, ...);
  std::mutex lock_;  // all below
  Seams seams_;
  bool loaded_ = false, refused_ = false;
  bool graphics_pipeline_ = false, gfx_failed_ = false;
  void* manager_ = nullptr;
  void* session_ = nullptr;
  void* work_duration_ = nullptr;
  ReportActual2 report2_ = nullptr;
  WdRelease wd_release_ = nullptr;
  WdSetI64 wd_set_start_ = nullptr;
  WdSetI64 wd_set_total_ = nullptr;
  WdSetI64 wd_set_cpu_ = nullptr;
  WdSetI64 wd_set_gpu_ = nullptr;
  CreateUsingConfig create_using_config_ = nullptr;
  CfgCreate cfg_create_ = nullptr;
  CfgRelease cfg_release_ = nullptr;
  CfgSetTids cfg_set_tids_ = nullptr;
  CfgSetTarget cfg_set_target_ = nullptr;
  CfgSetBool cfg_set_gfx_ = nullptr;
  std::vector<int32_t> tids_;  // the session's, sorted
  std::vector<int32_t> all_;   // this process's, as last read
  std::vector<Thread> pending_;
  int64_t pending_at_ = -1;
  int64_t threads_at_ = -1;     // when they were last read
  int64_t last_report_at_ = -1;
  int64_t sparse_since_ = -1;
  int64_t target_ns_ = 0;
  int64_t since_ = 0;
  std::vector<int64_t> times_;
  size_t timed_out_ = 0;
};
