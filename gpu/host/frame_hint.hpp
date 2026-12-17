// SPDX-License-Identifier: GPL-3.0-or-later

// The host's part of each frame, timed against the panel's refresh for Android's performance
// hints (APerformanceHint, API 33..36).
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
// reports each present to it: for a frame the window drew, how long it took from the compositor's
// swap (ikernel's SwapEnd) to the window's picture of it; for a present whose wait timed out, the
// elapsed time until that timeout, which still tells ADPF that the frame stalled. Only confirmed
// draws enter the logged swap-to-picture times. The target is three quarters of the
// refresh period. After an idle gap or a run of sparse updates the first active report requests
// extra headroom (and notifies API 36+ PowerHAL of both CPU and GPU workload increases via
// APerformanceHint_notifyWorkloadIncrease), while the log keeps the measured time.
//
// On Android 15+ (API 35) reportActualWorkDuration2 supplies CPU+GPU durations so vendor GPU
// DVFS (such as MediaTek GED/FPSGO on Mali-G68) boosts offscreen Vulkan workloads; on Android
// 16+ (API 36) createSessionUsingConfig marks the host session as a graphics pipeline.
//
// iOS's own threads carry the frame too (kernel/gpu_link.h's kFrameThread): the compositor's
// render thread, and the main thread of each process iOS spawned as an app. They go in a second
// session with the same target and reports. On devices with a PowerHAL thread cap (e.g. 5
// threads on MediaTek/Samsung), when the full guest set is refused we retain core compositor/
// shell threads (`backboardd`, `SpringBoard`) plus the newest launched app threads up to the cap,
// and notify PowerHAL immediately on app launch so CPU+GPU ramp up before the first app frame.
//
// Never hand over more than 32 ids, however many threads there are (#983).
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
  using PreferredRate = int64_t (*)(void* manager);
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
    // A guest thread's name, false where the thread is gone: one that is gone or now another's
    // leaves the guest's session.
    bool (*guest_comm)(int32_t tid, char (&comm)[64]) = nullptr;
    CreateSession create = nullptr;
    UpdateTarget update_target = nullptr;
    ReportActual report = nullptr;
    CloseSession close = nullptr;
    SetThreads set_threads = nullptr;
    MaxThreads max_threads = nullptr;
    NotifyWorkloadIncrease notify_workload_increase = nullptr;
    PreferredRate preferred_rate = nullptr;  // negative where the power HAL has no sessions
  };

  // `say` writes a line of the host's log.
  explicit FrameHint(void (*say)(const char* fmt, ...)) : say_(say) { defaults(); }

  ~FrameHint() {
    if (session_ && seams_.close) seams_.close(session_);
    if (guest_session_ && seams_.close) seams_.close(guest_session_);
    if (work_duration_ && wd_release_) wd_release_(work_duration_);
  }

  // A test's: the service and the process as `seams` gives them, with `manager` its own.
  FrameHint(void (*say)(const char* fmt, ...), const Seams& seams, void* manager)
      : say_(say), seams_(seams), manager_(manager) {
    defaults();
    loaded_ = true;
  }

  // A present against a refresh of `period_ns`: `actual_ns` after the compositor's swap for a
  // frame the window drew (`drawn`), or the elapsed time until the present wait timed out. Both
  // durations reach the hint service; only confirmed draws are logged as swap-to-picture times.
  // Nothing for a time of none, or one a second or more (a guest that stood still, not a frame).
  void report(int64_t actual_ns, int64_t period_ns, bool drawn = true) {
    if (actual_ns <= 0 || period_ns <= 0 || actual_ns >= kSecondNs) return;
    std::lock_guard<std::mutex> hold(lock_);
    if (unsupported_ || !load()) return;
    const int64_t now = seams_.now();
    const bool rescan = threads_at_ < 0 || now - threads_at_ >= kThreadRefreshNs;
    if (rescan) update_threads(now);
    if (unsupported_) return;
    if (rescan || guests_changed_) update_guests();
    if (!session_ && !guest_session_) return;
    const int64_t effective_target = (period_ns * 3) / 4;
    if (session_ && effective_target != target_ns_ && seams_.update_target(session_, effective_target) == 0)
      target_ns_ = effective_target;
    if (guest_session_ && effective_target != guest_target_ns_ &&
        seams_.update_target(guest_session_, effective_target) == 0)
      guest_target_ns_ = effective_target;
    int64_t reported_ns = actual_ns;
    // Detect both full idle gaps (> 250 ms) and transitions from sparse ~10 Hz Home Screen
    // updates into active >= 20 Hz animation/touch/app-launch cadence.
    const int64_t gap = last_report_at_ < 0 ? 0 : now - last_report_at_;
    const bool active = active_interval(gap);
    const bool resume = gap > kIdleGapNs ||
        (active && sparse_since_ >= 0 && last_report_at_ - sparse_since_ > kIdleGapNs);
    if (gap <= 0 || active || gap > kIdleGapNs || actual_ns > gap / 2)
      sparse_since_ = -1;
    else if (sparse_since_ < 0)
      sparse_since_ = last_report_at_;
    if (resume) reported_ns = std::max(actual_ns, effective_target * 2);
    last_report_at_ = now;
    const int64_t start_ts = std::max<int64_t>(1, now - actual_ns);
    for (void* session : {session_, guest_session_}) {
      if (!session) continue;
      if (resume && seams_.notify_workload_increase)
        seams_.notify_workload_increase(session, true, true, "idroid-resume");
      report_duration(session, start_ts, reported_ns);
    }
    note(now, actual_ns, drawn);
  }

  // A thread of iOS's that carries the frame (kFrameThread): if sessions are already live,
  // add it immediately and notify PowerHAL of an app-launch CPU+GPU workload increase so the
  // launching app's main thread and Mali GPU boost before its first frame.
  void add_guest(int32_t tid) {
    char comm[64] = {};
    std::lock_guard<std::mutex> hold(lock_);
    if (!seams_.guest_comm(tid, comm)) return;
    for (auto it = guests_.begin(); it != guests_.end(); ++it) {
      if (it->tid != tid) continue;
      guests_.erase(it);
      break;
    }
    guests_.push_back({tid, comm});
    if (guests_.size() > kMaxSessionThreads) guests_.erase(guests_.begin());
    guests_changed_ = true;
    if (!unsupported_ && manager_ && (session_ || guest_session_)) {
      update_guests();
      const int64_t now = seams_.now();
      if (seams_.notify_workload_increase &&
          (last_launch_boost_at_ < 0 || now - last_launch_boost_at_ >= kIdleGapNs)) {
        last_launch_boost_at_ = now;
        if (session_) seams_.notify_workload_increase(session_, true, true, "idroid-app-launch");
        if (guest_session_)
          seams_.notify_workload_increase(guest_session_, true, true, "idroid-app-launch");
      }
    }
  }

 private:
  struct Guest {
    int32_t tid;
    std::string comm;  // as named: another name is another thread
  };
  static constexpr int64_t kSecondNs = 1000000000;
  static constexpr int64_t kThreadRefreshNs = 2 * kSecondNs;
  static constexpr int64_t kIdleGapNs = 250000000;
  static constexpr size_t kTimes = 256;  // the frames of a second the summary's median is of
  // The most ids a session is ever handed (see the header): a vendor field of 128 bytes.
  static constexpr size_t kMaxSessionThreads = 32;

  void report_duration(void* session, int64_t start_ts, int64_t reported_ns) {
    if (work_duration_ && report2_) {
      wd_set_start_(work_duration_, start_ts);
      wd_set_total_(work_duration_, reported_ns);
      wd_set_cpu_(work_duration_, reported_ns);
      wd_set_gpu_(work_duration_, reported_ns);
      if (report2_(session, work_duration_) == 0) return;
    }
    seams_.report(session, reported_ns);
  }

  // What a test leaves out: the platform's own.
  void defaults() {
    if (!seams_.threads) seams_.threads = &FrameHint::process_threads;
    if (!seams_.now) seams_.now = &FrameHint::now_ns;
    if (!seams_.self) seams_.self = &FrameHint::self_tid;
    if (!seams_.thread_kind) seams_.thread_kind = &FrameHint::thread_kind;
    if (!seams_.guest_comm) seams_.guest_comm = &FrameHint::any_thread_comm;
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

  // Any thread's name, by its id alone.
  static bool any_thread_comm(int32_t tid, char (&comm)[64]) {
    char path[48];
    snprintf(path, sizeof path, "/proc/%d/comm", tid);
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    const ssize_t n = read(fd, comm, sizeof comm - 1);
    close(fd);
    return n > 0;
  }

  static ThreadKind thread_kind(int32_t tid) {
    char comm[64] = {};
    if (!thread_comm(tid, comm)) return ThreadKind::kHost;
    return classify_comm(comm);
  }

  // Whether `comm` belongs to iOS's core compositor or Home shell, which should stay pinned in
  // the guest ADPF session even under a tight PowerHAL thread cap (e.g. 5 threads).
  static bool is_core_guest_comm(const std::string& comm) {
    return comm.rfind("backboardd", 0) == 0 || comm.rfind("SpringBoard", 0) == 0 ||
           comm.rfind("WindowServer", 0) == 0;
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
    seams_.preferred_rate =
        reinterpret_cast<PreferredRate>(dlsym(lib, "APerformanceHint_getPreferredUpdateRateNanos"));
    // Introduced in API 36.
    seams_.max_threads =
        reinterpret_cast<MaxThreads>(dlsym(lib, "APerformanceHint_getMaxGraphicsPipelineThreadsCount"));
    seams_.notify_workload_increase = reinterpret_cast<NotifyWorkloadIncrease>(
        dlsym(lib, "APerformanceHint_notifyWorkloadIncrease"));
    // Introduced in API 35: reports GPU work duration alongside CPU/total so vendor GPU DVFS
    // (such as MediaTek GED/FPSGO on Mali-G68) boosts offscreen Vulkan workloads.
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
  std::vector<int32_t> preferred() const {
    std::vector<int32_t> held_window, fresh_window, held_frame, fresh_frame, held_vgpu,
        fresh_vgpu, held_host, fresh_host, held_library, fresh_library;
    std::vector<int32_t> chosen;
    const int32_t self = seams_.self();
    for (int32_t tid : all_) {
      if (tid == self) {
        chosen.push_back(tid);
        continue;
      }
      const bool held = std::binary_search(tids_.begin(), tids_.end(), tid);
      std::vector<int32_t>* list = nullptr;
      switch (seams_.thread_kind(tid)) {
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

  void update_threads(int64_t now) {
    threads_at_ = now;
    auto all = seams_.threads();
    if (all.empty() || all == all_) return;
    all_ = std::move(all);
    if (session_ && all_ == tids_) return;

    size_t n = all_.size();
    std::vector<int32_t> ranked;
    // API 36 graphics-pipeline sessions enforce platform_limit() (e.g. 5 threads on MediaTek).
    const size_t gfx_cap =
        (create_using_config_ && !gfx_failed_) || graphics_pipeline_ ? platform_limit() : 0;
    const size_t limit = gfx_cap > 0 && gfx_cap < kMaxSessionThreads ? gfx_cap : kMaxSessionThreads;
    if (n > limit) {
      ranked = preferred();
      n = limit;
      // Avoid a Binder call or session rebuild when a transient background worker changed the
      // census without changing any of the top-ranked graphics-pipeline session members.
      if (graphics_pipeline_ && session_ && tids_.size() == n &&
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
      if (ranked.empty()) ranked = preferred();
      const size_t cap = platform_limit();
      while (n > 1) {
        n = cap && cap < n ? cap : (n + 1) / 2;
        if (try_threads(ranked, n)) return;
      }
    }
    if (!session_) tids_.clear();
    if (!session_ && hal_unsupported()) return;
    refused(first);
  }

  // Whether the refusal is the service's for every session (its HAL has none): then say so
  // once, and the frame hint is over for this process.
  bool hal_unsupported() {
    if (!seams_.preferred_rate || !manager_) return false;
    const int64_t rate = seams_.preferred_rate(manager_);
    if (rate >= 0) return false;
    unsupported_ = true;
    tids_.clear();
    say_("the frame hint: the power HAL has no hint sessions (preferred rate %lld); none is asked for again",
         static_cast<long long>(rate));
    return true;
  }

  // Choose `count` guest threads when capped: keep core compositor/shell threads (`backboardd`,
  // `SpringBoard`) first, then the most recently launched app threads so newly opened apps get
  // ADPF boost instead of being evicted by older background apps.
  std::vector<int32_t> select_guests(const std::vector<Guest>& live, size_t count) const {
    if (count >= live.size()) {
      std::vector<int32_t> all;
      all.reserve(live.size());
      for (const Guest& g : live) all.push_back(g.tid);
      return all;
    }
    std::vector<int32_t> chosen;
    chosen.reserve(count);
    // Keep core compositor/shell threads first (newest if multiple exist), up to count.
    for (auto it = live.rbegin(); it != live.rend() && chosen.size() < count; ++it) {
      if (is_core_guest_comm(it->comm)) chosen.push_back(it->tid);
    }
    // Fill remaining slots with the newest non-core app threads.
    for (auto it = live.rbegin(); it != live.rend() && chosen.size() < count; ++it) {
      if (!is_core_guest_comm(it->comm)) chosen.push_back(it->tid);
    }
    return chosen;
  }

  bool try_guest_set(std::vector<int32_t> take) {
    std::sort(take.begin(), take.end());
    if (take == guest_tids_) {
      guest_refused_ = false;
      return true;
    }
    if (guest_session_ && seams_.set_threads) {
      if (seams_.set_threads(guest_session_, take.data(), take.size()) != 0) return false;
      guest_tids_ = std::move(take);
      guest_refused_ = false;
      say_("the frame hint: a session of iOS's %zu threads", guest_tids_.size());
      return true;
    }
    return false;
  }

  // The guest's session over the threads iOS named that still stand (add_guest): one whose name
  // changed is gone, its id perhaps another thread's. When the full set is refused (e.g. a
  // PowerHAL cap of 5 threads), fall back to platform_limit() then halve down to one while
  // keeping core compositor/shell threads and the newest launched apps in the session.
  void update_guests() {
    guests_changed_ = false;
    std::vector<Guest> live;
    for (auto it = guests_.begin(); it != guests_.end();) {
      char comm[64] = {};
      if (!seams_.guest_comm(it->tid, comm) || it->comm != comm) {
        it = guests_.erase(it);
        continue;
      }
      live.push_back(*it);
      ++it;
    }
    if (live.empty()) {
      if (guest_session_) seams_.close(guest_session_);
      guest_session_ = nullptr;
      guest_tids_.clear();
      return;
    }
    const size_t cap = platform_limit();
    // Respect platform_limit() proactively (e.g. 5 threads on MediaTek/Samsung) even when a
    // non-graphics createSession would accept 20-30 threads: boosting dozens of idle background
    // guest threads crowds scarce P-cores (2x A78 on MT6877) and causes setThreads Binder churn
    // whenever background apps come and go, while keeping core compositor/shell threads plus the
    // newest foreground apps preserves instant app-launch boosts.
    const size_t limit = cap > 0 && cap < kMaxSessionThreads ? cap : kMaxSessionThreads;
    const size_t initial = std::min(live.size(), limit);
    if (guest_session_ && seams_.set_threads) {
      size_t n = initial;
      if (try_guest_set(select_guests(live, n))) return;
      while (n > 1) {
        n = cap && cap < n ? cap : (n + 1) / 2;
        if (try_guest_set(select_guests(live, n))) return;
      }
      if (!guest_refused_) say_("the frame hint: iOS's %zu threads were refused", live.size());
      guest_refused_ = true;
      return;
    }
    if (guest_session_) {
      seams_.close(guest_session_);
      guest_session_ = nullptr;
      guest_tids_.clear();
    }
    const int64_t target = guest_target_ns_ ? guest_target_ns_ : target_ns_ ? target_ns_ : kSecondNs / 60;
    for (size_t n = initial; n > 0; ) {
      std::vector<int32_t> take = select_guests(live, n);
      guest_session_ = seams_.create(manager_, take.data(), take.size(), target);
      if (guest_session_) {
        std::sort(take.begin(), take.end());
        guest_tids_ = std::move(take);
        guest_target_ns_ = target;
        guest_refused_ = false;
        say_("the frame hint: a session of iOS's %zu threads", guest_tids_.size());
        return;
      }
      if (n == 1) break;
      n = cap && cap < n ? cap : (n + 1) / 2;
    }
    if (!guest_refused_) say_("the frame hint: iOS's %zu threads were refused", live.size());
    guest_refused_ = true;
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
           target_ns_ / 1e6, tids_.size() + guest_tids_.size());
    } else {
      say_("the frame hint: 0 frames drawn in %.2f s against %.2f ms; %zu threads", seconds,
           target_ns_ / 1e6, tids_.size() + guest_tids_.size());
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
  bool unsupported_ = false;  // the power HAL has no hint sessions: nothing more is tried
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
  bool graphics_pipeline_ = false;
  bool gfx_failed_ = false;
  std::vector<int32_t> tids_;  // the session's, sorted
  std::vector<Guest> guests_;        // iOS's threads that carry the frame, oldest named first
  bool guests_changed_ = false;      // named since the guest's session was last brought up to date
  void* guest_session_ = nullptr;    // the session over them
  std::vector<int32_t> guest_tids_;  // its threads, sorted
  int64_t guest_target_ns_ = 0;
  bool guest_refused_ = false;
  std::vector<int32_t> all_;   // this process's, as last read
  int64_t threads_at_ = -1;     // when they were last read
  int64_t last_report_at_ = -1;
  int64_t last_launch_boost_at_ = -1;
  int64_t sparse_since_ = -1;
  int64_t target_ns_ = 0;
  int64_t since_ = 0;
  std::vector<int64_t> times_;
  size_t timed_out_ = 0;
};
