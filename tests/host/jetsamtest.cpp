// SPDX-License-Identifier: GPL-3.0-or-later

// Host unit tests for XNU memorystatus (jetsam) ABI layouts, tiered host RAM/zRAM
// pressure classification, and background-app victim selection policy (kernel/jetsam.h).

#include <cstdio>
#include <cstring>
#include <vector>

#include "../../kernel/jetsam.h"

namespace j = idroid::jetsam;

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool cond, const char* name) {
  if (cond) {
    ++g_pass;
  } else {
    ++g_fail;
    std::printf("FAIL: %s\n", name);
  }
}

void test_abi_layouts() {
  check(sizeof(j::PriorityProperties) == 16, "PriorityProperties sizeof == 16");
  check(sizeof(j::PropertiesEntryV1) == 56, "PropertiesEntryV1 sizeof == 56");

  // Parse a synthetic Darwin arm64 cmd=2 payload.
  uint8_t raw2[16] = {};
  const int32_t prio = j::kPriorityForeground;
  const uint64_t udata = 0x1122334455667788ull;
  std::memcpy(raw2 + 0, &prio, 4);
  std::memcpy(raw2 + 8, &udata, 8);
  j::PriorityProperties p2{};
  std::memcpy(&p2, raw2, sizeof p2);
  check(p2.priority == 100 && p2.user_data == udata, "cmd=2 PriorityProperties decode");

  // Parse a synthetic Darwin arm64 cmd=100 (version 1) payload.
  uint8_t raw100[56] = {};
  const int32_t ver = 1, pid = 42, gprio = j::kPriorityBackground;
  std::memcpy(raw100 + 0, &ver, 4);
  std::memcpy(raw100 + 4, &pid, 4);
  std::memcpy(raw100 + 8, &gprio, 4);
  j::PropertiesEntryV1 e{};
  std::memcpy(&e, raw100, sizeof e);
  check(e.version == 1 && e.pid == 42 && e.priority == 30, "cmd=100 PropertiesEntryV1 decode");
}

void test_pressure_tiers_8gb_phone() {
  constexpr int64_t k8G = 7800LL * 1024;  // Samsung Galaxy A34 (~7.8 GiB)
  constexpr int64_t k4GSwap = 4096LL * 1024;

  // Plenty of free RAM and low swap -> kNone.
  check(j::classify_pressure({k8G, 2500LL * 1024, k4GSwap, 3000LL * 1024}) == j::Pressure::kNone,
        "8G healthy -> kNone");

  // 18% available (1.4 GiB) -> kMild (triggers before Android lmkd PSI thrashing).
  check(j::classify_pressure({k8G, 1400LL * 1024, k4GSwap, 3000LL * 1024}) == j::Pressure::kMild,
        "8G 18% avail -> kMild");

  // 23% available BUT zRAM 70% full -> kMild (catches zRAM thrashing early).
  check(j::classify_pressure({k8G, 1800LL * 1024, k4GSwap, 1200LL * 1024}) == j::Pressure::kMild,
        "8G 23% avail + 70% swap -> kMild");

  // 13% available (1.0 GiB) -> kModerate.
  check(j::classify_pressure({k8G, 1000LL * 1024, k4GSwap, 2500LL * 1024}) == j::Pressure::kModerate,
        "8G 13% avail -> kModerate");

  // 20% available + 78% swap -> kModerate.
  check(j::classify_pressure({k8G, 1560LL * 1024, k4GSwap, 900LL * 1024}) == j::Pressure::kModerate,
        "8G 20% avail + 78% swap -> kModerate");

  // 9% available (700 MiB) -> kSevere.
  check(j::classify_pressure({k8G, 700LL * 1024, k4GSwap, 2000LL * 1024}) == j::Pressure::kSevere,
        "8G 9% avail -> kSevere");

  // 16% available + 88% swap -> kSevere.
  check(j::classify_pressure({k8G, 1250LL * 1024, k4GSwap, 480LL * 1024}) == j::Pressure::kSevere,
        "8G 16% avail + 88% swap -> kSevere");
}

