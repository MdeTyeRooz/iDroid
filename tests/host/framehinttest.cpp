// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the frame hint's timing, thread selection and fallback on service refusal.
//   scripts/test-host.sh
#include <pthread.h>

#include <cstdarg>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

#include "../../gpu/host/frame_hint.hpp"

static int failures;

static void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

namespace {

// What the test's hint service is: its cap, the sessions it takes, and this process's threads.
struct Fake {
  std::vector<int32_t> threads;
  std::vector<int32_t> workers;  // the library's background threads among them
  std::vector<int32_t> window;   // the library's window thread among them
  std::vector<int32_t> frame;    // the core translation/display threads among them
  std::vector<int32_t> vgpu;     // the frame-critical vGPU control/queue/lane/surface threads
  int32_t self = 0;
  int64_t now = 0;
  int cap = 0;                                        // 0: no advertised limit
  int64_t rate = 16666666;                            // the preferred update rate (-1: no HAL)
  size_t refuse_above = static_cast<size_t>(-1);      // sessions over more threads are refused
  int creates = 0, sets = 0, closes = 0, scans = 0;
  std::vector<int64_t> targets, reports;
  struct WorkloadIncrease {
    bool cpu;
    bool gpu;
    std::string name;
  };
  std::vector<WorkloadIncrease> workload_increases;
  std::vector<size_t> asked;                        // each session's threads, as asked for
  std::vector<std::vector<int32_t>> made;           // each create attempt
  std::vector<std::vector<int32_t>> set_to;         // each setThreads'
  std::vector<std::string> log;
  std::map<int32_t, std::string> guests;  // iOS's threads that stand, by id, with their names
};

Fake* g;

std::vector<int32_t> seam_threads() { ++g->scans; return g->threads; }
int64_t seam_now() { return g->now; }
int32_t seam_self() { return g->self; }
FrameHint::ThreadKind seam_thread_kind(int32_t tid) {
  for (int32_t window : g->window)
    if (window == tid) return FrameHint::ThreadKind::kWindow;
  for (int32_t frame : g->frame)
    if (frame == tid) return FrameHint::ThreadKind::kFrame;
  for (int32_t vgpu : g->vgpu)
    if (vgpu == tid) return FrameHint::ThreadKind::kVgpu;
  for (int32_t worker : g->workers)
    if (worker == tid) return FrameHint::ThreadKind::kLibrary;
  return FrameHint::ThreadKind::kHost;
}
bool seam_guest_comm(int32_t tid, char (&comm)[64]) {
  auto it = g->guests.find(tid);
  if (it == g->guests.end()) return false;
  snprintf(comm, sizeof comm, "%s\n", it->second.c_str());
  return true;
}
void* seam_create(void*, const int32_t* tids, size_t size, int64_t) {
  ++g->creates;
  g->asked.push_back(size);
  g->made.emplace_back(tids, tids + size);
  return size > g->refuse_above ? nullptr : static_cast<void*>(g);
}
int seam_update_target(void*, int64_t target) { g->targets.push_back(target); return 0; }
int seam_report(void*, int64_t actual) { g->reports.push_back(actual); return 0; }
void seam_close(void*) { ++g->closes; }
int seam_set_threads(void*, const pid_t* tids, size_t size) {
  ++g->sets;
  g->set_to.emplace_back(tids, tids + size);
  return size > g->refuse_above ? -1 : 0;
}
int seam_max_threads(void*) { return g->cap; }
int seam_notify_workload_increase(void*, bool cpu, bool gpu, const char* name) {
  g->workload_increases.push_back({cpu, gpu, name ? name : ""});
  return 0;
}
int64_t seam_preferred_rate(void*) { return g->rate; }

void seam_say(const char* fmt, ...) {
  char line[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  g->log.push_back(line);
}

FrameHint::Seams test_seams() {
  FrameHint::Seams seams;
  seams.threads = seam_threads;
  seams.now = seam_now;
  seams.self = seam_self;
  seams.thread_kind = seam_thread_kind;
  seams.guest_comm = seam_guest_comm;
  seams.create = seam_create;
  seams.update_target = seam_update_target;
  seams.report = seam_report;
  seams.close = seam_close;
  seams.set_threads = seam_set_threads;
  seams.max_threads = seam_max_threads;
  seams.notify_workload_increase = seam_notify_workload_increase;
  seams.preferred_rate = seam_preferred_rate;
  return seams;
}

size_t logged(const char* text) {
  size_t n = 0;
  for (const std::string& line : g->log)
    if (line.find(text) != std::string::npos) ++n;
  return n;
}

// A second of a frame stream: a 5 ms frame against 120 Hz's target.
void second(FrameHint& hint) {
  g->now += 1000000000;
  hint.report(5000000, 8333333);
}

void test_frame_policy() {
  Fake fake;
  g = &fake;
  fake.threads = {101, 102, 103};
  fake.cap = 1;
  FrameHint hint(seam_say, test_seams(), &fake);
  hint.report(5000000, 8000000);
  check(fake.asked == std::vector<size_t>({3}), "ordinary session takes all threads despite a smaller graphics cap");
  fake.now = 250000000;
  hint.report(4000000, 8000000);
  fake.now += 250000001;
  hint.report(3000000, 8000000);
  fake.now += 10000000;
  hint.report(3000000, 16000000);
  check(fake.targets == std::vector<int64_t>({6000000, 12000000}), "target follows 75% of the frame period");
  check(fake.reports == std::vector<int64_t>({5000000, 4000000, 12000000, 3000000}),
        "only the first frame after more than 250 ms idle gets a boost");
  fake.now = 1999999999;
  hint.report(5000000, 16000000);
  check(fake.scans == 1 && logged("longest 5.0") == 1, "scan immediately and log measured frame times");
  fake.now++;
  hint.report(5000000, 16000000);
  check(fake.scans == 2 && fake.sets == 0, "refresh at two seconds with no change to the session");
}

void test_cap_after_refusal() {
  Fake fake;
  g = &fake;
  fake.self = 130;
  fake.cap = 5;
  fake.refuse_above = 5;
  for (int32_t tid = 101; tid <= 146; ++tid) fake.threads.push_back(tid);
  FrameHint hint(seam_say, test_seams(), &fake);
  second(hint);
  check(fake.asked == std::vector<size_t>({32, 5}),
        "try the advertised five after 32 of the 46 were refused");
  check(fake.made.size() == 2 && fake.made[1].size() == 5 && fake.made[1][0] == 130,
        "and takes the thread reporting the frame first");
  check(logged("refused") == 0, "no final refusal");
}

void test_thread_cap() {
  Fake fake;
  g = &fake;
  fake.self = 130;
  for (int32_t tid = 101; tid <= 145; ++tid) fake.threads.push_back(tid);  // 45 threads, none refused
  FrameHint hint(seam_say, test_seams(), &fake);
  second(hint);
  check(fake.asked == std::vector<size_t>({32}), "never more than 32 ids are handed over");
  check(fake.made[0].size() == 32 && fake.made[0][0] == 130 && fake.made[0].back() == 132,
        "over the cap, the preferred threads truncated: the reporter's first, then the host's in order");
  check(logged("takes 32 of the 45 threads") == 1, "one line for the truncated session");
  for (int32_t tid = 146; tid <= 150; ++tid) fake.threads.push_back(tid);
  second(hint);
  second(hint);
  check(fake.sets == 1 && fake.set_to[0].size() == 32,
        "a grown set is still capped at 32 through setThreads");
}

void test_refused_then_smaller() {
  Fake fake;
  g = &fake;
  fake.refuse_above = 5;
  for (int32_t tid = 101; tid <= 110; ++tid) fake.threads.push_back(tid);
  auto seams = test_seams();
  seams.max_threads = nullptr;
  FrameHint hint(seam_say, seams, &fake);
  second(hint);
  check(fake.asked == std::vector<size_t>({10, 5}), "10 threads were refused and 5 taken");
  check(fake.made.size() == 2 && fake.made[1] == std::vector<int32_t>({101, 102, 103, 104, 105}),
        "the session's 5 are the first of the set");
  check(logged("was refused") == 0, "a refusal that was recovered from is not a line of its own");
  check(logged("takes 5 of the 10 threads") == 1, "one line for the session that was taken");
}

void test_no_retry_while_threads_stand() {
  Fake fake;
  g = &fake;
  fake.refuse_above = 5;
  for (int32_t tid = 101; tid <= 110; ++tid) fake.threads.push_back(tid);
  FrameHint hint(seam_say, test_seams(), &fake);
  second(hint);
  const int creates = fake.creates;
  for (int i = 0; i < 20; ++i) second(hint);
  check(fake.creates == creates && fake.sets == 0, "the session is not asked for again");
  check(logged("takes 5 of the 10 threads") == 1, "and no line is written again");
}

void test_all_refused_is_not_retried() {
  Fake fake;
  g = &fake;
  fake.refuse_above = 0;
  for (int32_t tid = 101; tid <= 110; ++tid) fake.threads.push_back(tid);
  FrameHint hint(seam_say, test_seams(), &fake);
  second(hint);
  check(fake.asked == std::vector<size_t>({10, 5, 3, 2, 1}), "down to one thread, then nothing");
  for (int i = 0; i < 20; ++i) second(hint);
  check(fake.creates == 5, "no session is asked for again while the threads stand");
  check(logged("was refused") == 1, "one refusal line");
  fake.threads.push_back(111);
  second(hint);
  check(fake.scans == 11 && fake.creates == 5, "a refusal also respects the two-second scan interval");
  second(hint);
  check(fake.creates == 10 && fake.asked.size() == 10 && fake.asked[5] == 11,
        "a changed set asks once more, from its size down");
  check(logged("was refused") == 1, "still one refusal line");
}

// A Galaxy S21 Ultra's service: no HAL, every session refused.
void test_no_hal_is_not_retried() {
  Fake fake;
  g = &fake;
  fake.rate = -1;
  fake.refuse_above = 0;
  for (int32_t tid = 101; tid <= 140; ++tid) fake.threads.push_back(tid);
  FrameHint hint(seam_say, test_seams(), &fake);
  second(hint);
  check(fake.asked == std::vector<size_t>({32, 16, 8, 4, 2, 1}), "without a HAL, down to one thread once");
  check(logged("has no hint sessions") == 1 && logged("was refused") == 0, "one line naming the HAL");
  fake.threads.push_back(141);
  for (int i = 0; i < 10; ++i) second(hint);
  check(fake.creates == 6 && fake.scans == 1 && fake.reports.empty(),
        "and nothing more: no scan, no session, no report, even when the threads change");
}

// A negative rate alone does not stop a service that takes the session.
void test_no_rate_but_session_taken() {
  Fake fake;
  g = &fake;
  fake.rate = -1;
  fake.refuse_above = 5;
  for (int32_t tid = 101; tid <= 110; ++tid) fake.threads.push_back(tid);
  auto seams = test_seams();
  seams.max_threads = nullptr;
  FrameHint hint(seam_say, seams, &fake);
  second(hint);
  check(fake.asked == std::vector<size_t>({10, 5}) && fake.reports.size() == 1,
        "a negative rate still halves a refusal, and the smaller session is used");
  check(logged("has no hint sessions") == 0, "with no line naming the HAL");
  Fake taken;
  g = &taken;
  taken.rate = -1;
  for (int32_t tid = 101; tid <= 103; ++tid) taken.threads.push_back(tid);
  FrameHint other(seam_say, test_seams(), &taken);
  second(other);
  check(taken.creates == 1 && taken.reports.size() == 1 && logged("has no hint sessions") == 0,
        "a session taken despite a negative rate is used as usual");
}

void test_growth_after_a_session() {
  Fake fake;
  g = &fake;
  fake.cap = 5;
  fake.refuse_above = 5;
  fake.workers = {201, 202, 203, 301};
  fake.threads = {101, 102, 103, 201, 202, 203, 301};
  FrameHint hint(seam_say, test_seams(), &fake);
  second(hint);
  check(fake.made.size() == 2 && fake.made[1] == std::vector<int32_t>({101, 102, 103, 201, 202}),
        "the host's threads come before the library's workers");
  fake.threads = {101, 102, 103, 104, 105, 201, 202, 203, 301};
  second(hint);
  second(hint);
  check(fake.creates == 2 && fake.closes == 0, "the session is changed in place");
  check(fake.sets == 2 && fake.set_to[0] == fake.threads &&
        fake.set_to[1] == std::vector<int32_t>({101, 102, 103, 104, 105}),
        "and takes the new threads ahead of the workers");
  fake.refuse_above = 10;
  fake.threads.push_back(302);
  second(hint);
  second(hint);
  check(fake.sets == 3 && fake.set_to.back() == fake.threads, "a changed set can grow past the old fallback");
}

void test_recreate_without_set_threads() {
  Fake fake;
  g = &fake;
  fake.threads = {101, 102, 103, 104, 105, 106};
  fake.cap = 4;
  fake.refuse_above = 2;
  auto seams = test_seams();
  seams.set_threads = nullptr;
  FrameHint hint(seam_say, seams, &fake);
  second(hint);
  check(fake.asked == std::vector<size_t>({6, 4, 2}), "keep shrinking if the advertised count also fails");
  fake.threads.push_back(107);
  fake.refuse_above = 7;
  second(hint);
  second(hint);
  check(fake.closes == 1 && fake.sets == 0 && fake.made.back() == fake.threads,
        "without setThreads, recreate with the new full set");
}

void test_frame_threads_prioritized() {
  Fake fake;
  g = &fake;
  fake.self = 950;
  fake.cap = 5;
  fake.refuse_above = 5;
  fake.workers = {901, 902, 903, 904};  // the library's background (compile) threads
  fake.window = {915};                  // reims-vgpu.wind, last in TID order
  fake.frame = {911, 912, 913, 914};    // m2v-submit, m2v-complete, gpu-service, display-link
  fake.vgpu = {50, 51, 52};             // early-TID rvg-control, rvg-queue-, rvg-lane- threads
  fake.threads = {50, 51, 52, 950, 901, 911, 101, 902, 912, 102, 903, 913, 103, 904, 914, 104, 105, 915, 106};
  FrameHint hint(seam_say, test_seams(), &fake);
  second(hint);
  check(fake.asked == std::vector<size_t>({19, 5}), "a capped hint session falls back to five threads");
  check(fake.made.size() == 2 &&
            fake.made[1] == std::vector<int32_t>({950, 915, 911, 912, 913}),
        "the window thread is taken ahead of core frame threads, and early vGPU threads do not displace kFrame");
}

void test_vgpu_threads_above_host_and_workers() {
  Fake fake;
  g = &fake;
  fake.self = 950;
  fake.cap = 6;
  fake.refuse_above = 6;
  fake.workers = {901, 902};
  fake.window = {915};
  fake.frame = {911, 912};
  fake.vgpu = {801, 802, 803};
  fake.threads = {101, 102, 801, 802, 803, 901, 902, 911, 912, 915, 950};
  FrameHint hint(seam_say, test_seams(), &fake);
  second(hint);
  check(fake.made.size() == 2 &&
            fake.made[1] == std::vector<int32_t>({950, 915, 911, 912, 801, 802}),
        "kVgpu threads sit below kFrame and ahead of host and background library threads");
}

void test_workload_increase_on_idle_resume() {
  Fake fake;
  g = &fake;
  fake.threads = {101, 102};
  FrameHint hint(seam_say, test_seams(), &fake);
  hint.report(4000000, 8000000);
  fake.now += 250000000;
  hint.report(4000000, 8000000);
  check(fake.workload_increases.empty(), "no workload increase notification at or under idle gap threshold");
  fake.now += 250000001;
  hint.report(3000000, 8000000);
  check(fake.workload_increases.size() == 1 && fake.workload_increases[0].cpu &&
            fake.workload_increases[0].gpu,
        "idle resume notifies CPU and GPU workload increase");
  fake.now += 10000000;
  hint.report(3000000, 8000000);
  check(fake.workload_increases.size() == 1, "active follow-up frames do not repeat workload increase");

  Fake legacy;
  g = &legacy;
  legacy.threads = {101, 102};
  auto seams = test_seams();
  seams.notify_workload_increase = nullptr;
  FrameHint legacy_hint(seam_say, seams, &legacy);
  legacy_hint.report(4000000, 8000000);
  legacy.now += 250000001;
  legacy_hint.report(3000000, 8000000);
  check(legacy.reports == std::vector<int64_t>({4000000, 12000000}),
        "without API 36 workload increase, idle resume still keeps boosted duration fallback");
}

// Exercise the real /proc name reader. An ordinary host thread precedes the
// decoder helper in the list, but only one slot is left after the reporting thread.
void test_decoder_name() {
  Fake fake;
  g = &fake;
  const auto decoder = static_cast<int32_t>(syscall(SYS_gettid));
  fake.self = 10000001;
  fake.threads = {fake.self, 10000002, decoder};
  fake.refuse_above = 2;
  auto seams = test_seams();
  seams.thread_kind = nullptr;
  FrameHint hint(seam_say, seams, &fake);
  char saved[16] = {};
  pthread_getname_np(pthread_self(), saved, sizeof saved);
  pthread_setname_np(pthread_self(), "rvg-helper");
  second(hint);
  pthread_setname_np(pthread_self(), saved);
  check(fake.made.size() == 2 && fake.made.back() == std::vector<int32_t>({fake.self, decoder}),
        "a command buffer decoder helper precedes ordinary host threads");
}

void test_timeout_samples() {
  Fake fake;
  g = &fake;
  fake.threads = {101, 102};
  fake.now = 5000000000;
  FrameHint hint(seam_say, test_seams(), &fake);
  hint.report(5000000, 8000000);
  fake.now += 50000000;
  hint.report(50000000, 8000000, false);
  check(fake.reports == std::vector<int64_t>({5000000, 50000000}),
        "a timed-out present still reports its elapsed time to the hint service");
  fake.now += 950000000;
  hint.report(6000000, 8000000);
  check(logged("2 frames in") == 1 && logged("longest 6.0") == 1 && logged("longest 50.0") == 0,
        "only confirmed draws enter swap-to-picture median and longest times");
  check(logged("1 presents timed out") == 1,
        "timed-out presents are counted separately");

  Fake only_timeouts;
  g = &only_timeouts;
  only_timeouts.threads = {101};
  only_timeouts.now = 1000000000;
  FrameHint timeout_hint(seam_say, test_seams(), &only_timeouts);
  timeout_hint.report(50000000, 8000000, false);
  only_timeouts.now += 1000000000;
  timeout_hint.report(50000000, 8000000, false);
  check(only_timeouts.reports.size() == 2 && logged("0 frames drawn") == 1 &&
            logged("2 presents timed out") == 1,
        "a second of only timeouts logs them without a swap-to-picture sample");
}

void test_guest_session() {
  Fake fake;
  g = &fake;
  fake.threads = {101, 102};
  fake.guests = {{500, "SpringBoard"}, {501, "backboardd"}};
  FrameHint hint(seam_say, test_seams(), &fake);
  hint.add_guest(500);
  hint.add_guest(501);
  hint.add_guest(777);  // no such thread
  hint.report(5000000, 8000000);
  check(fake.made.size() == 2 && fake.made[0] == std::vector<int32_t>({101, 102}) &&
            fake.made[1] == std::vector<int32_t>({500, 501}),
        "iOS's threads get a session of their own beside the host's");
  check(fake.reports == std::vector<int64_t>({5000000, 5000000}), "each frame is reported to both sessions");
  check(fake.targets == std::vector<int64_t>({6000000, 6000000}), "both sessions take the frame's target");

  fake.guests.erase(500);
  fake.now += 1000000000;
  hint.report(5000000, 8000000);
  check(fake.sets == 0, "a guest thread's end waits for the two-second scan");
  fake.now += 1000000000;
  hint.report(5000000, 8000000);
  check(fake.set_to.size() == 1 && fake.set_to[0] == std::vector<int32_t>({501}),
        "a guest thread that ended leaves the session");

  fake.guests[501] = "SpringBoard";  // the id is another thread's now
  fake.guests[502] = "MobileSafari";
  hint.add_guest(502);
  fake.now += 10000000;
  hint.report(5000000, 8000000);
  check(fake.set_to.size() == 2 && fake.set_to[1] == std::vector<int32_t>({502}),
        "a newly named thread joins at once, a renamed id leaves");

  fake.guests.clear();
  fake.now += 2000000000;
  hint.report(5000000, 8000000);
  check(fake.closes == 1, "with none of iOS's threads left, its session closes");
}

void test_guest_resume_and_refusal() {
  Fake fake;
  g = &fake;
  fake.threads = {101};
  fake.guests = {{500, "a"}, {501, "b"}, {502, "c"}, {503, "d"}};
  fake.refuse_above = 1;
  FrameHint hint(seam_say, test_seams(), &fake);
  for (int32_t tid : {500, 501, 502, 503}) hint.add_guest(tid);
  hint.report(5000000, 8000000);
  check(fake.made.size() == 4 && fake.made[3] == std::vector<int32_t>({503}),
        "a refused guest session is tried with the latest named half, down to one");
  fake.now += 300000000;
  hint.report(5000000, 8000000);
  check(fake.workload_increases.size() == 2, "idle resume notifies both sessions");
}

}  // namespace

// A HAL with no sessions is asked for none over iOS's threads either.
void test_no_hal_no_guest_session() {
  Fake fake;
  g = &fake;
  fake.rate = -1;
  fake.refuse_above = 0;
  fake.threads = {101};
  fake.guests = {{500, "SpringBoard"}};
  FrameHint hint(seam_say, test_seams(), &fake);
  hint.add_guest(500);
  second(hint);
  second(hint);
  check(fake.asked == std::vector<size_t>({1}) && logged("iOS's") == 0,
        "without a HAL, no session of iOS's threads is asked for");
}

void test_guest_capped_evicts_oldest_apps_and_boosts_launch() {
  Fake fake;
  g = &fake;
  fake.threads = {101};
  fake.cap = 5;
  fake.refuse_above = 5;
  fake.guests = {
      {500, "backboardd"}, {501, "SpringBoard"}, {502, "OldApp1"},
      {503, "OldApp2"},    {504, "OldApp3"},
  };
  FrameHint hint(seam_say, test_seams(), &fake);
  for (int32_t tid : {500, 501, 502, 503, 504}) hint.add_guest(tid);
  hint.report(5000000, 8000000);
  check(fake.made.size() == 2 && fake.made[1] == std::vector<int32_t>({500, 501, 502, 503, 504}),
        "initial 5 guest threads fill the PowerHAL cap");
  // Opening a 6th app must proactively stay at the 5-thread cap without a wasted 6-thread
  // Binder attempt, keep backboardd + SpringBoard, evict OldApp1 in favor of NewApp4, and
  // immediately notify PowerHAL of an app-launch CPU+GPU workload increase.
  fake.guests[505] = "NewApp4";
  hint.add_guest(505);
  check(fake.set_to.size() == 1 &&
            fake.set_to[0] == std::vector<int32_t>({500, 501, 503, 504, 505}),
        "capped guest setThreads proactively stays at 5 keeping backboardd, SpringBoard, and newest apps");
  check(fake.workload_increases.size() == 2 &&
            fake.workload_increases[0].name == "idroid-app-launch" &&
            fake.workload_increases[0].cpu && fake.workload_increases[0].gpu,
        "app launch immediately notifies both ADPF sessions of CPU+GPU workload increase");
}

void test_guest_cap_prevents_overcommit_and_churn() {
  Fake fake;
  g = &fake;
  fake.threads = {101};
  fake.cap = 5;
  fake.refuse_above = 32;  // HAL accepts 20+ threads on non-graphics sessions (API 37 MediaTek)
  fake.guests = {
      {500, "backboardd"}, {501, "SpringBoard"}, {502, "Bg1"},
      {503, "Bg2"},        {504, "Fg1"},         {505, "Fg2"},
      {506, "Fg3"},
  };
  FrameHint hint(seam_say, test_seams(), &fake);
  for (int32_t tid = 500; tid <= 506; ++tid) hint.add_guest(tid);
  hint.report(5000000, 16666666);
  std::vector<int32_t> made_guest = fake.made.size() >= 2 ? fake.made[1] : std::vector<int32_t>{};
  std::sort(made_guest.begin(), made_guest.end());
  check(fake.made.size() == 2 &&
            made_guest == std::vector<int32_t>({500, 501, 504, 505, 506}),
        "guest session caps at platform_limit (5) even when HAL would accept larger sets");
  // Background threads outside the top-5 exiting must not cause setThreads Binder churn.
  fake.guests.erase(502);
  fake.guests.erase(503);
  fake.now += 2000000000;
  hint.report(5000000, 16666666);
  check(fake.set_to.empty(), "evicted background guest threads exiting trigger zero setThreads calls");
  // A rapid burst of launches within 250 ms coalesces workload-increase Binder calls while
  // still updating the active top-5 thread set.
  const size_t before_launches = fake.workload_increases.size();
  fake.guests[507] = "AppA";
  hint.add_guest(507);
  fake.now += 50000000;
  fake.guests[508] = "AppB";
  hint.add_guest(508);
  check(fake.set_to.size() == 2 &&
            fake.set_to[1] == std::vector<int32_t>({500, 501, 506, 507, 508}),
        "rapid launches rotate newest foreground apps into the capped guest session");
  check(fake.workload_increases.size() == before_launches + 2,
        "burst spawns within 250 ms coalesce app-launch workload notifications");
}

void test_sparse_home_idle_resume() {
  Fake fake;
  g = &fake;
  fake.threads = {101, 102};
  FrameHint hint(seam_say, test_seams(), &fake);
  hint.report(4000000, 16666666);
  // Four 100 ms (~10 Hz) lightweight Home Screen updates: > 250 ms sparse run without a single 250 ms gap.
  for (int i = 0; i < 4; ++i) {
    fake.now += 100000000;
    hint.report(4000000, 16666666);
  }
  check(fake.workload_increases.empty(), "sparse 10 Hz Home updates do not trigger resume boost");
  // Gesture / app launch starts: active 16 ms interval triggers immediate CPU+GPU workload boost.
  fake.now += 16666666;
  hint.report(4000000, 16666666);
  check(fake.workload_increases.size() == 1 && fake.workload_increases[0].cpu &&
            fake.workload_increases[0].gpu,
        "transition from sparse 10 Hz Home updates to active cadence notifies CPU+GPU workload increase");
}

int main() {
  test_frame_policy();
  test_timeout_samples();
  test_thread_cap();
  test_cap_after_refusal();
  test_refused_then_smaller();
  test_no_retry_while_threads_stand();
  test_all_refused_is_not_retried();
  test_no_hal_is_not_retried();
  test_no_rate_but_session_taken();
  test_growth_after_a_session();
  test_recreate_without_set_threads();
  test_frame_threads_prioritized();
  test_workload_increase_on_idle_resume();
  test_vgpu_threads_above_host_and_workers();
  test_decoder_name();
  test_guest_session();
  test_guest_resume_and_refusal();
  test_no_hal_no_guest_session();
  test_guest_capped_evicts_oldest_apps_and_boosts_launch();
  test_guest_cap_prevents_overcommit_and_churn();
  test_sparse_home_idle_resume();
  if (failures) {
    fprintf(stderr, "%d failed\n", failures);
    return 1;
  }
  printf("all passed\n");
  return 0;
}
