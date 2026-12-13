# compat-layer/ — VK_LAYER_mali_compat

A Vulkan layer between the apps (Zink, DXVK, vkd3d-proton) and libmali. It reports features
that these translators require but libmali r51p0 does not have, emulates them, and works
around driver crashes observed on the Mali-G925. Inspired by Sky1-Linux's
`sky1-gpu-support` vk-compat-layer.

- Installed in `/usr/local/lib/mali-native/layers/` as an implicit layer, loaded only through
  `mali-vk` / `mali-gl` / the Steam wrappers. `DISABLE_MALI_COMPAT=1` turns it off.
- Without any variable it only does the Zink part (robustness2, DRM node, small fixes). The
  game features are opt-in and enabled by `mali-vkd3d` / `mali-proton` (see `../steam/`).
- Messages go to stderr with the prefix `mali-compat:` (game wrappers redirect them to
  `/tmp/mali-vkd3d-<AppID>.log`). `MALI_COMPAT_DEBUG=1` adds verbose logging.
- On/off variables all follow one rule: a value starting with `1` turns the option on, `0`
  turns it off, anything else (or unset) keeps the default. (`MALI_COMPAT_DEBUG`,
  `MALI_FORCE_FIFO` and `MALI_ZINK_KOPPER_WAYLAND` used to be on as soon as they were set,
  even to `0`.)

## Features

### OpenGL via Zink (always on)
- **`VK_EXT_robustness2` / `nullDescriptor`** (required by Zink in Mesa 25+): reported as
  supported, stripped from `vkCreateDevice`; NULL descriptors and vertex buffers are replaced
  by small zero-filled dummy resources (buffer, buffer view, 1x1 image, sampler) in
  descriptor updates, templates, push descriptors and `vkCmdBindVertexBuffers*`.
- **`VK_EXT_physical_device_drm`**: reported with the `/dev/dri/renderD*` numbers (kbase has
  no DRM node of its own).
- `fillModeNonSolid` / `polygonMode` clamped to FILL, `multiViewport` clamped to 1,
  unsupported clip/cull distance features removed, vertex attribute divisor properties fixed:
  enough for Zink / WineD3D to create full OpenGL 4.5 contexts.
- **Zink Kopper on exo** (`MALI_ZINK_KOPPER_WAYLAND=1`, set by `mali-gl`): exo has no
  `wl_drm`/dmabuf feedback v4, so Mesa EGL falls back to its swrast Wayland path; with
  `LIBGL_ALWAYS_SOFTWARE=1 MESA_LOADER_DRIVER_OVERRIDE=zink` that path keeps Zink + Kopper
  (real Vulkan swapchain). Only when both `MALI_ZINK_KOPPER_WAYLAND=1` and
  `LIBGL_ALWAYS_SOFTWARE=1` are set, the layer reports `deviceType=CPU` through
  `vkGetPhysicalDeviceProperties` (1.0) to pass Zink's device check, and the real
  `INTEGRATED_GPU` elsewhere.

### Required by DXVK / vkd3d-proton (opt-in)
- `VK_EXT_vertex_attribute_divisor` (libmali only has the KHR name) and zero divisors
  (`divisor 0` -> `UINT32_MAX`, same result).
- `MALI_COMPAT_FAKE_TEXEL_ALIGN=1`: reports `storageTexelBufferOffsetSingleTexelAlignment`
  (libmali needs 64 bytes; misaligned views are counted in a log warning).
- `MALI_COMPAT_FAKE_ROBUSTNESS2=1`: reports `robustBufferAccess2/robustImageAccess2` and
  enables core `robustBufferAccess` instead.
- `MALI_COMPAT_FAKE_CLIPCULL=1`: reports `shaderClipDistance/CullDistance` (DXVK refuses the
  GPU otherwise).
- **`MALI_COMPAT_EMULATE_CLIP=1`**: libmali crashes (SIGSEGV) compiling any SPIR-V using
  `BuiltIn ClipDistance`. Shaders are rewritten at pipeline creation: ClipDistance becomes a
  varying (Location 24+) and the fragment shader discards pixels with a negative distance
  (a minimal FS is added to depth-only pipelines). CullDistance is ignored. Not handled:
  ClipDistance inside a `gl_PerVertex` block (glslang style; vkd3d-proton does not use it).

