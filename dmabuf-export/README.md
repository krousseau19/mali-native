# dmabuf-export/ — VK_LAYER_MALI_dmabuf_export (experimental, off by default)

Goal: **zero-copy presentation for X11 games**. Chard's Xwayland has no DRI3 (glamor runs on
virgl, or no glamor at all for Steam), so games present through a CPU copy (SHM). Running
Xwayland's glamor on Zink -> libmali gives DRI3, but libmali **never exports** dma-bufs
(import only) and re-imports AFBC only for some formats.

> Status: zero-copy works, but some games (Skyrim) show frame **rollbacks**, probably between
> Xwayland and exo (window buffers recycled without synchronization; Xwayland assumes implicit
> sync). Steam therefore starts with the SHM copy by default.

## What the layer does (only when `MALI_DMABUF_EXPORT=1`)
- Reports DMA_BUF as *exportable* where libmali says *importable* (images, buffers).
- `vkAllocateMemory` with DMA_BUF export: allocates the dma-buf from `/dev/dma_heap/system`
  and imports it.
- DMA_BUF imports: fixes the memory type (libmali imports only into type 1, HOST_CACHED) and
  keeps a copy of the fd, returned by `vkGetMemoryFdKHR` (libmali cannot).
- Only the **LINEAR** modifier is offered for shared images (otherwise glamor exports AFBC and
  re-imports it as LINEAR -> too small -> GPU fault). `MALI_DMABUF_EXPORT_ALL_MODIFIERS=1`
  disables this (debug), `MALI_DMABUF_EXPORT_DEBUG=1` logs.

## With Steam
```sh
MALI_STEAM_DRI3=1 ~/test_steam_mali.sh      # close Steam first
```
Only Steam's Xwayland runs glamor/Zink/libmali (`ZINK_DEBUG=quiet,sync`: these dma-bufs carry
no implicit fences). Steam itself then uses software GL (with glamor, GLX exists and Steam's GL
clients broke over DRI3). Games (`mali-vkd3d`, `mali-dxvk`, `mali-proton`) pick DRI3
automatically (the WSI layer tries DRI3 before SHM). Risk: a GPU fault in Xwayland closes all
of Steam's X windows.

The WSI DRI3 presenter changes (vsync, image release on CompleteNotify) are in
`../wsi/chromeos-dri3-vsync.patch`. vkmark 1920x1200 DRI3: FIFO 60 FPS, MAILBOX ~240 FPS
(vs 60 with the SHM path).

## Test
```sh
sh dmabuf-export/build.sh
dmabuf-export/test-xwayland-zink.sh &          # separate test Xwayland (display :N)
DISPLAY=:N mali-vk vkmark --winsys xcb -s 1920x1080
tools/run-tests.sh --with-dri3                 # automatic version
```
`gbm_test.c`: `gbm_bo_create_with_modifiers2(LINEAR)` check. `gbm_bo_create` without modifiers
still fails (Zink asks for OPAQUE_FD with OPTIMAL tiling); Xwayland always passes modifiers.
