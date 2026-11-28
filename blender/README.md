# Blender on the Mali GPU

There is no official Blender build for Linux ARM64 (and none on Flathub or Arch Linux ARM),
so Blender is built from source against the system libraries and installed to `/opt/blender`.
It runs on the Mali GPU through Blender's **Vulkan** backend.

| File | Role |
|---|---|
| `build-blender.sh` | clone, patch, configure and build Blender (default 5.3.0), install to `/opt/blender` |
| `blender-mali-vk-layers.patch` | lets Blender load the WSI and `mali_compat` layers (see below) |
| `mali-blender` | launcher, installed to `/usr/local/bin/` |

## Install

```sh
tools/install.sh blender      # installs mali-blender; if /opt/blender is missing, ASKS before building
sh blender/build-blender.sh   # (re)build directly, optionally: sh blender/build-blender.sh <version>
```
The build takes **1-2 hours** on 8 cores (`ninja -j6`, `JOBS=N` to change it, to stay within
16 GB of RAM) and about 15 GB of disk (`~/src/blender`, `~/src/blender-build`). The package
list is at the top of `build-blender.sh`. `blender` is not part of `tools/install.sh all`.

## Usage

```sh
mali-blender [file.blend]     # Vulkan on the Mali GPU (default)
mali-blender --opengl         # OpenGL via Zink (currently fails: EGL_BAD_MATCH)
mali-blender -b file.blend -f 1   # command-line render
```

## What runs on the GPU

- **EEVEE** (viewport and final render) and the whole UI: Mali GPU, Vulkan.
- **Cycles: CPU only.** Its GPU backends are CUDA/OptiX, HIP, oneAPI and Metal; none exists
  for Mali (no OpenCL in ChromeOS libmali, no Vulkan backend in Cycles). Choosing
  "GPU Compute" silently falls back to the CPU.
- F12 with EEVEE shows an empty (checkerboard) window until every sample is done
  (Party Tug demo, 1080p, 64 samples: ~75 s).

## Fixes needed

- Blender sets `VK_LOADER_LAYERS_DISABLE=~implicit~` and only allows Khronos/AMD/Intel/NV/Mesa
  layers, which dropped the WSI layer (libmali has no Wayland/X11 surfaces):
  `blender-mali-vk-layers.patch` adds our layers to the allowlist.
- WSI layer: `VK_EXT_swapchain_maintenance1` compared present modes with an uninitialised
  value -> `VK_ERROR_INITIALIZATION_FAILED` (`wsi/chromeos-maint1-present-mode-init.patch`).
- The compat layer fakes `multiViewport` for DXVK/vkd3d. EEVEE then renders shadows through
  viewport arrays and faults (`DATA_INVALID_FAULT`, `VK_ERROR_DEVICE_LOST`).
  `mali-blender` sets `MALI_COMPAT_FAKE_MULTIVIEWPORT=0`.

## Disabled in this build

Not packaged for Arch Linux ARM: USD/Hydra, MaterialX, Embree, OpenImageDenoise;
OpenTimelineIO (system version has an API mismatch); the man page (CMake 4.5 issue).