### BC texture emulation (`MALI_COMPAT_EMULATE_BC=1`)
Mali has no BCn (`textureCompressionBC = false`), which DXVK and DX12 games require.
- The layer reports BC1..BC7 and creates the images in another format.
  - **`MALI_COMPAT_BC_GPU_DECODE=1`** (default for every uncompressed BC target: all BC1–BC7
    when `BC_TRANSCODE=0`, plus `BC4_SNORM`/`BC5_SNORM`/`BC6H` when `BC_TRANSCODE=1`):
    `vkCmdCopyBufferToImage(2)` and non-BC → BC `vkCmdCopyImage(2)` dispatch a bit-exact Mali
    compute shader (`bc_decode.comp`, via `VK_KHR_push_descriptor`) into a 256B-aligned staging
    slice and copy to the image, preserving AFBC (no `STORAGE_BIT` added to images) and any
    bound compute state. Works on `DEVICE_LOCAL` source buffers with 0 ms CPU stall in
    `vkQueueSubmit`. `MALI_COMPAT_BC_GPU_DECODE=0` falls back to CPU decode (`bcdec.h`, compiled
    with `-fsigned-char` so `BC4_SNORM`/`BC5_SNORM` sign-extend properly on ARM64); command
    buffers that already used compute push descriptors also fall back to CPU decode automatically.
  - Otherwise (`BC_TRANSCODE=1` or CPU fallback): `vkCmdCopyBufferToImage` is redirected to a
    layer staging buffer filled at `vkQueueSubmit` by decoding/transcoding the source on the CPU
    (unified memory: upload buffers are readable). Decoder: `bcdec.h`.
- `MALI_COMPAT_BC_TRANSCODE=1` (default in `mali-vkd3d`): transcoded to Mali-native
  compressed formats with etcpak instead of decompressed (same 4x4 blocks, ~4x less memory):
  BC1 -> ETC2 RGB, BC1A/BC2/BC3/BC7 -> ETC2 RGBA, BC4 -> EAC R11, BC5 -> EAC RG11.
  BC4/5 SNORM and BC6H stay uncompressed (R8/RG8/RGBA16F). Quality vs reference BC decode:
  ETC2 RGB 39 dB, RGBA 41-46 dB, EAC 51-60 dB.
- Work is spread over `MALI_COMPAT_BC_THREADS` threads (default: cores - 2) in bands of
  `MALI_COMPAT_BC_BAND_ROWS` block rows (16; 0 = one job per texture). Each band's source is
  first copied to cached RAM (`MALI_COMPAT_BC_SRC_COPY=0` disables; the app's upload heap is
  uncached, decoding in place is ~25x slower).
- Transcoded textures are kept in a disk cache shared by all games
  (`$XDG_CACHE_HOME/mali-compat/etc2`, default `~/.cache/...`; `bc_cache.inc.c`): when a game
  uploads the same texture again (next load of an area, next launch), the submit copies the
  file instead of transcoding (about 10x faster). Bounded by
  `MALI_COMPAT_BC_CACHE_MB` (1024, all games together, least recently used removed first);
  only textures whose BC source is >= `MALI_COMPAT_BC_CACHE_MIN_KB` (256). Entries are written
  by one low-priority background thread (never waited for), keyed by a 128-bit hash of the
  source + layout, checked by a data hash on read (a bad file is a miss).
  `MALI_COMPAT_BC_CACHE_DIR=<dir>` gives one game its own folder and budget (e.g. in
  `~/.config/mali-native/game-<AppID>.env`). `MALI_COMPAT_BC_CACHE=0` disables it. Game log: `mali-compat: BC CACHE ... hits, ... misses`
  (once a minute while loading). Delete the folder after changing the transcoder.
- On CPUs with cores of different sizes (`/sys/.../cpu_capacity`), the helper threads avoid
  the most powerful core(s), left to the game's own threads; this process only, nothing
  system-wide. `MALI_COMPAT_BC_AFFINITY=0` disables it.
- Limitations (logged once): reading back a BC image, BC → non-BC image copies (non-BC → BC
  copies are decoded on GPU when `BC_GPU_DECODE=1` and `BC_TRANSCODE=0`), non-BC views of BC images.
- Submits blocked > 30 ms are logged as `mali-compat: BC STALL hh:mm:ss X ms, N jobs, M Mtexels`.