void test_pressure_tiers_4gb_and_16gb() {
  // 4 GiB phone with 1.2 GiB free (30%) -> must be kNone!
  constexpr int64_t k4G = 4096LL * 1024;
  check(j::classify_pressure({k4G, 1200LL * 1024, 0, 0}) == j::Pressure::kNone,
        "4G 30% avail -> kNone");
  check(j::classify_pressure({k4G, 700LL * 1024, 0, 0}) == j::Pressure::kMild,
        "4G 17% avail -> kMild");

  // 16 GiB phone with 2.8 GiB free (17.5%) -> guarded by large_ram 2.4 GiB cap -> kNone!
  constexpr int64_t k16G = 16384LL * 1024;
  check(j::classify_pressure({k16G, 2800LL * 1024, 0, 0}) == j::Pressure::kNone,
        "16G 2.8 GiB free -> kNone");
  check(j::classify_pressure({k16G, 2000LL * 1024, 0, 0}) == j::Pressure::kMild,
        "16G 2.0 GiB free -> kMild");
  check(j::classify_pressure({k16G, 1000LL * 1024, 0, 0}) == j::Pressure::kSevere,
        "16G 1.0 GiB free -> kSevere");
}

j::Candidate make_cand(int32_t pid, const char* path, int32_t prio, int32_t susp,
                       int64_t spawn_ns, int64_t bg_ns, uint64_t rss_mb, bool prot = false) {
  j::Candidate c{};
  c.pid = pid;
  c.host_pid = pid + 1000;
  c.jetsam_priority = prio;
  c.suspend_count = susp;
  c.spawn_ns = spawn_ns;
  c.backgrounded_ns = bg_ns;
  c.footprint_bytes = rss_mb * 1024ull * 1024ull;
  c.protected_daemon = prot;
  c.path = path;
  return c;
}

