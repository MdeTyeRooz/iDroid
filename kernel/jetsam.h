// SPDX-License-Identifier: GPL-3.0-or-later

// XNU memorystatus (jetsam) priority ABI and tiered memory-pressure shedding policy.
// Pure policy/ABI header so both ikernel (proc.cpp, bsd_misc.cpp) and host unit tests
// share the exact classification and victim-ranking logic.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace idroid::jetsam {

// XNU bsd/sys/kern_memorystatus.h commands and flags.
inline constexpr uint32_t kCmdGetPriorityList = 1;
inline constexpr uint32_t kCmdSetPriorityProperties = 2;
inline constexpr uint32_t kCmdGetSnapshot = 3;
inline constexpr uint32_t kCmdGrpSetProperties = 100;
inline constexpr uint32_t kFlagsGrpSetPriority = 0x8;

// XNU jetsam priority bands (higher = more important).
inline constexpr int32_t kPriorityUnset = -1;
inline constexpr int32_t kPriorityIdle = 0;
inline constexpr int32_t kPriorityBackgroundOpportunistic = 20;
inline constexpr int32_t kPriorityBackground = 30;
inline constexpr int32_t kPriorityMail = 40;
inline constexpr int32_t kPriorityForegroundSupport = 90;
inline constexpr int32_t kPriorityForeground = 100;

// Maximum group entries accepted in a single MEMORYSTATUS_CMD_GRP_SET_PROPERTIES call.
inline constexpr size_t kMaxGroupEntries = 512;

// Grace periods against killing an app or extension mid-launch or right after backgrounding.
inline constexpr int64_t kSpawnGraceNs = 2000000000LL;        // 2 s after spawn/suspend
inline constexpr int64_t kBackgroundGraceNs = 3000000000LL;   // 3 s after entering background

// Darwin arm64 ABI for MEMORYSTATUS_CMD_SET_PRIORITY_PROPERTIES (cmd == 2).
struct PriorityProperties {
  int32_t priority;
  uint64_t user_data;
};
static_assert(sizeof(PriorityProperties) == 16);
static_assert(offsetof(PriorityProperties, priority) == 0);

// Darwin arm64 ABI for MEMORYSTATUS_CMD_GRP_SET_PROPERTIES (cmd == 100, version 1).
struct PropertiesEntryV1 {
  int32_t version;          // MEMORYSTATUS_MPE_VERSION_1 == 1
  int32_t pid;
  int32_t priority;
  int32_t use_probability;
  uint64_t user_data;
  int32_t limit;            // MB
  uint32_t state;
  char proc_name[17];       // MAXCOMLEN (16) + 1
  char pad1[3];
};
static_assert(sizeof(PropertiesEntryV1) == 56);
static_assert(offsetof(PropertiesEntryV1, version) == 0);
static_assert(offsetof(PropertiesEntryV1, pid) == 4);
static_assert(offsetof(PropertiesEntryV1, priority) == 8);

struct MemInfo {
  int64_t total_kb = 0;
  int64_t avail_kb = 0;
  int64_t swap_total_kb = 0;
  int64_t swap_free_kb = 0;
};

enum class Pressure : uint8_t {
  kNone = 0,
  kMild = 1,      // shed idle .appex + older background .app/ (keep 1 most-recent warm)
  kModerate = 2,  // shed idle .appex + all eligible background/suspended .app/
  kSevere = 3,    // shed .appex + background .app/ + WebKit helpers + non-core daemons
};

inline int32_t mem_level_pct(const MemInfo& m) {
  if (m.total_kb <= 0) return 80;
  int64_t pct = (m.avail_kb * 100) / m.total_kb;
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  return static_cast<int32_t>(pct);
}

inline int32_t swap_used_pct(const MemInfo& m) {
  if (m.swap_total_kb <= 0) return 0;
  int64_t used = m.swap_total_kb - m.swap_free_kb;
  if (used < 0) used = 0;
  int64_t pct = (used * 100) / m.swap_total_kb;
  if (pct > 100) pct = 100;
  return static_cast<int32_t>(pct);
}

