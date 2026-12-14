# Mali-G68 (MediaTek MT6877) — enabling the GPU path

Notes for the Mali-G68 MC4 (Samsung SM-SM-A346E "a34x", MT6877, Android 17/API 37,
kernel 6.6.127, Vulkan 1.3 driver, Arm *G610* class). The device is one of the
Mali-G68/-G78 class devices the small floor exists for: the driver exposes a
Vulkan 1.3 device whose *public* limits sit below metal2vulkan's full floor, so
the first passes refuse it and the small-floor pass is what runs. This is a
supported, tested path — not a bypassed check.

Related: [gpu/README.md](../gpu/README.md), [gpu/patches/metal2vulkan](../gpu/patches/metal2vulkan),
[docs/gpu/mali-panvk.md](gpu/mali-panvk.md), [KNOWN-ISSUES.md](../KNOWN-ISSUES.md#gpu),
upstream issue [#28](https://github.com/tiann/iDroid/issues/28),
[#867](https://github.com/tiann/iDroid/issues/867),
[#1547](https://github.com/tiann/iDroid/issues/1547).

## What this phone lacks, and what it does not

measured with gpu-host's `record-device` probe (`gpu-probe.log`):

| capability | on this device | the floor wants | verdict |
|---|---|---|---|
| `shaderOutputLayer` | not exposed | listed in `SMALL_WITHOUT` (patch 0019) | gap #1, lifted by the small floor |
| `maxComputeWorkGroupInvocations` | 512 | 1024 (`SMALL_WORKGROUP`) | gap #2, lifted by the small floor |
| `maxComputeWorkGroupSize[0]`, `[1]` | 512 | 1024 (`SMALL_WORKGROUP`) | gap #3, lifted by the small floor |
| `maxComputeSharedMemorySize` | 32768 | (per-pipeline cap, `pipeline.rs`) | gap #4, **not** a floor limit — see below |
| `shaderInt64`, robustness2, everything else | exposed | — | no gap |

So the small floor (gpu/patches/metal2vulkan/0017 + 0019: `M2V_SMALL_FLOOR`, and
the workspace retry `Gpu.java` makes with a smaller floor for probes) is
exactly sized for this GPU class. It is only ever tried when the *full* floor
refuses the device; a device that passes the full floor sees no change.

The Vulkan 1.3 adapter (#1550, `gpu/host/vulkan_adapt.c`) is for drivers below
Vulkan 1.3. This driver is 1.3, so the adapter stays out of the path
(`gpu-host` only takes `--adapt`/`IDROID_VULKAN_ADAPT` where needed).

## The one real limit: 32 KiB of threadgroup memory

`maxComputeSharedMemorySize` is 32768 on this device (many Mali parts give
32 KiB). metal2vulkan refuses any pipeline whose kernel needs more
(`ThreadgroupMemorySize … required > 32768 available`, per-pipeline, never
fakeable without changing what the shader does). One iOS pipeline in the
camera capture stack (`H13FastBayerProc::generateImbMapPerThreadgroup`) asks
for 33408 and is refused every run. That is a true hardware limit; the right
fix is a smaller-tile variant of that kernel, not a lie.

## state of the port (this branch)

- The 53 patches of `gpu/patches/metal2vulkan` include
  [#1552](https://github.com/tiann/iDroid/pull/1552) (Catalin Stochita), which
  removes the *dual-source blending* need from the glass blend variants for
  BGRA10_XR/BGR10_XR under the small floor: 0049 unordered raster-order
  in-place copies, 0050/0052 shader blending for the two 10-bit XR formats,
  0051 keeps the ordered variant where dual-source blending *is* the only
  safe read, 0053 holds 2-sample textures as 4-sample where the device has
  4x MSAA but not 2x. With full credit to the author; unmerged upstream at
  the time of writing.
- Known **untested** claims of that change on this device: it is built here,
  and the phone's test loop (below) is what will show whether the glass
  gradients (wallpaper blur, Liquid Glass, the gallery bottom bar) render
  instead of failing their blend pipelines.

## What is still refused on this device (real capabilities, kept refused)

from `files/gpu-host.log` of the phone (third run, small floor already
active — these are per-pipeline refusals with reasons, not device refusals):

- `rt-refused-imageblock-length` — two camera formats (588, 589) whose
  imageblock length metal2vulkan does not measure against Metal's
- `fragmentTransformYUV` (format 546) — color attachment not implemented
- `StyleEngine::Apply` — argument-buffer textures not implemented
- `H13FastBayerProc::generateImbMapPerThreadgroup` — threadgroup memory
  33408 > 32768 (above)
- `rwppCornerResponseShort` — a storage-texture input format it needs

All are in the camera capture client (`cameracaptured`) pipelines; the
rendering side (`MercuryPosterEx` and the small-floor device) draws. Every
refusal keeps its reason line — nothing is silenced.

## How to tell which state the GPU is in (the log signals)

from `files/gpu-host.log` / `logcat.txt`, in `files/` of the app:

| signal | meaning |
|---|---|
| `gpu-host: wire 3, region …, features …` | the Vulkan device was created on the small floor — the GPU path is up |
| `surfaces: in place, cached …` | surface sharing is live |
| `the GPU's host is up (…, for selected services)` | `SERVICES` mode: selected services (MercuryPosterEx, CollectionsPoster, cameracaptured) render on the GPU; the rest runs on the CPU |
| `gpu-host: passing on select services` | the same, from the other side |
| `rt-refused-no-device` before the wire line | a refusal before the device existed (probe attempts) — look at the tail: if the wire line came later, the device was found |
| `rt-shared-flushes`, `rt-texture-block-held-bytes-most` (tail) | workload counters — a nonzero draw/flush count means the GPU drew |
| `host signal 9` in `ikernel.log` | the iOS side's end-of-log stop, seen when the session ends — mentioned here only because it looks alarming |

Settings › diagnostics shows "CPU (limited GPU acceleration)" in this state:
that string is the `SERVICES` level, and its label predates the GPU path.

## the test loop

1. Install this branch's APK (same signing key afterwards, so later builds
   install over it).
2. Reproduce the moment (unlock, App Library, gallery, camera), then export
   `files/gpu-host.log`, `files/ikernel.log`, `logcat.txt` and `device.txt`.
3. Compare: the wire line present, the tail counters moving, the refusals in
   the table above (they are expected until those pipelines are implemented),
   and what the screen actually shows.

Never judged from a log alone: what the screen does is the acceptance test.