### Stability and memory (opt-in, enabled by `mali-vkd3d`)
| Variable | Problem | Fix |
|---|---|---|
| `MALI_COMPAT_HEAP_SIZE_MB=N` | libmali reports all RAM as DEVICE_LOCAL and has no memory budget: games keep too many textures, RAM runs out, GPU OoM | caps the reported heap (and budget) |
| `MALI_COMPAT_MEM_PAD_KB=N` | small GPU over-reads past the end of a buffer fault on Mali (each VkDeviceMemory mapped separately) | hidden tail padding on each allocation (not dedicated/imported/exported) |
| `MALI_COMPAT_CLAMP_NOATT=1` | vkd3d-proton gives attachment-less render passes 65536x65536 x256 layers; libmali's tiler fails (DEVICE_LOST) | area clamped to the largest viewport seen (power of 2, 512..16384), layers so that area x layers <= 2^30 |
| `MALI_COMPAT_INIT_DESCRIPTORS=1` | a never-written storage buffer descriptor reads GPU VA 0 on Mali (fault); zero descriptors are harmless on AMD/NVIDIA | new descriptor sets are pre-filled with the dummy resources (200k descriptors ~1 ms) |
| `MALI_COMPAT_PIPELINE_CACHE=<file>` | libmali has no on-disk shader cache: every pipeline recompiled on each launch | persistent `VkPipelineCache` (a cached pipeline is created ~40x faster), saved every 20 s and at exit; delete after a libmali update |
| `MALI_COMPAT_MAX_INFLIGHT=N` | unbounded in-flight submits grow libmali's CSF command pool | throttles to N submits in flight (up to 32; piggybacks the throttle fence onto submits with `VK_NULL_HANDLE` to avoid extra empty submits) |
| `MALI_COMPAT_FAKE_MULTIVIEWPORT=0` | apps that really use viewport arrays (Blender EEVEE shadows) fault on the faked `multiViewport` | reports the real limit (1 viewport, feature off); default stays faked for DXVK/vkd3d |
| `MALI_COMPAT_ZINK_SAFE=1` | some libmali extensions / Zink paths trigger CSF faults | hides them (host_image_copy, vertex_input_dynamic_state, extended_dynamic_state3, dynamic_rendering, maintenance6...). **Not** for vkd3d-proton, which requires some of them. |

### Diagnostics and safety
| Variable | Effect |
|---|---|
| `MALI_COMPAT_FAULT_REPORT=1` | enables `VK_EXT_device_fault`; on the first DEVICE_LOST writes libmali's report (faulting addresses, vendor fault codes) to `/tmp/mali-compat-fault.log` |
| `MALI_COMPAT_FAKE_CACHED_COHERENT=1` | advertises `HOST_CACHED` on the `HOST_COHERENT` memory type (required by vkd3d-proton >= 3.2); with `MALI_COMPAT_DEBUG=1`, `MEM` reports log coherent-type allocation counts/bytes |
| `MALI_COMPAT_EXIT_ON_DEVICE_LOST=1` | DEVICE_LOST detected in submits, waits, fence/semaphore queries: kills the process after `MALI_COMPAT_EXIT_DELAY_MS` (3000) instead of running on a dead GPU |
| `MALI_COMPAT_CRASHLOG=1` | SIGSEGV inside `vkCreateGraphicsPipelines` -> `/tmp/mali-compat-crash.log` + faulty SPIR-V `/tmp/mali-crash-*.spv` |
| `MALI_COMPAT_STALL_MS=N` | logs every `vkQueueSubmit` / GPU wait blocked >= N ms, split into BC work / in-flight throttle / libmali (`stall.inc.c`). `FRAME gap` lines: long intervals between presents. Works in both layer orders: when the WSI layer is above this one (Steam games) its presents arrive as command-buffer-less submits; when it is below (`mali-vk`), `vkQueuePresentKHR` is intercepted (only while this variable is set) |
| `MALI_FORCE_FIFO=1` | force FIFO present mode (only when this layer is above the WSI layer: `mali-vk`, not Steam games) |

## Build and tests
```sh
sh compat-layer/build.sh     # -> compat-layer/build/libVkLayer_mali_compat.so (reproducible)
tools/run-tests.sh           # uses build/ if present
```
`build.sh` compiles etcpak's ETC2/EAC encoder (C++, BSD-3, upstream `3d716e1` cloned by
`tools/lib.sh`) into a static archive and links the C layer with static libstdc++. Also
needed: bcdec (`80859ed`, cloned the same way) and the `xxhash` package (header only). Files: `mali_compat_layer.c` (main; includes the others),
`bc_emu.inc.c` (BC emulation, memory accounting / heap cap / tail padding),
`bc_gpu.inc.c` + `bc_decode.comp` (GPU compute BC1–BC7 decoder),
`bc_cache.inc.c` (disk cache of transcoded textures, xxHash), `u64map.inc.c`
(hash map), `noatt.inc.c` (attachment-less pass clamp), `fault.inc.c` (GPU fault report),
`clip_emu.inc.c` (ClipDistance rewrite), `stall.inc.c` (stall diagnostics), `etc_wrap.cpp`
(etcpak wrapper, etcpak expects BGRA).

`tests/` (built and run by `tools/run-tests.sh` unless noted):
`bc/` BC decode bit-exactness, `clip/` ClipDistance emulation, `desc/` unwritten descriptors,
`noatt/` attachment-less passes (also the deliberate GPU faults of `--with-faults`), `etc/`
ETC2 quality on GPU (`etc_gpu_test`, used by the `bc-cache-*` tests), `perf/` BC upload timing (`tools/run-bench.sh`, `bc-cache-speed`).
