# wsi/ — Vulkan WSI layer for ChromeOS exo

`VK_LAYER_window_system_integration`: [Sky1-Linux/vulkan-wsi-layer](https://github.com/Sky1-Linux/vulkan-wsi-layer)
(a fork of Arm's vulkan-wsi-layer for libmali / mali_kbase) at commit `ce919e2`, plus the
patches in this directory. It implements `VK_KHR_wayland_surface`, `VK_KHR_xcb_surface`,
`VK_KHR_xlib_surface` and `VK_KHR_swapchain` on top of libmali, which has none of them.

## Presentation paths
| App | Path | Notes |
|---|---|---|
| Wayland | swapchain images allocated in `/dev/dma_heap/system`, sent to exo (`/run/chrome/wayland-0`) with `zwp_linux_dmabuf_v1` | zero-copy |
| X11 (default) | "Wayland bypass": the layer opens its own Wayland surface on exo and presents dma-bufs there | zero-copy, but that window gets **no keyboard/mouse input** |
| X11, `WSI_NO_WAYLAND_BYPASS=1` | MIT-SHM: CPU copy of each frame into the app's Xwayland window | used by the game wrappers |
| X11 with DRI3 | DRI3/Present pixmaps from dma-bufs | only when Xwayland offers DRI3 (`MALI_STEAM_DRI3=1`, see `../dmabuf-export/`) |

## Patches (applied in this order by `build.sh`)
1. **`chromeos-exo-wl-compositor-v3.patch`**
   - exo only offers `wl_compositor` v3: bind `min(version, 4)` and use `wl_surface_damage`
     instead of `damage_buffer` below v4 (the bypass failed with "invalid version for global
     wl_compositor").
   - Release build without `-Werror` (GCC 16 + recent Vulkan headers).
   - Wayland anti-freeze: `minImageCount` 3 (exo holds scanout buffers), a real monotonic
     100 ms deadline in `wait_next_frame_event()` (input events no longer reset the timeout).
   - ARGB/ABGR presented as XRGB/XBGR on Wayland (no transparent windows; `WSI_ALLOW_TRANSPARENT=1`).
   - Full `VK_KHR_swapchain_mutable_format` (fixes Zink "SRGB framebuffer unsupported" white
     screens/freezes with Unity and DX11-via-WineD3D games).
   - X11 SHM presenter: private XCB connection, put-image + flush **before** FIFO pacing,
     drift-free `sleep_until` pacing only in FIFO, single-threaded `memcpy` copy, lock released
     during present; quiet log level by default.
2. **`chromeos-exo-mailbox.patch`** — real MAILBOX on exo. Committing every frame made exo
   promote the window to a hardware overlay and hold each buffer until vblank, capping
   MAILBOX at 60 FPS. Now at most one commit per exo frame callback (newer frames replace the
   pending one, the replaced image goes straight back to the app; forced commit after 100 ms
   without a callback), and 6 images in MAILBOX. vkmark: 6004 -> 13017.
3. **`chromeos-shm-cached.patch`** — SHM path images in `HOST_CACHED` memory (+ invalidate)
   instead of uncached coherent memory: 1080p frame copy 5.35 -> 1.17 ms. Test:
   `tests/cached_readback_test.c` (fails without the invalidate, `CRT_NO_INVALIDATE=1`).
4. **`chromeos-dri3-vsync.patch`** — DRI3 presenter: FIFO/vsync through PresentCompleteNotify
   on a private special-event queue (the original code consumed the app's X events), images
   returned to the app only after their CompleteNotify, 2 presents queued in FIFO, real X
   error logged for `DRI3PixmapFromBuffers`.
5. **`chromeos-maint1-present-mode-init.patch`** — swapchain_maintenance1 compared present
   modes with an uninitialised value (Blender).
6. **`chromeos-x11-resize-suboptimal.patch`** — the X11 swapchain never reported a swapchain
   whose extent differs from the window: Skyrim at 1280x800 fullscreen under Wine got a 1x1
   swapchain for a 1920x1200 window (transparent window). Like Mesa's X11 WSI,
   `vkQueuePresentKHR` now returns `VK_SUBOPTIMAL_KHR` while the window size differs from the
   swapchain extent (geometry polled without blocking, at most every 250 ms), so the app
   recreates it; it stops after 3 swapchains with the same mismatch (no recreate loop).
   Tests: `tests/pacing_test ... resize|tiny`.

## Environment variables
| Variable | Effect |
|---|---|
| `DISABLE_WSI_LAYER=1` | disable the layer |
| `WSI_NO_WAYLAND_BYPASS=1` | X11: no bypass window (DRI3 if available, else SHM) |
| `WSI_SHM_COHERENT=1` | SHM images in uncached coherent memory (old behaviour) |
| `WSI_X11_RESIZE_CHECK=0` | do not report `VK_SUBOPTIMAL_KHR` when the X window size differs from the swapchain extent (`chromeos-x11-resize-suboptimal.patch`: Wine fullscreen at a lower resolution than the screen gave a transparent window) |
| `WSI_SHM_VSYNC`, `WSI_SHM_NO_PRESENT` | SHM presenter pacing / Present extension tweaks |
| `WSI_WAYLAND_LEGACY_MAILBOX=1` | commit every frame (old MAILBOX) |
| `WSI_WAYLAND_MAILBOX_IMAGES=N` | minimum MAILBOX images (2..16, default 6) |
| `WSI_DRI3_VSYNC=0\|1` | force DRI3 vsync off/on |
| `WSI_DRI3_DRAIN_APP_EVENTS=1` | old Sky1 behaviour (reads the app's X event queue) |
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
