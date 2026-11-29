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
  `MALI_FORCE_FIFO`, `MALI_FORCE_PREMULT` and `MALI_ZINK_KOPPER_WAYLAND` used to be on as
  soon as they were set, even to `0`.)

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
  (real Vulkan swapchain). The layer reports `deviceType=CPU` only through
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
- The layer reports BC1..BC7 and creates the images in another format. Each
  `vkCmdCopyBufferToImage` into a BC image is redirected to a layer buffer that is filled at
  `vkQueueSubmit` by decoding the source on the CPU (unified memory: upload buffers are
  readable). Decoder: `bcdec.h`.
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
  file instead of transcoding. 16 x BC3 2048^2: 163 ms -> 16 ms per submit. Bounded by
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
- Limitations (logged once): reading back a BC image, copies between BC and non-BC images,
  non-BC views of BC images.
- Submits blocked > 30 ms are logged as `mali-compat: BC STALL hh:mm:ss X ms, N jobs, M Mtexels`.

### Stability and memory (opt-in, enabled by `mali-vkd3d`)
| Variable | Problem | Fix |
|---|---|---|
| `MALI_COMPAT_HEAP_SIZE_MB=N` | libmali reports all RAM as DEVICE_LOCAL and has no memory budget: games keep too many textures, RAM runs out, GPU OoM | caps the reported heap (and budget) |
| `MALI_COMPAT_MEM_PAD_KB=N` | small GPU over-reads past the end of a buffer fault on Mali (each VkDeviceMemory mapped separately) | hidden tail padding on each allocation (not dedicated/imported/exported) |
| `MALI_COMPAT_CLAMP_NOATT=1` | vkd3d-proton gives attachment-less render passes 65536x65536 x256 layers; libmali's tiler fails (DEVICE_LOST) | area clamped to the largest viewport seen (power of 2, 512..16384), layers so that area x layers <= 2^30 |
| `MALI_COMPAT_INIT_DESCRIPTORS=1` | a never-written storage buffer descriptor reads GPU VA 0 on Mali (fault); zero descriptors are harmless on AMD/NVIDIA | new descriptor sets are pre-filled with the dummy resources (200k descriptors ~1 ms) |
| `MALI_COMPAT_PIPELINE_CACHE=<file>` | libmali has no on-disk shader cache: every pipeline recompiled on each launch | persistent `VkPipelineCache` (3.4 ms -> 0.08 ms per pipeline), saved every 20 s and at exit; delete after a libmali update |
| `MALI_COMPAT_MAX_INFLIGHT=N` | unbounded in-flight submits grow libmali's CSF command pool | throttles to N submits in flight |
| `MALI_COMPAT_FAKE_MULTIVIEWPORT=0` | apps that really use viewport arrays (Blender EEVEE shadows) fault on the faked `multiViewport` | reports the real limit (1 viewport, feature off); default stays faked for DXVK/vkd3d |
| `MALI_COMPAT_ZINK_SAFE=1` | some libmali extensions / Zink paths trigger CSF faults | hides them (host_image_copy, vertex_input_dynamic_state, extended_dynamic_state3, dynamic_rendering, maintenance6...). **Not** for vkd3d-proton, which requires some of them. `MALI_COMPAT_HIDE_EXTS=a,b` = custom list |

### Diagnostics and safety
| Variable | Effect |
|---|---|
| `MALI_COMPAT_FAULT_REPORT=1` | enables `VK_EXT_device_fault`; on the first DEVICE_LOST writes libmali's report (+ position of the address relative to known buffers) to `/tmp/mali-compat-fault.log` |
| `MALI_COMPAT_EXIT_ON_DEVICE_LOST=1` | DEVICE_LOST detected in submits, waits, fence/semaphore queries: kills the process after `MALI_COMPAT_EXIT_DELAY_MS` (3000) instead of running on a dead GPU |
| `MALI_COMPAT_CRASHLOG=1` | SIGSEGV inside `vkCreateGraphicsPipelines` -> `/tmp/mali-compat-crash.log` + faulty SPIR-V `/tmp/mali-crash-*.spv` |
| `MALI_COMPAT_DEBUG_DRAWS=1` | logs abnormal draws / render passes to `/tmp/mali-compat-draws.log` (slow: waits for each submit) |
| `MALI_COMPAT_STALL_MS=N` | logs every `vkQueueSubmit` / GPU wait blocked >= N ms, split into BC work / in-flight throttle / libmali (`stall.inc.c`). `FRAME gap` lines: long intervals between presents. Works in both layer orders: when the WSI layer is above this one (Steam games) its presents arrive as command-buffer-less submits; when it is below (`mali-vk`), `vkQueuePresentKHR` is intercepted (only while this variable is set) |
| `MALI_COMPAT_TRACE=1` | on DEVICE_LOST, writes the pipelines of the last submits to `/tmp/mali-compat-trace.log` and their SPIR-V to `/tmp/mali-trace-spv/<hash>.spv` (`trace.inc.c`) |
| `MALI_COMPAT_SKIP_PIPE=<hash>[,...]` | drops draws/dispatches while a pipeline with that stage hash (from the trace) is bound: bisecting a faulting shader. `MALI_COMPAT_SKIP_ARM_FILE=<path>`: skip only while that file exists (checked every 0.5 s) |
| `MALI_COMPAT_DEFER_DESTROY=1` | experimental, off (`mali-vkd3d` sets 0): destroys/frees objects only once the GPU is past every submit made before the call (`defer.inc.c`). Did not fix the MH Rise fault and coincided with loading freezes. `=2`: only the HANG reports (stuck submits / `vkWaitSemaphores` > 5 s) |
| `MALI_FORCE_FIFO=1` | force FIFO present mode (only when this layer is above the WSI layer: `mali-vk`, not Steam games) |
| `MALI_FORCE_PREMULT=1` | opaque swapchains created as pre-multiplied alpha (same restriction) |
| `MALI_COMPAT_NO_PUSH_DESC=1`, `MALI_COMPAT_NO_AFBC=1` | hide `VK_KHR_push_descriptor` / image compression control |

## Build and tests
```sh
sh compat-layer/build.sh     # -> compat-layer/build/libVkLayer_mali_compat.so (reproducible)
tools/run-tests.sh           # uses build/ if present
```
`build.sh` compiles etcpak (C++, `etcpak/`, BSD-3) into a static archive and links the C layer
with static libstdc++. Files: `mali_compat_layer.c` (main; includes the others),
`bc_emu.inc.c` (BC emulation, memory accounting / heap cap / tail padding, attachment-less
pass clamp, draw diagnostics, fault report), `bc_cache.inc.c` (disk cache of transcoded
textures, xxHash in `xxhash/`), `clip_emu.inc.c` (ClipDistance rewrite), `defer.inc.c`
(deferred destroy, HANG reports), `stall.inc.c` (stall diagnostics), `trace.inc.c`
(pipeline trace / skip), `etc_wrap.cpp` (etcpak wrapper, etcpak expects BGRA).

`tests/` (built and run by `tools/run-tests.sh` unless noted):
`bc/` BC decode bit-exactness, `clip/` ClipDistance emulation (`clip_cli`: offline rewrite
of SPIR-V files, manual), `desc/` unwritten descriptors, `noatt/` attachment-less passes (`cb_test`, `pipe_test`, `fault_test`: libmali memory
measurements, manual), `etc/` ETC2 quality on GPU (`etc_gpu_test`, used by the `bc-cache-*`
tests, needs upstream etcpak), `perf/` BC upload timing (`tools/run-bench.sh`, `bc-cache-speed`).
