# wsi/ — Vulkan WSI layer for ChromeOS exo

`VK_LAYER_window_system_integration`: [Sky1-Linux/vulkan-wsi-layer](https://github.com/Sky1-Linux/vulkan-wsi-layer)
(a fork of Arm's vulkan-wsi-layer for libmali / mali_kbase) at commit `ce919e2`, plus the
patches in this directory. It implements `VK_KHR_wayland_surface`, `VK_KHR_xcb_surface`,
`VK_KHR_xlib_surface` and `VK_KHR_swapchain` on top of libmali, which has none of them.

ChromeOS's `libmali` only exposes `VK_EXT_headless_surface` (no Wayland/X11 swapchains), and
`libminigbm` is not a Vulkan WSI layer — neither can replace `wsi/`, which also adds ChromeOS
`exo` support, MAILBOX throttling, XRGB opacity, and Xwayland MIT-SHM.

## Presentation paths
| App | Path | Notes |
|---|---|---|
| Wayland | swapchain images allocated in `/dev/dma_heap/system` (fallback: `mediatek-drm` GEM on `/dev/dri/renderD*` or `/dev/udmabuf`), sent to exo (`/run/chrome/wayland-0`) with `zwp_linux_dmabuf_v1` | DMA-BUF |
| X11 | MIT-SHM: CPU copy of each frame into the app's Xwayland window | used by all X11 apps and game wrappers |

## Patches (applied in this order by `build.sh`)
1. **`chromeos-exo-wsi.patch`**
   - Release build without `-Werror` (GCC 16 + recent Vulkan headers).
   - Wayland anti-freeze: `minImageCount` 3 (exo holds scanout buffers) and a monotonic
     100 ms deadline in `wait_next_frame_event()` (input events no longer reset the timeout).
   - ARGB/ABGR presented as XRGB/XBGR on Wayland (`WSI_ALLOW_TRANSPARENT=1` restores alpha).
   - Full `VK_KHR_swapchain_mutable_format` (needed by Zink/WineD3D for SRGB framebuffers).
   - X11 SHM presenter: private XCB connection, X11 Present for FIFO/vsync (60 Hz hardware
     vblank) and uncapped `ShmPutImage` for `IMMEDIATE`/`MAILBOX`, single-threaded `memcpy`,
     quiet logs by default.
2. **`chromeos-exo-mailbox.patch`** — real MAILBOX on exo. Committing every frame made exo
   promote the window to a hardware overlay and hold each buffer until vblank, capping
   MAILBOX at 60 FPS. Now at most one commit per exo frame callback (newer frames replace the
   pending one, the replaced image goes straight back to the app; forced commit after 100 ms
   without a callback), and 6 images in MAILBOX (vkmark about 2x faster).
3. **`chromeos-shm-cached.patch`** — SHM path images in `HOST_CACHED` memory (+ invalidate)
   instead of uncached coherent memory: the per-frame CPU copy is several times faster. Test:
   `tests/cached_readback_test.c` (fails without the invalidate, `CRT_NO_INVALIDATE=1`).
4. **`chromeos-maint1-present-mode-init.patch`** — `VK_EXT_swapchain_maintenance1`: present
   modes given at swapchain creation were compared with an uninitialised value ("present
   modes incompatible", `VK_ERROR_INITIALIZATION_FAILED` with Blender's Vulkan backend).
5. **`chromeos-alloc-fallback.patch`** — DMA-BUF allocator fallback + X11 SHM / teardown fixes:
   falls back to `mediatek-drm` GEM (`DRM_IOCTL_MTK_GEM_CREATE` on `/dev/dri/renderD*`) or
   `/dev/udmabuf` when `/dev/dma_heap/system` is missing (ChromeOS 5.15 MediaTek); forces X11
   swapchains to always use MIT-SHM directly without opening a DMA-BUF allocator (no Wayland
   bypass or DRI3); guards `m_page_flip_semaphore.post()` with `m_thread_sem_defined` in
   `x11::swapchain::~swapchain()` (fixes glibc `tpp.c:83` core dump on early init failure)
   and frees `m_wsi_allocator`.
6. **`chromeos-exo-wayland-pointerlock.patch`** — native Wayland pointer lock on exo (idea by
   Days): binds ChromeOS `zaura_shell` (v5) in `wsi/wayland/surface.cpp` and calls
   `zaura_surface.set_application_id("org.chromium.arc.session.1")` on
   `vkCreateWaylandSurfaceKHR` (exo denies pointer lock without an ARC application id). Done
   directly in `wsi/` instead of routing Wayland apps through `sommelier`'s Wayland proxy
   (without `-X`), because `sommelier`'s Wayland proxy distorts/breaks native Wayland clients
   on ChromeOS. Disabled with `WSI_WAYLAND_AURA_APP_ID=0`.
7. **`chromeos-present-wait.patch`** — implements `VK_KHR_present_wait` (`vkWaitForPresentKHR`)
   on top of the layer's existing `VK_KHR_present_id` tracking (`wsi_ext_present_id`) using a
   mutex + condition variable signaled on presentation completion or swapchain error/teardown.
   Enables `vkd3d-proton`'s low-latency frame pacing (`Ensure maximum latency of N frames with
   KHR_present_wait`). Test: `wsi/tests/present_wait_test.c`.
8. **`chromeos-maint1-khr-alias.patch`** — exposes the ratified `VK_KHR_surface_maintenance1`
   and `VK_KHR_swapchain_maintenance1` (`vkReleaseSwapchainImagesKHR`) promotions alongside the
   existing `EXT` extensions (identical structs and `sType` values in the Vulkan specification).

## Environment variables
| Variable | Effect |
|---|---|
| `DISABLE_WSI_LAYER=1` | disable the layer |
| `WSI_ALLOCATOR` | `auto` (default: `dma_heap` -> `mtk_gem` -> `udmabuf`), `dma_heap`, `mtk_gem`, `udmabuf`, or `none` |
| `WSI_SHM_COHERENT=1` | SHM images in uncached coherent memory (old behaviour) |
| `WSI_SHM_VSYNC`, `WSI_SHM_NO_PRESENT` | SHM presenter pacing / Present extension tweaks |
| `WSI_WAYLAND_LEGACY_MAILBOX=1` | commit every frame (old MAILBOX) |
| `WSI_WAYLAND_MAILBOX_IMAGES=N` | minimum MAILBOX images (2..16, default 6) |
| `WSI_WAYLAND_AURA_APP_ID` | ARC app id set via `zaura_surface` on Wayland (default `org.chromium.arc.session.1`; `0` disables) |
| `WSI_ALLOW_TRANSPARENT=1` | keep alpha in Wayland/SHM presentation |
| `WSI_PROF=1` | per-second counters on stderr (presents, commits, frame callbacks...) |
| `VULKAN_WSI_DEBUG_LEVEL=0..3` | layer log level (0 by default) |

## Build / install
```sh
sh wsi/build.sh                  # clones vulkan-wsi-layer @ ce919e2 + Vulkan-Headers v1.4.304 -> wsi/build/
tools/run-tests.sh               # tests the build
tools/promote.sh wsi && git commit -am "..." && tools/install.sh wsi
```
The build is reproducible (`-ffile-prefix-map`): same binary as the committed `.so`.
