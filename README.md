# mali-native

Native Mali GPU acceleration for **[Chard](https://github.com/shadowed1/Chard)** (Arch Linux
chroot on ARM64 Chromebooks): Vulkan, OpenGL (via Mesa Zink), and Steam/Proton run directly
on ChromeOS's proprietary `libmali` (`/dev/mali0`) instead of Venus/virgl virtualization.

Venus/virgl remain the system default; the native stack is only enabled per process through
its wrappers (`mali-vk`, `mali-gl`, `mali-proton`, `mali-dxvk`, `mali-vkd3d`).

> **Add-on for Chard.** Chard provides the chroot, `sommelier`/Xwayland
> ([chardonnay](https://github.com/shadowed1/chardonnay)), audio, Steam ARM64, and
> [bubblepatch](https://github.com/shadowed1/bubblepatch). This repository only adds the
> native Mali stack on top.

## Tested hardware

| | |
|---|---|
| Tested | MediaTek MT8196, **Mali-G925-Immortalis** (CSF), libmali **r51p0**, ChromeOS 16883, Chard 0.50 (Arch, glibc 2.43, Mesa 26) |
| Untested | other Mali Chromebooks |

`libmali` is not shipped here: `tools/install.sh vk` patches a private copy of the host's
`/opt/libmali/libmali.so.*` (fallback `/opt/usr/lib64/libmali.so.[0-9]*`). The loader fixes
(`vk/`) and WSI layer (`wsi/`) are generic; `compat-layer/` workarounds target r51p0 / G925
behaviour.

## How it works

```
Vulkan app ──────────────┐
                         ├─> Vulkan loader ─> WSI layer + compat layer ─> libmali copy ─> /dev/mali0
OpenGL app ─> Mesa Zink ─┘                    (wsi/)      (compat-layer/)                           (vk/)
```
- **vk/**: copies `libmali` + ChromeOS `libc++`, adds `GLIBC_ABI_DT_RELR` (so Arch's glibc can
  `dlopen` it), sets `DT_RUNPATH` (so Steam's pressure-vessel captures it), and writes a
  private ICD JSON in `/usr/local/lib/mali-native/` (Venus stays untouched).
- **wsi/**: adds `VK_KHR_wayland_surface` (DMA-BUF to ChromeOS exo), `VK_KHR_xcb_surface` /
  `VK_KHR_xlib_surface` (MIT-SHM to Xwayland), and `VK_KHR_swapchain` (which `libmali` lacks).
- **compat-layer/**: emulates BC1–BC7 textures and missing Vulkan features for Zink/DXVK/vkd3d,
  clamps driver crash triggers, and logs/exits cleanly on GPU faults.
- Layer order between `wsi` and `compat` follows loader directory order (`VK_LOADER_DEBUG=layer`).
  Both orders work, except `MALI_FORCE_FIFO` requires `compat` above `wsi`.

## Repository layout

### Core Mali stack
| Directory | Content | Installed to |
|---|---|---|
| `vk/` | `libmali` patcher (`install-mali-native.sh`, `add_dt_relr_abi.py`), `mali-vk` wrapper | `/usr/local/lib/mali-native/`, `/usr/local/bin/mali-vk` |
| `wsi/` | Vulkan WSI layer (`Sky1-Linux/vulkan-wsi-layer` + ChromeOS exo patches, prebuilt `.so`) | `/usr/local/lib/mali-native/layers/` |
| `compat-layer/` | `VK_LAYER_mali_compat` (C source, prebuilt `.so`, tests) | `/usr/local/lib/mali-native/layers/` |
| `gl/` | `mali-gl` wrapper (OpenGL/GLES via Zink) | `/usr/local/bin/mali-gl` |

### Optional app integrations
| Directory | Content | Installed to |
|---|---|---|
| `steam/` | Steam launcher, Proton/DXVK/vkd3d wrappers, memory watchdog | `~/test_steam_mali.sh`, `/usr/local/bin/` |
| `lmstudio/` | LM Studio Vulkan runtime (`llama.cpp`) + shims | `~/.lmstudio/`, `~/Applications/` |
| `blender/` | Blender ARM64 build script, Vulkan layer patch, `mali-blender` launcher | `/opt/blender`, `/usr/local/bin/mali-blender` |

### Dev & tools
| Directory | Content | Installed to |
|---|---|---|
| `tools/` | `install.sh`, `run-tests.sh`, `check-installed.sh`, `run-bench.sh`, `promote.sh`, `lib.sh` | — |
| `vkmark/`, `benchmarks/`, `docs/` | `vkmark` build script, benchmarks, performance notes | `~/.local/` (vkmark) |

Each component directory has its own `README.md` with technical details.

## Requirements & installation

Requires [Chard](https://github.com/shadowed1/Chard) Arch with `/dev/mali0` r/w,
`/dev/dma_heap/system` (group `ml-core`, or `/dev/dri/renderD128` / `/dev/udmabuf`),
`/run/chrome/wayland-0`, passwordless `sudo -n`, and ChromeOS libraries under `/opt`.

```sh
# 1. Runtime packages
sudo pacman -S --needed git patchelf python vulkan-icd-loader vulkan-tools mesa mesa-utils \
    xorg-xwayland xorg-xdpyinfo xxhash

# 2. Clone and install prebuilt stack + patched libmali
git clone https://github.com/krousseau19/mali-native.git ~/mali-native && cd ~/mali-native
tools/install.sh all          # installs vk, wsi, compat-layer, gl, steam

# 3. Verify
mali-vk vulkaninfo --summary  # should show Mali + "ARM proprietary"
tools/check-installed.sh
```
Prebuilt layers (`*.so`) are used directly. **After a ChromeOS update** (new `libmali`), run
`tools/install.sh vk` and clear `~/.cache/mali-compat/`.

Optional integrations: `tools/install.sh lmstudio` (`lmstudio/README.md`) and
`tools/install.sh blender` (`blender/README.md`, prompts before building Blender).

## Usage

### Vulkan and OpenGL apps
```sh
mali-vk vulkaninfo --summary          # Mali GPU, driver "ARM proprietary"
mali-vk vkcube --wsi wayland          # Wayland (DMA-BUF to exo)
mali-vk vkcube --wsi xcb              # X11 (MIT-SHM in Xwayland)
mali-gl eglinfo -B                    # OpenGL/GLES via Zink: "zink ... Mali"
mali-gl glxinfo -B                    # X11 GLX via Zink (starts GLX Xwayland if needed)
mali-gl glxgears
mali-gl supertuxkart
```
Without a wrapper, apps keep using Venus/virgl. Under `mali-gl`, Wayland EGL apps present
DMA-BUF directly on exo while X11 EGL/GLX apps run via Zink over MIT-SHM (`mali-gl` starts a
reusable GLX-capable Xwayland session when `$DISPLAY` lacks GLX; `MALI_GL_XWAYLAND=0` disables
it). For `mali-gl firefox`, disable Safe Mode (`toolkit.startup.recent_crashes = 0`) and set
`gfx.webrender.all`, `webgl.force-enabled`, `dom.webgpu.enabled`, and
`gfx.webgpu.ignore-blocklist` in `about:config` if blocklisted by `LIBGL_ALWAYS_SOFTWARE=1`.

### Steam
Requires Steam ARM64 (`~/.local/share/Steam/steamrtarm64/steam`),
`/usr/local/bubblepatch/bin/bwrap` (see `steam/INSTALL-steam.md` if missing), and
**Proton Experimental (ARM64)** in Steam. Launch Steam with:
```sh
~/test_steam_mali.sh      # instead of Chard's usual Steam launcher
```
Steam's UI stays on virgl; games use native Mali. Per-game Steam launch options:

| Game API | Launch option | Path |
|---|---|---|
| Native Vulkan (Linux or Windows) | *(empty)* | libmali directly |
| DirectX 12 | `mali-vkd3d %command%` | vkd3d-proton |
| DirectX 9/10/11 | `mali-dxvk %command%` | DXVK (usually faster) |
| DirectX 9/10/11, OpenGL | `mali-proton %command%` | WineD3D -> Zink (most compatible) |
| Fallback (virgl) | `PROTON_USE_WINED3D=1 %command%` | virgl |

Mouse capture works through Chard's `sommelier` with `--application-id=org.chromium.arc.session.1`
(set by `test_steam_mali.sh`). Logs go to `/tmp/mali-{vkd3d,dxvk,proton}-<AppID>.log`
(`.wmark`, `.mem`), `/tmp/vkd3d-<AppID>.log`, and `/tmp/mali-compat-fault.log`. See `steam/README.md`.

### Blender & LM Studio
- `mali-blender [file.blend]`: EEVEE and UI on Mali Vulkan (Cycles runs on CPU; see `blender/README.md`).
- `~/Applications/lmstudio-mali.sh`: select runtime `llama.cpp-linux-arm64-vulkan-mali` (see `lmstudio/README.md`).

## Main environment variables

Set before a command or in Steam launch options (`VAR=value mali-vkd3d %command%`):

| Variable | Effect |
|---|---|
| `DISABLE_MALI_COMPAT=1` / `DISABLE_WSI_LAYER=1` | disable the compat / WSI layer |
| `MALI_COMPAT_DEBUG=1` | compat layer logs on stderr |
| `MALI_FORCE_FIFO=1` | force FIFO vsync (`mali-vk` only; requires compat above WSI) |
| `MALI_COMPAT_EXIT_ON_DEVICE_LOST=1` | kill process 3 s after a GPU fault (default in game wrappers) |
| `MALI_COMPAT_HEAP_SIZE_MB=N` | reported VRAM size (`mali-vkd3d`: 4096 / 2048 / 1024 on 16 / 8 / 4 GB) |
| `MALI_MEM_PROFILE=small\|medium\|large` | override RAM-based memory profile (`steam/README.md`) |
| `MALI_COMPAT_BC_TRANSCODE=0\|1` | `0`: decompress BC (faster loads); `1`: transcode to ETC2 (~4x less VRAM) |
| `MALI_VKD3D_PSI_FULL=0` | disable the memory-pressure watchdog |
| `MALI_COMPAT_STALL_MS=15` | log submits / waits >= 15 ms (`compat-layer/README.md`) |
| `MALI_COMPAT_FAKE_MULTIVIEWPORT=0` | report real viewport limit (1) instead of 16 (`mali-blender`) |

Full lists: `compat-layer/README.md`, `wsi/README.md`, `steam/README.md`.

## Chard environment & integration

- **Why wrappers instead of global env vars**: Chard's `.bashrc` on `aarch64` exports
  `GALLIUM_DRIVER=virpipe`, `MESA_LOADER_DRIVER_OVERRIDE=virtio_gpu`, `VK_DRIVER_FILES`,
  `VN_DEBUG=vtest`, `VTEST_SOCKET_NAME`, `EGL_PLATFORM=wayland`, and `SDL_VIDEODRIVER=wayland`.
  Exporting Mali variables globally in `chard_sommelier` gets overwritten by `.bashrc` and can
  break other Chard apps; per-process wrappers keep the rest of Chard on virgl/Venus.
- **Apps failing under `virpipe`**: use `mali-gl <app>` (clears `GALLIUM_DRIVER`,
  `VTEST_SOCKET_NAME`, `EGL_PLATFORM=wayland` and selects Zink), not `mali-vk`.
- **Mouse capture**: works both on X11 (via `sommelier -X --application-id=org.chromium.arc.session.1`)
  and in native Wayland Vulkan/Zink apps (via `zaura_surface` in `wsi/`, disable with
  `WSI_WAYLAND_AURA_APP_ID=0`). For apps that still fall back to non-Vulkan/non-Zink Wayland
  without an ARC id, run them on X11 (`SDL_VIDEODRIVER=x11` or `env -u WAYLAND_DISPLAY`).
- **Flatpak**: `chard_flatpak` is not supported (bubblewrap isolates `/dev/mali0` and
  `/usr/local/lib/mali-native` and sets its own graphics environment).

## Known issues

- **GPU faults** in some DX12 games (e.g. Monster Hunter Rise: `TRANSLATION_FAULT` /
  `CS_BUS_FAULT` in specific scenes, root cause unknown). `EXIT_ON_DEVICE_LOST=1` kills the
  process 3 s later instead of letting it exhaust RAM.
- **Texture streaming stutters**: BC decoding/transcoding runs on CPU inside `vkQueueSubmit`
  (`mali-compat: BC STALL ...` when > 30 ms). ETC2 transcode results are cached on disk per
  texture (`mali-dxvk` decompresses by default and skips the cache).
- **Blender**: OpenGL via Zink (`mali-blender --opengl`) fails with `EGL_BAD_MATCH`; use Vulkan.
- **VRAM budget**: `libmali` reports all system RAM as VRAM; keep texture quality modest.
  Only the 16 GB memory profile is hardware-tested.

## Changing a component

```sh
# Build & test dependencies (only needed to recompile or run the full test suite)
sudo pacman -S --needed base-devel cmake ninja meson curl wayland wayland-protocols libdrm \
    libxcb libx11 libxrandr xcb-util xcb-util-keysyms shaderc spirv-tools glslang \
    xorg-xwininfo xorg-xwd
sh vkmark/build-vkmark.sh

sh compat-layer/build.sh       # or wsi/build.sh -> <component>/build/
tools/run-tests.sh             # tests what was just built (--with-pacing, --with-faults)
tools/promote.sh compat-layer  # copy build/ over the tracked .so
git commit -am "..."
tools/install.sh --test compat-layer  # re-tests the committed files, then installs
tools/check-installed.sh
tools/run-bench.sh             # optional: performance measurements (docs/PERFORMANCE.md)
```
Builds are reproducible (same binary each time). Pinned sources (`tools/lib.sh` clones them
to `~/src` when missing): Vulkan-Headers v1.4.304, Sky1-Linux/vulkan-wsi-layer ce919e2,
etcpak 3d716e1 and bcdec 80859ed (compat layer, tests, benchmarks), vkmark 83a128d; xxHash
comes from the `xxhash` package.
Installation history: `/usr/local/lib/mali-native/INSTALL_LOG`.

## Uninstall

```sh
sudo rm -rf /usr/local/lib/mali-native
sudo rm -f /usr/local/bin/mali-vk /usr/local/bin/mali-gl /usr/local/bin/mali-proton \
           /usr/local/bin/mali-vkd3d /usr/local/bin/mali-dxvk
rm -f ~/test_steam_mali.sh; rm -rf ~/.cache/mali-compat
rm -rf ~/.config/mali-native     # per-game overrides (game-<AppID>.env), if you made any
# optional parts
rm -rf ~/.lmstudio/extensions/backends/llama.cpp-linux-arm64-vulkan-mali-* \
       ~/Applications/lmstudio-shims ~/Applications/lmstudio-mali.sh
sudo rm -rf /opt/blender /usr/local/bin/mali-blender; rm -rf ~/src/blender ~/src/blender-build
rm -rf ~/.local/bin/vkmark ~/.local/lib64/vkmark ~/.local/share/vkmark
```
Nothing else is modified: Chard's own files, `/opt` and the Venus ICD are left untouched, and the kernel memory
settings changed by `mali-vkd3d` during a game are restored when it exits.

## Credits

- **[Chard](https://github.com/shadowed1/Chard)** by [shadowed1](https://github.com/shadowed1) and its contributors (GPL-3.0): the
  whole environment this project runs in. In particular, reused or built upon here:
  - the sommelier options of `steam/test_steam_mali.sh` come from Chard's `chard_sommelier.sh`
    (mouse capture through `--application-id=org.chromium.arc.session.1`, credited there to Days);
  - `wsi/chromeos-exo-wayland-pointerlock.patch` (marshalling `zaura_surface.set_application_id`
    directly on native Wayland surfaces for pointer lock) is based on Days' suggestion;
  - Steam ARM64 and [shadowed1/bubblepatch](https://github.com/shadowed1/bubblepatch)
    (the bwrap used by pressure-vessel) are installed by Chard's installer;
    `steam/INSTALL-steam.md` repeats those steps from Chard's `Arch/chariot.sh`.
- [Sky1-Linux](https://github.com/Sky1-Linux): vulkan-wsi-layer fork and the vk-compat-layer
  idea behind `compat-layer/`.

## License

MIT (`LICENSE`) for the code of this repository. No Chard code is included. Third-party code
keeps its own license:

- `wsi/`: patches for [Sky1-Linux/vulkan-wsi-layer](https://github.com/Sky1-Linux/vulkan-wsi-layer) (MIT, fork of Arm's vulkan-wsi-layer).
- The prebuilt `compat-layer/libVkLayer_mali_compat.so` contains code of
  [bcdec](https://github.com/iOrange/bcdec) (MIT / public domain),
  [etcpak](https://github.com/wolfpld/etcpak) (BSD-3-Clause) and
  [xxHash](https://github.com/Cyan4973/xxHash) (BSD-2-Clause). Their sources are not stored
  here: `compat-layer/build.sh` clones bcdec and etcpak at pinned commits, xxHash is the
  `xxhash` package.
- `tools/install.sh lmstudio` builds llama.cpp's Vulkan backend from [llama.cpp](https://github.com/ggml-org/llama.cpp) (MIT); nothing of it is stored here.
- libmali and libc++ come from the user's ChromeOS, sommelier and bwrap from the user's Chard
  installation; they are not distributed here.