void test_victim_selection_protections_and_ranking() {
  constexpr int64_t kSec = 1000000000LL;
  const int64_t now = 1000 * kSec;

  std::vector<j::Candidate> cs = {
      // 0: SpringBoard (.app/ AND protected daemon) -> NEVER shed even if suspended/low prio!
      make_cand(10, "/System/Library/CoreServices/SpringBoard.app/SpringBoard", 0, 1,
                10 * kSec, 20 * kSec, 300, /*prot=*/true),
      // 1: Foreground active app (prio 100) -> NEVER shed!
      make_cand(20, "/Applications/Preferences.app/Preferences", j::kPriorityForeground, 0,
                50 * kSec, 990 * kSec, 400),
      // 2: Unset priority, unsuspended app -> NEVER shed!
      make_cand(21, "/Applications/Maps.app/Maps", j::kPriorityUnset, 0,
                50 * kSec, 0, 500),
      // 3: Freshly spawned POSIX_SPAWN_START_SUSPENDED app (500ms old) -> protected by spawn grace!
      make_cand(22, "/Applications/Photos.app/Photos", j::kPriorityUnset, 1,
                now - 500000000LL, now - 500000000LL, 100),
      // 4: Widget extension (.appex/) -> Tier 0!
      make_cand(30, "/var/containers/Bundle/Application/X/Stocks.app/PlugIns/StocksWidget.appex/StocksWidget",
                0, 0, 10 * kSec, 20 * kSec, 80),
      // 5: Older background app (idle prio 0, 150 MiB, bg at t=100s) -> Tier 1!
      make_cand(40, "/var/containers/Bundle/Application/A/Podcasts.app/Podcasts",
                j::kPriorityIdle, 1, 50 * kSec, 100 * kSec, 150),
      // 6: Older background app (idle prio 0, 450 MiB, bg at t=200s) -> Tier 1, ranked BEFORE #5 (larger footprint)!
      make_cand(41, "/var/containers/Bundle/Application/B/MobileSafari.app/MobileSafari",
                j::kPriorityIdle, 1, 50 * kSec, 200 * kSec, 450),
      // 7: Background app (prio 30, 300 MiB, bg at t=300s) -> Tier 1, ranked AFTER idle #5/#6!
      make_cand(42, "/var/containers/Bundle/Application/C/Freeform.app/Freeform",
                j::kPriorityBackground, 0, 50 * kSec, 300 * kSec, 300),
      // 8: Most-recently-backgrounded app (prio 30, bg at t=900s) -> preserved warm in kMild, shed in kModerate!
      make_cand(43, "/var/containers/Bundle/Application/D/MobileNotes.app/MobileNotes",
                j::kPriorityBackground, 1, 50 * kSec, 900 * kSec, 250),
      // 9: WebKit helper -> Tier 2 (severe only)!
      make_cand(50, "/System/Library/ExtensionKit/Extensions/GPUExtension.appex/com.apple.WebKit.GPU",
                0, 0, 10 * kSec, 20 * kSec, 200),
      // 10: Non-core daemon -> Tier 2 (severe only)!
      make_cand(60, "/usr/libexec/some_helperd", 0, 0, 10 * kSec, 20 * kSec, 50),
      // 11: Protected daemon -> NEVER shed!
      make_cand(61, "/usr/libexec/backboardd", 0, 0, 10 * kSec, 20 * kSec, 300, /*prot=*/true),
  };

  j::SelectedVictim out[32];

  // kMild: Tier 0 (#4 StocksWidget), then Tier 1 ordered #6 (prio 0, 450M) -> #5 (prio 0, 150M) -> #7 (prio 30).
  // #8 (newest bg at t=900s) MUST be preserved warm! #0, #1, #2, #3, #9, #10, #11 NOT selected!
  int n_mild = j::select_victims(cs.data(), static_cast<int>(cs.size()), j::Pressure::kMild, now, out, 32);
  check(n_mild == 4, "kMild selects exactly 4 victims (1 appex + 3 older bg apps)");
  check(n_mild >= 4 && out[0].index == 4 && out[0].tier == 0, "kMild[0] == StocksWidget tier 0");
  check(n_mild >= 4 && out[1].index == 6 && out[1].tier == 1, "kMild[1] == MobileSafari (prio 0, 450MiB)");
  check(n_mild >= 4 && out[2].index == 5 && out[2].tier == 1, "kMild[2] == Podcasts (prio 0, 150MiB)");
  check(n_mild >= 4 && out[3].index == 7 && out[3].tier == 1, "kMild[3] == Freeform (prio 30)");

  // kModerate: includes #8 (most-recently-backgrounded) too, still no WebKit/daemons/fg/protected!
  int n_mod = j::select_victims(cs.data(), static_cast<int>(cs.size()), j::Pressure::kModerate, now, out, 32);
  check(n_mod == 5, "kModerate selects 5 victims (1 appex + all 4 bg apps)");
  check(n_mod >= 5 && out[4].index == 8 && out[4].tier == 1, "kModerate[4] == MobileNotes (prio 30, 250MiB)");

  // kSevere: adds #9 (WebKit.GPU) and #10 (some_helperd), STILL protects #0 (SpringBoard), #1 (fg), #2 (unset), #3 (spawn grace), #11 (backboardd)!
  int n_sev = j::select_victims(cs.data(), static_cast<int>(cs.size()), j::Pressure::kSevere, now, out, 32);
  check(n_sev == 7, "kSevere selects 7 victims (1 appex + 4 bg apps + WebKit + non-core daemon)");
  bool has_protected_or_fg = false;
  for (int i = 0; i < n_sev; ++i) {
    int idx = out[i].index;
    if (idx == 0 || idx == 1 || idx == 2 || idx == 3 || idx == 11) has_protected_or_fg = true;
  }
  check(!has_protected_or_fg, "kSevere never sheds SpringBoard/foreground/unset/spawning/backboardd");
  check(n_sev >= 7 && out[5].index == 9 && out[5].tier == 2, "kSevere[5] == WebKit.GPU tier 2");
  check(n_sev >= 7 && out[6].index == 10 && out[6].tier == 2, "kSevere[6] == some_helperd tier 2");

  // Single background app in kMild -> preserved warm (0 apps shed)!
  std::vector<j::Candidate> single_bg = {cs[1], cs[8]};
  int n_single = j::select_victims(single_bg.data(), 2, j::Pressure::kMild, now, out, 32);
  check(n_single == 0, "kMild preserves sole background app warm");

  // App backgrounded 1 second ago -> protected by 3s grace in kMild/kModerate, eligible in kSevere!
  std::vector<j::Candidate> recent_bg = {
      make_cand(70, "/Applications/Calc.app/Calc", j::kPriorityIdle, 1, 10 * kSec, now - 1 * kSec, 200),
      make_cand(71, "/Applications/Clock.app/Clock", j::kPriorityIdle, 1, 10 * kSec, now - 500000000LL, 200),
  };
  int n_grace_mod = j::select_victims(recent_bg.data(), 2, j::Pressure::kModerate, now, out, 32);
  check(n_grace_mod == 0, "kModerate respects 3s background grace period");
  int n_grace_sev = j::select_victims(recent_bg.data(), 2, j::Pressure::kSevere, now, out, 32);
  check(n_grace_sev == 2, "kSevere bypasses background grace period (still respects spawn grace)");
}

}  // namespace

int main() {
  test_abi_layouts();
  test_pressure_tiers_8gb_phone();
  test_pressure_tiers_4gb_and_16gb();
  test_victim_selection_protections_and_ranking();
  std::printf("jetsamtest: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
