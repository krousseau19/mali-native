# Performance defaults

Why the stack behaves as it does by default, and how to go back to the previous behaviour.
`tools/run-bench.sh` measures your own machine (`--repo` for the repository layers):
CPU<->GPU bandwidth per memory type, the cost of copying one 1080p frame, and the
`vkQueueSubmit` time of 16 BC3 2048^2 textures.

## The constraint: CPU reads of GPU memory
libmali offers no memory type that is both HOST_CACHED and HOST_COHERENT (the device tree
declares no IO coherency for the GPU). The HOST_COHERENT type that games, DXVK, vkd3d-proton
and Zink use for upload buffers and swapchains is mapped **uncached**: CPU writes are fast,
CPU reads are several times slower than from normal RAM. Every default below avoids a CPU
read of that memory.

| Default | Why | Back to the previous behaviour |
|---|---|---|
| X11 SHM path (Steam games): swapchain images in HOST_CACHED memory, invalidated before the copy (`wsi/chromeos-shm-cached.patch`) | the CPU copies every presented frame; from cached memory that copy is several times faster | `WSI_SHM_COHERENT=1` |
| BC emulation (uncompressed targets: all BC1–BC7 when `BC_TRANSCODE=0`, plus BC4/5 SNORM and BC6H when `BC_TRANSCODE=1`): decoded on Mali GPU via compute shader (`compat-layer/bc_decode.comp`) | eliminates the `vkQueueSubmit` CPU stall (31 ms -> 0 ms for 16× BC3 2048^2) and handles `DEVICE_LOCAL` source buffers and non-BC → BC `vkCmdCopyImage` | `MALI_COMPAT_BC_GPU_DECODE=0` |
| BC emulation (CPU path / transcoding): each texture's BC source copied to cached RAM before decoding | decoding in place reads the game's uncached upload heap (BC3 2048^2: tens of ms instead of a few) | `MALI_COMPAT_BC_SRC_COPY=0` |
| BC emulation: big textures split into bands of 16 block rows spread over the helper threads | one big texture otherwise keeps one thread busy while the others wait | `MALI_COMPAT_BC_BAND_ROWS=0` |
| BC -> ETC2 transcoding results kept in a disk cache (`compat-layer/bc_cache.inc.c`) | games upload the same textures each time an area loads; a hit is a file copy instead of a transcode inside `vkQueueSubmit` | `MALI_COMPAT_BC_CACHE=0` |
| BC helper threads avoid the biggest core (big.LITTLE, from `cpu_capacity`) | leaves that core to the game; transcoding time unchanged | `MALI_COMPAT_BC_AFFINITY=0` |
| `mali-dxvk` decompresses BC textures (`BC_TRANSCODE=0`, GPU compute decode), `mali-vkd3d` transcodes to ETC2 | GPU decompressing has 0 ms submit stall, transcoding uses ~4x less memory | `MALI_COMPAT_BC_TRANSCODE=0/1` |

## Tried and rejected
- **Two X11 Presents in flight in the SHM presenter**: no difference (`wsi/tests/pacing_test`,
  run-tests `shm-pacing`); the swapchain's presentation thread already decouples the app from
  the X11 Present, and Xwayland on exo completes at vblank.
- **GPU power settings** (`power_policy=always_on`, higher `min_freq`): no effect on submit
  latency.
- **Fast ETC2 encoder (ETC1 modes only)**: faster on random blocks only, no gain on real
  textures, visibly worse gradients.
- **Transcoding BC textures in the background** (outside `vkQueueSubmit`): a first unbounded
  attempt (threads and staging memory) crashed the machine; the disk cache removes the cost
  for textures already seen.