// Classify host RAM + zRAM/RAM Plus pressure early enough to shed backgrounded iOS apps
// before Android's PSI-based lmkd kills dev.idroid.panel, without thrashing at healthy
// steady-state headroom (e.g. 8 GiB Android devices with 4-6 GiB zRAM+RAM Plus routinely
// hold 60-71% swap used while 1.4-2.0 GiB MemAvailable remains free).
inline Pressure classify_pressure(const MemInfo& m) {
  if (m.total_kb <= 0) return Pressure::kNone;
  const int32_t pct = mem_level_pct(m);
  const int32_t swap_pct = swap_used_pct(m);
  // On 12 GiB+ hosts, avoid shedding while multi-gigabyte headroom remains.
  const bool large_ram = m.total_kb >= 12LL * 1024 * 1024;

  const bool severe_cond =
      pct < 7 || (swap_pct >= 92 && pct < 12) || (m.avail_kb < 450LL * 1024 && pct < 10);
  if (severe_cond && (!large_ram || m.avail_kb < 1000LL * 1024)) return Pressure::kSevere;

  const bool mod_cond = pct < 11 || (swap_pct >= 86 && pct < 16);
  if (mod_cond && (!large_ram || m.avail_kb < 1400LL * 1024)) return Pressure::kModerate;

  const bool mild_cond = pct < 15 || (swap_pct >= 78 && pct < 20);
  if (mild_cond && (!large_ram || m.avail_kb < 1800LL * 1024)) return Pressure::kMild;

  return Pressure::kNone;
}

inline bool is_webkit_helper(std::string_view gp) {
  return gp.find("com.apple.WebKit.WebContent") != std::string_view::npos ||
         gp.find("com.apple.WebKit.Networking") != std::string_view::npos ||
         gp.find("com.apple.WebKit.GPU") != std::string_view::npos;
}

inline bool is_appex(std::string_view gp) {
  return gp.find(".appex/") != std::string_view::npos;
}

inline bool is_app(std::string_view gp) {
  return !is_appex(gp) && gp.find(".app/") != std::string_view::npos;
}

// Lock Screen, Home Screen, Today/News, App Library, Spotlight, Widget, and Control Center
// UI infrastructure: killing these under mild/moderate pressure causes Lock Screen visual
// corruption and relentless chronod/SpringBoard respawn stalls.
inline bool is_system_ui_helper(std::string_view gp) {
  return gp.find("PosterBoard.app/") != std::string_view::npos ||
         gp.find("Spotlight.app/") != std::string_view::npos ||
         gp.find("WidgetRenderer_") != std::string_view::npos ||
         gp.find("PosterExtension.appex/") != std::string_view::npos ||
         gp.find("PosterProvider.appex/") != std::string_view::npos ||
         gp.find("CollectionsPoster.appex/") != std::string_view::npos ||
         gp.find("InfographPoster.appex/") != std::string_view::npos ||
         gp.find("ControlCenter") != std::string_view::npos;
}

struct Candidate {
  int32_t pid = 0;
  int32_t host_pid = 0;
  int32_t jetsam_priority = kPriorityUnset;
  int32_t suspend_count = 0;
  int64_t spawn_ns = 0;
  int64_t backgrounded_ns = 0;  // latest steady_clock ns of priority drop or suspend
  uint64_t footprint_bytes = 0; // anonymous + swapped bytes
  bool protected_daemon = false;
  bool camera_active = false;
  std::string_view path;
};

