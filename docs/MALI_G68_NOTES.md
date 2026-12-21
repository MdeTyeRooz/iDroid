# Mali-G68 MC4 (Galaxy A34 / Dimensity 1080) — Upstream `2a991cb` + Vetted Mali/MTK Fixes

This branch (`arena/05f9409b-idroid`) is synchronized cleanly onto upstream `tiann/iDroid` `main`
at commit `2a991cb` (+111 commits past `6071077`), which natively fixes the major issues seen in
device logs `#22` (`0.11.0-g3bd331ca` on `SM-A346E`, `MT6877`, Android 17):

## Key upstream fixes included via `tiann/iDroid@2a991cb`
- **`#4069` (`25d3bb4`):** Caps ADPF hint sessions at **31 threads for MediaTek PowerHAL** (log `#22`
  had `the session takes 32 of the 63 threads`, hitting MediaTek's 31-thread limit and causing
  stutters/spikes during animations).
- **`#3871` (`1d369fc`):** Accounts for app main-thread CPU time in guest ADPF frame hints (improves
  app launch animations, News, and App Library responsiveness).
- **`#4099` (`484c674`):** Preserves the App Library backdrop's XR10 alpha across IOSurface views.
- **`#3095` (`e261204`):** Retains one matched-rate display commit across quick retouches (smoother
  scrolling/animations).
- **`#3509` (`45586cf`):** Official upstream Android system gesture interference reduction and
  Screen Pinning toggle in Quick Actions and Settings → Navigation and input.
- **`#3909` (`b234cd9`):** Scopes remembered GPU driver stamp to `DriverMode` (clean `System` ↔
  `PanVK` switching).
- **`#3891` (`21c5f0a`):** Retires small in-place blocks safely after device release confirmation.

## Two vetted upstream PRs (both `All stages passed`, zero Major/Minor)
1. **PR `#3689`** (`gpu/patches/metal2vulkan/`, validated on Mali-G77):
   - Backports upstream `metal2vulkan` fix treating query-only texture slots as non-reads (avoids
     unnecessary whole-texture attachment shadow copies; log `#22` showed `29,771` copies / `5.03 GB`).
   - Skips redundant render-pass fetch restart before the first draw of a rendering instance.
   - Backports `TRANSFER_WRITE` barrier synchronization for slab copies.
2. **PR `#4143`** (`gpu/host/frame_hint.hpp`, validated on MediaTek Android 17 kernel 6.6):
   - Filters exited TIDs before `APerformanceHint_setThreads` (eliminates `EINVAL` and synchronous
     `/proc` rescans on the present thread).
   - Re-prunes and retries guest ADPF sessions before shrinking on transient app thread exits.

## Minimal branch delta over `tiann/iDroid@2a991cb`
- `.github/workflows/apk-manual.yml` (reuses upstream `ios` artifact from run `50742288947`,
  SHA256 `efbeb37005226780f804079f6d7bfefe3e829aa09ec9d03a2f2d56c6fb744343`, builds Turnip + PanVK +
  `libadrenotools` with LLVM 20, signs with `android-signing-key-v2`).
- `Settings → Display → Refresh rate`: optional `120 Hz` (`Gpu.RefreshMode.HZ120`) while keeping
  upstream `Auto` = 60 Hz default on Mali small-floor.
