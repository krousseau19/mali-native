# Performance notes

Measured on Mali-G925-Immortalis / libmali r51p0. Each entry: measurement -> change -> result
-> how to revert. Reproduce with `tools/run-bench.sh` (`--repo` for the repository layers).

## Baseline (`benchmarks/membw`)

| Measurement | Value |
|---|---|
| memcpy RAM -> RAM | ~18 GB/s |
| Type 0 `HOST_VISIBLE\|HOST_COHERENT`: CPU write | 11-20 GB/s |
| Type 0: **CPU read** | **1.4-2.2 GB/s** (mapped uncached) |
| Type 1 `HOST_VISIBLE\|HOST_CACHED` (non-coherent): CPU read | 6.7-17 GB/s (+ invalidate) |
| GPU copies (`vkCmdCopyBuffer`) | ~25 GB/s, any type |
| `vkQueueSubmit` + fence round trip (warm) | ~60-130 us, peaks ~1-2 ms |
| Total RAM traffic ceiling (CPU or GPU) | ~44-50 GB/s |

No memory type is both CACHED and COHERENT (the device tree declares no IO coherency for the
GPU). So **any CPU read of "coherent" GPU memory is slow**, and games (DXVK, vkd3d-proton,
Zink) put their upload buffers and swapchains in that type.

## 1. WSI: SHM images in cached memory (`wsi/chromeos-shm-cached.patch`)
- Games present through the X11 SHM path; the CPU read each frame from type 0: 5.35 ms per
  1080p frame.
- SHM images now in `HOST_CACHED` memory; `present_image()` already invalidated. Earlier
  "zeros" with cached memory came from a missing invalidate, not a missing barrier
  (`wsi/tests/cached_readback_test.c`, negative control `CRT_NO_INVALIDATE=1`).
- 1080p copy 5.35 -> 1.17 ms; vkmark 1080p SHM, 600 frames: CPU time 3.5-5.6 s -> 0.62 s.
- Revert: `WSI_SHM_COHERENT=1`.

## 2. Compat layer: BC source copied to cached RAM
- Skyrim (DXVK) stuttered 350-1000 ms. BC -> ETC2 transcoding runs on the CPU **inside
  vkQueueSubmit** and read BC blocks straight from the game's uncached upload heap:
  BC3 2048^2 decode 80 ms instead of 3 ms.
- Each job first copies its source (sequential memcpy) to a per-thread buffer.
- `tests/perf/bc_upload_perf.cpp` (16 x BC3 2048^2): submit 420 -> 190 ms, identical quality.
  In game: 225 blocks > 30 ms in 11 min, max 794 ms (heat, CPU shared with the game).
- Added: `mali-compat: BC STALL ...` log line for submits blocked > 30 ms.
- Revert: `MALI_COMPAT_BC_SRC_COPY=0`.

## 2b. BC textures split into bands
- A big texture was a single job on one thread while the others waited
  (398 ms for 12 jobs / 22 Mtexels).
- Each texture is split into bands of 16 block rows (64 pixels) spread over all threads.
- 1 x BC3 4096^2: 185 -> 46 ms; 16 x 2048^2: 185 -> 173 ms; identical output.
- Revert: `MALI_COMPAT_BC_BAND_ROWS=0`.
- Still open: moving transcoding out of the blocking path (background or GPU). A first
  background attempt crashed the machine (unbounded threads and staging): must be bounded.
  The disk cache (2c) removes it for textures already seen.

## 2c. Disk cache of transcoded textures (`compat-layer/bc_cache.inc.c`)
- Games upload the same BC textures every time they load an area; each upload was
  transcoded again inside vkQueueSubmit.
- Result kept on disk, keyed by a hash of the BC source; budget 1 GiB for all games (LRU),
  textures >= 256 KiB only, written in the background, data hash checked on read.
- `bc_upload_perf` (16 x BC3 2048^2): 163 ms -> 16 ms once cached (also on the next launch);
  first upload 163 -> ~185 ms (hashing the uncached source). GPU output identical
  (`etc_gpu_test`, run-tests `bc-cache-*`).
- BC helper threads avoid the biggest core (big.LITTLE, from `cpu_capacity`): transcode
  time unchanged (164 vs 165 ms), the core stays free for the game.
- Revert: `MALI_COMPAT_BC_CACHE=0`, `MALI_COMPAT_BC_AFFINITY=0`.

## 3. DRI3 zero-copy for X11 games (opt-in, `MALI_STEAM_DRI3=1`)
- Xwayland glamor on Zink -> libmali + `dmabuf-export/` layer + DRI3 vsync in the WSI layer.
- Test Xwayland: vkmark 1080p 60 -> ~1300 FPS before the presenter fix, ~240 FPS after
  (images returned only on CompleteNotify), FIFO 60 FPS at near-zero CPU.
- In game (Skyrim): zero-copy works but frame rollbacks remain; not enabled by default.
  Details: `dmabuf-export/README.md`.

## Rejected
- **Deeper present queue in the X11 SHM presenter** (2 Presents in flight instead of 1):
  `wsi/tests/pacing_test` (run-tests `shm-pacing`) shows no difference: 12-18 ms frames give
  60 FPS either way, 14-21 ms give 56.8 FPS either way. The swapchain's presentation thread
  already decouples vkQueuePresent from the X11 Present. MAILBOX / IMMEDIATE on that path
  stay at ~60 (vkmark xcb SHM: 60 / 58 / 56): Xwayland on exo completes at vblank. The 16/33 ms
  alternation seen in Retrowave is GPU time > 16.7 ms, not presentation.
- **GPU power settings** (`power_policy=always_on`, `min_freq` 1014 MHz): no effect on warm
  submit latency (~90-130 us in every case).
- **Fast ETC2 (ETC1 modes only)**: 3x faster on random blocks, no gain on realistic content
  (the full encoder already does ~170 Mpix/s/core), worse gradients (48 -> 40 dB).