// A non-WebKit `.appex/` extension is eligible for Tier 0 shedding only when it is NOT
// foreground or active-mail/support (`jetsam_priority < kPriorityMail`) and either
// runningboardd explicitly placed it in an idle/background band (`0..kPriorityBackground`)
// or suspended it (`suspend_count > 0`). Core UI helpers (Lock Screen posters, Control
// Center extensions) are shielded from mild/moderate shedding so Lock Screen rendering
// and Control Center animations do not glitch or churn respawns.
inline bool is_eligible_appex(const Candidate& c, Pressure pressure = Pressure::kMild) {
  if (!is_appex(c.path) || is_webkit_helper(c.path) || c.protected_daemon || c.camera_active)
    return false;
  if (c.jetsam_priority >= kPriorityMail) return false;
  if (is_system_ui_helper(c.path)) {
    if (pressure != Pressure::kSevere) return false;
    return c.suspend_count > 0 && c.jetsam_priority <= kPriorityBackground;
  }
  return c.suspend_count > 0 ||
         (c.jetsam_priority >= 0 && c.jetsam_priority <= kPriorityBackground);
}

// An `.app/` process is eligible for Tier 1 shedding only when runningboardd explicitly marked
// it idle/background (`0 <= priority <= kPriorityBackground`) or suspended it (`suspend_count > 0`),
// and it is neither protected, capturing camera frames, nor holding foreground/mail priority
// while unsuspended (so active `prio=40` apps like Calculator/VoiceMemos are not killed live).
// Core UI host apps (PosterBoard, Spotlight, WidgetRenderer_*) are shielded in mild/moderate.
inline bool is_eligible_background_app(const Candidate& c, Pressure pressure = Pressure::kMild) {
  if (!is_app(c.path) || c.protected_daemon || c.camera_active) return false;
  if (c.jetsam_priority >= kPriorityForegroundSupport) return false;
  if (is_system_ui_helper(c.path)) {
    if (pressure != Pressure::kSevere) return false;
    return c.suspend_count > 0 && c.jetsam_priority <= kPriorityBackground;
  }
  return c.suspend_count > 0 ||
         (c.jetsam_priority >= 0 && c.jetsam_priority <= kPriorityBackground);
}

inline int32_t effective_app_priority(const Candidate& c) {
  if (c.jetsam_priority >= 0) return c.jetsam_priority;
  // Suspended with unset priority: treat as idle (lowest band).
  return kPriorityIdle;
}

struct SelectedVictim {
  int index;   // index into caller's Candidate array
  int tier;    // 0 = .appex, 1 = background .app/, 2 = WebKit / non-core daemon
};

inline int max_total_kills(Pressure p) {
  switch (p) {
    case Pressure::kMild: return 4;
    case Pressure::kModerate: return 10;
    case Pressure::kSevere: return 16;
    case Pressure::kNone: return 0;
  }
  return 0;
}

inline int max_app_kills(Pressure p) {
  switch (p) {
    case Pressure::kMild: return 2;
    case Pressure::kModerate: return 4;
    case Pressure::kSevere: return 12;
    case Pressure::kNone: return 0;
  }
  return 0;
}

