# Mali-G68 MC4 (Galaxy A34 / Dimensity 1080) — Pure Upstream v0.11.0+ Base

This branch (`arena/05f9409b-idroid`) is synchronized cleanly onto upstream `tiann/iDroid` `main`
at commit `6071077` (`v0.11.0` `4dd8a9a` + 40 post-release fixes), with **zero** custom patches
in `gpu/`, `kernel/`, `guest/`, `tools/fwprep/`, or `app/jni/`.

## Why the custom v0.10-based patches (`#21` / `19cfc12`) were dropped

Device logs from `#21` (`0.10-mali-g19cfc12`) on `SM-A346E` (Mali-G68 MC4, Dimensity 1080,
8 GB RAM, Android 17 API 37) showed four bottlenecks that upstream `v0.11.0` + `6071077` already
fix directly and cleanly:

1. **Cold pipeline compile storm (`38.86 s`, `max 567 ms` per pipeline)** after APK updates wiped
   cached blobs — fixed upstream by `0b7386b` (#3644: keep Vulkan pipeline blobs across GPU
   library updates), `e74136f` (#3663: cache permanent pipeline failures), and cold-boot cache
   throttling.
2. **Mali r49p1 `0x0c401000` Shared-heap flush churn (`3.27 GB` `rt-shared-flushed-bytes`)** —
   upstream `v0.11.0` ships `metal2vulkan` `13d88d6e` (114 patches) with native Mali small-floor
   support, `own_inputs` ordering, `Memoryless` MSAA discard, DMA-BUF zero-copy, Mali r49p1
   `driver_info_exclude`, and **PanVK** (`Driver.PANVK`, Mesa r11 + `7f70cb6` AFBC fix) selectable
   in Settings.
3. **ADPF guest session churn (`guest_session_` recreated 25+ times against the 5-thread PowerHAL
   cap)** — fixed upstream by `48a73ff` (#3623: keep 1 SpringBoard thread in capped ADPF guest
   session), `def9b77` (#3668: faster cores for SpringBoard before first swap), `c2b948e` (#3177:
   QoS→nice), and `f4af617` (#3081: vGPU worker ranking).
4. **Android LMK kills (`33+` `host signal 9` kills on extensions)** — fixed upstream by `#2915`
   (jetsam trims only needed extensions) and running small-floor at its native 60 Hz default cap
   (`Auto`).

## Minimal branch delta over `tiann/iDroid@6071077`

Only two UI-only options + CI workflow are kept on top of pure `6071077`:

1. `.github/workflows/apk-manual.yml` — Linux-only branch APK workflow reusing upstream `tiann/iDroid`
   run `50593709449`'s verified `ios` artifact (SHA256
   `e9ef825e3081e088b8d078580e5dc38663589a3a04f7d3346d02240686ee3726`), building Turnip + PanVK +
   `libadrenotools` with LLVM 20, and signing with `android-signing-key-v2`.
2. `Settings → Display → Refresh rate`: optional `120 Hz` (`Gpu.RefreshMode.HZ120`) alongside
   upstream `Auto` (60 Hz default on Mali small-floor), `60 Hz`, and `30 Hz`.
3. `Settings → Controls → Lock Android system gestures`: optional gesture lock (double-Back
   within 1 s to exit to Android Home).
