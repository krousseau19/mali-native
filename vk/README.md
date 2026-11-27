# vk/ — native libmali Vulkan ICD in Chard

## Problem
- Chard's default Vulkan driver is Mesa Venus over virglrenderer (`virtio_icd.json`): heavy
  compute workloads can fault the GPU inside `virgl_render_server`, and virtualization adds latency.
- Yet Chard can reach the real driver: `/dev/mali0` is accessible, `/dev/dma_heap/system` is
  usable through the `ml-core` group, and ChromeOS's `/opt/libmali/libmali.so.*` is a full
  Vulkan ICD (with dma-buf import, external fd memory, DRM format modifiers).
- Two obstacles:
  1. **Loading**: ChromeOS builds libmali, libc++ and libc++abi with `DT_RELR` relocations
     but without the `GLIBC_ABI_DT_RELR` version dependency that upstream glibc (>= 2.36,
     Arch) requires, so `dlopen` fails.
  2. **Display**: libmali only exposes `VK_KHR_surface` and `VK_EXT_headless_surface`
     (no Wayland/X11 surfaces). Solved by the WSI layer (`../wsi/`).

## What `install-mali-native.sh` does
Run it through `tools/install.sh vk` (also after each ChromeOS update). `/opt` is never modified.
1. Copies `/opt/libmali/libmali.so.*`, `/opt/usr/lib64/libc++.so.1.0` and `libc++abi.so.1.0`
   to `/usr/local/lib/mali-native/` (+ `.so.0` / `.so.1` symlinks).
2. Sets `DT_RUNPATH=$ORIGIN:/usr/local/lib/mali-native` (patchelf) so libmali finds its own
   libc++ without `LD_LIBRARY_PATH`. RUNPATH (not RPATH) is required for Steam's
   pressure-vessel (`capsule-capture-libs`) to import the ICD and its dependencies into the
   game container automatically.
3. `add_dt_relr_abi.py`: adds the string `GLIBC_ABI_DT_RELR` to `.dynstr` and the matching
   Vernaux entry under `libc.so.6` in `.gnu.version_r` (existing version indexes unchanged),
   then updates `DT_STRTAB`, `DT_STRSZ`, `DT_VERNEED` and the section headers.
4. Writes `mali_icd.json` (pointing to the copied libmali) in the same private directory,
   **not** in `/usr/share/vulkan/icd.d/`, so Venus stays the default.
5. Installs the `mali-vk` wrapper.

## `mali-vk`
Runs one command with:
```
VK_DRIVER_FILES=VK_ICD_FILENAMES=/usr/local/lib/mali-native/mali_icd.json
VK_ADD_IMPLICIT_LAYER_PATH=/usr/local/lib/mali-native/layers   (WSI + compat layers)
unset VN_DEBUG
```
The layers must be *implicit*: the Vulkan loader only exposes a layer's instance extensions
(`VK_KHR_wayland_surface`, ...) in `vkEnumerateInstanceExtensionProperties` for implicit
layers. Adding the directory per process keeps them invisible to Venus.

## Check
```sh
vulkaninfo --summary | grep -E "deviceName|driverName"          # Venus (default, unchanged)
mali-vk vulkaninfo --summary | grep -E "deviceName|driverName"  # Mali, ARM proprietary driver
mali-vk vkcube --wsi wayland
```