// Selects and orders victims into `out` (up to `out_cap`). Returns the number selected.
// Order: tier 0 (idle/suspended non-UI .appex, lowest priority first), tier 1 (eligible
// background .app/, lowest priority then largest footprint then oldest backgrounded
// timestamp), tier 2 (WebKit helpers & non-core daemons in kSevere only). In kMild,
// preserves the 1 most-recently-backgrounded .app/ so toggling between the two most recent
// apps stays warm.
inline int select_victims(const Candidate* cands, int n, Pressure pressure, int64_t now_ns,
                          SelectedVictim* out, int out_cap) {
  if (pressure == Pressure::kNone || n <= 0 || !out || out_cap <= 0) return 0;
  const bool severe = (pressure == Pressure::kSevere);

  // First pass: find the 1 most-recently-backgrounded app (excluding launching apps still in
  // their initial spawn grace window) to preserve warm in kMild.
  int preserve_app_idx = -1;
  if (pressure == Pressure::kMild) {
    int64_t newest_bg = -1;
    for (int i = 0; i < n; ++i) {
      const Candidate& c = cands[i];
      if (c.pid <= 1 || c.host_pid <= 0) continue;
      if (!is_eligible_background_app(c, pressure)) continue;
      if (c.spawn_ns > 0 && now_ns > c.spawn_ns && (now_ns - c.spawn_ns) < kSpawnGraceNs) continue;
      const int64_t ts = c.backgrounded_ns > 0 ? c.backgrounded_ns : c.spawn_ns;
      if (preserve_app_idx < 0 || ts > newest_bg) {
        newest_bg = ts;
        preserve_app_idx = i;
      }
    }
  }

  int count = 0;
  auto push = [&](int idx, int tier) {
    if (count < out_cap) out[count++] = SelectedVictim{idx, tier};
  };

  // Tier 0: idle/suspended non-WebKit .appex extensions (never foreground/active ones).
  const int ext_begin = count;
  for (int i = 0; i < n; ++i) {
    const Candidate& c = cands[i];
    if (c.pid <= 1 || c.host_pid <= 0) continue;
    if (!is_eligible_appex(c, pressure)) continue;
    if (c.spawn_ns > 0 && now_ns > c.spawn_ns && (now_ns - c.spawn_ns) < kSpawnGraceNs) continue;
    if (!severe && c.backgrounded_ns > 0 && now_ns > c.backgrounded_ns &&
        (now_ns - c.backgrounded_ns) < kBackgroundGraceNs) {
      continue;
    }
    push(i, 0);
  }
  const int ext_end = count;
  std::sort(out + ext_begin, out + ext_end, [&](const SelectedVictim& a, const SelectedVictim& b) {
    const Candidate& ca = cands[a.index];
    const Candidate& cb = cands[b.index];
    const int32_t pa = effective_app_priority(ca);
    const int32_t pb = effective_app_priority(cb);
    if (pa != pb) return pa < pb;
    return ca.backgrounded_ns < cb.backgrounded_ns;
  });

  // Tier 1: eligible background/suspended .app/ processes.
  const int app_begin = count;
  for (int i = 0; i < n; ++i) {
    const Candidate& c = cands[i];
    if (c.pid <= 1 || c.host_pid <= 0) continue;
    if (i == preserve_app_idx) continue;
    if (!is_eligible_background_app(c, pressure)) continue;
    // Never kill a process still within its initial spawn window (e.g. POSIX_SPAWN_START_SUSPENDED).
    if (c.spawn_ns > 0 && now_ns > c.spawn_ns && (now_ns - c.spawn_ns) < kSpawnGraceNs) continue;
    // Under non-severe pressure, avoid thrashing an app that was just backgrounded seconds ago.
    if (!severe && c.backgrounded_ns > 0 && now_ns > c.backgrounded_ns &&
        (now_ns - c.backgrounded_ns) < kBackgroundGraceNs) {
      continue;
    }
    push(i, 1);
  }
  const int app_end = count;
  // Rank background apps: lowest jetsam priority first, then largest footprint, then oldest.
  std::sort(out + app_begin, out + app_end, [&](const SelectedVictim& a, const SelectedVictim& b) {
    const Candidate& ca = cands[a.index];
    const Candidate& cb = cands[b.index];
    const int32_t pa = effective_app_priority(ca);
    const int32_t pb = effective_app_priority(cb);
    if (pa != pb) return pa < pb;
    if (ca.footprint_bytes != cb.footprint_bytes) return ca.footprint_bytes > cb.footprint_bytes;
    return ca.backgrounded_ns < cb.backgrounded_ns;
  });

  // Tier 2 (severe only): WebKit helpers & non-core system daemons.
  if (severe) {
    for (int i = 0; i < n; ++i) {
      const Candidate& c = cands[i];
      if (c.pid <= 1 || c.host_pid <= 0 || c.protected_daemon || c.camera_active) continue;
      if (is_appex(c.path) && is_webkit_helper(c.path)) {
        push(i, 2);
      } else if (!is_appex(c.path) && !is_app(c.path) &&
                 (c.path.starts_with("/usr/libexec/") || c.path.starts_with("/System/Library/"))) {
        push(i, 2);
      }
    }
  }

  return count;
}

}  // namespace idroid::jetsam
