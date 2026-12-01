# mali-native

Native Mali GPU acceleration for **[Chard](https://github.com/shadowed1/Chard)** (by [shadowed1](https://github.com/shadowed1)),
the Linux chroot for ChromeOS, on ARM64 Chromebooks (Chard Arch): Vulkan, OpenGL (Zink) and Windows games through Steam/Proton (DXVK,
vkd3d-proton, WineD3D) run directly on ChromeOS's proprietary libmali driver
(`/dev/mali0`), not through Venus/virgl virtualization.

Nothing replaces the default: Venus/virgl stay the system default and the native stack is
used only by programs started through the wrappers (`mali-vk`, `mali-gl`, `mali-proton`, ...).

> **This is an add-on, not a replacement for Chard.** Chard does all the groundwork: the
> chroot, its sommelier/Xwayland integration ([chardonnay](https://github.com/shadowed1/chardonnay)),
> audio, mouse capture, Steam ARM64 installation and the patched bwrap
> ([bubblepatch](https://github.com/shadowed1/bubblepatch)). This repository only adds the
> native Mali GPU stack on top of it. All credit for Chard goes to shadowed1 and its
> contributors (see **Credits**).

## Tested hardware

| | |
|---|---|
| Tested | MediaTek MT8196, **Mali-G925-Immortalis** (CSF), libmali **r51p0**, ChromeOS 16883, Chard 0.50 (Arch, glibc 2.43, Mesa 26) |
| Untested | any other Mali Chromebook |

libmali is **not** shipped in this repository: `tools/install.sh vk` makes a patched copy of
the machine's own `/opt/libmali/libmali.so.*`, so it always matches the local GPU and
ChromeOS version. The loading fixes (vk/) and the WSI layer (wsi/) are generic. Most
workarounds in `compat-layer/` target behaviour measured on r51p0 / G925 (missing features,
driver crashes) and may be unnecessary, or need adjusting, with another GPU or libmali version.
Check with `tools/run-tests.sh` first.

## How it works

```
Vulkan app ──────────────┐
                         ├─> Vulkan loader ─> WSI layer + compat layer ─> libmali copy ─> /dev/mali0
OpenGL app ─> Mesa Zink ─┘                    (wsi/)      (compat-layer/)                           (vk/)
```
The loader orders implicit layers by directory listing order, so the order between the WSI
and compat layers is **not fixed** (`VK_LOADER_DEBUG=layer` shows it). On the reference
machine: with `mali-vk` the compat layer is above the WSI layer; inside Steam's
pressure-vessel container (all Steam games), which copies the manifests under new names,
the WSI layer is above. The compat layer works in both orders, except that `MALI_FORCE_FIFO`
only applies when it is above the WSI layer.
Arch's `VK_LAYER_MESA_device_select` (system-wide implicit layer) is also in the chain.
- WSI layer: Wayland/X11 surfaces and swapchains (libmali only has headless surfaces).
- compat layer: features that Zink, DXVK and vkd3d-proton require but libmali lacks, BC
  texture emulation, workarounds for driver crashes, safety (exit on GPU fault).
- ChromeOS libmali cannot be loaded by Arch's glibc as is and has no Wayland/X11 surface
  support. `vk/` patches a private copy, `wsi/` adds the window system support.
- The ICD and the layers live in `/usr/local/lib/mali-native/` and are **never** registered
  system-wide. The wrappers set `VK_DRIVER_FILES` / `VK_ADD_IMPLICIT_LAYER_PATH` for one process.

## Repository layout

| Directory | Content | Installed to |
|---|---|---|
| `vk/` | libmali patcher (`install-mali-native.sh`, `add_dt_relr_abi.py`), `mali-vk` wrapper | `/usr/local/lib/mali-native/`, `/usr/local/bin/mali-vk` |
| `wsi/` | Vulkan WSI layer: Sky1-Linux/vulkan-wsi-layer + ChromeOS exo patches, prebuilt `.so` | `/usr/local/lib/mali-native/layers/` |
| `compat-layer/` | `VK_LAYER_mali_compat` (C source, prebuilt `.so`, tests) | `/usr/local/lib/mali-native/layers/` |
| `gl/` | `mali-gl` wrapper (OpenGL/GLES via Zink) | `/usr/local/bin/mali-gl` |
| `steam/` | Steam launcher, game wrappers, memory watchdog, bwrap | `~/test_steam_mali.sh`, `/usr/local/bin/` |
| `lmstudio/` | LM Studio Vulkan runtime (llama.cpp) + shims | `~/.lmstudio/`, `~/Applications/` |
| `blender/` | Blender ARM64 build script, Vulkan layer patch, `mali-blender` launcher | `/opt/blender`, `/usr/local/bin/mali-blender` |
| `vkmark/` | build script for a fixed vkmark (needed by the tests) | `~/.local/` |
| `tools/` | `install.sh`, `run-tests.sh`, `check-installed.sh`, `run-bench.sh`, `promote.sh`, `lib.sh` (pinned sources) | — |
| `benchmarks/`, `docs/` | benchmark sources (`tools/run-bench.sh`), why the performance defaults are what they are | — |

Each component directory has its own `README.md` with the technical details.

## Quick start: complete setup

What a new user does, in order. Steam ARM64 is installed by Chard's installer, not by this
repository; Proton is installed from Steam (step 4).

1. Chromebook in developer mode with [Chard](https://github.com/shadowed1/Chard) **Arch** installed (it provides
   Steam ARM64 and bubblepatch).
2. Runtime packages, clone, and install: the commands in **Installation** below
   (`tools/install.sh all`).
3. Check that Chard installed Steam ARM64 (`~/.local/share/Steam/steamrtarm64/steam`) and
   bubblepatch (`/usr/local/bubblepatch/bin/bwrap`); if not, see `steam/INSTALL-steam.md`.
4. Start Steam with `~/test_steam_mali.sh` (from now on, always this launcher), install
   **Proton Experimental (ARM64)** and set it as the compatibility tool for Windows games.
5. For each Windows game, set its launch option once (Steam > game > Properties >
   Launch options): `mali-vkd3d %command%` (DX12), `mali-dxvk %command%` or
   `mali-proton %command%` (DX9-11, try DXVK first, WineD3D if it fails). Native Vulkan games
   need nothing. Table in **Usage > Steam**.
6. Optional: `tools/install.sh lmstudio` (`lmstudio/README.md`), `tools/install.sh blender`
   (`blender/README.md`; asks before building Blender, which takes 1-2 hours).

## Requirements

- ARM64 Chromebook with a Mali GPU, developer mode, [Chard](https://github.com/shadowed1/Chard) Arch installed (it provides the
  chroot, `sommelier`, Xwayland, Steam ARM64 and `/usr/local/bubblepatch/bin/bwrap`).
- In the chroot: `/dev/mali0` read/write, `/dev/dma_heap/system` (group `ml-core`, or
  `/dev/dri/renderD128` on MediaTek kernels without `/dev/dma_heap`),
  `/run/chrome/wayland-0` (exo), passwordless `sudo -n`, ChromeOS files under `/opt`
  (`/opt/libmali/libmali.so.*`, `/opt/usr/lib64/libc++.so.1.0`, `libc++abi.so.1.0`).
- For games: Steam ARM64 (from Chard) and Proton Experimental (ARM64).

## Installation

```sh
# 1. Runtime packages
sudo pacman -S --needed git patchelf python vulkan-icd-loader vulkan-tools mesa mesa-utils \
    xorg-xwayland xorg-xdpyinfo xxhash

# 2. Repository
git clone https://github.com/krousseau19/mali-native.git ~/mali-native && cd ~/mali-native

# 3. Install libmali (patched copy of /opt) and the prebuilt stack
tools/install.sh all          # refuses only if files are uncommitted

# 4. Quick check
mali-vk vulkaninfo --summary  # should show Mali + "ARM proprietary"
tools/check-installed.sh      # installed system == repository?
```
The prebuilt layers (`*.so`) are used as is. To rebuild them from source or run the full
test suite (including `vkmark`), see **Changing a component** below.

**After a ChromeOS update** (new libmali): `tools/install.sh vk`, then
delete `~/.cache/mali-compat/` (pipeline caches).

## Usage

### Vulkan and OpenGL apps
```sh
mali-vk vulkaninfo --summary          # should show the Mali GPU, driver "ARM proprietary"
mali-vk vkcube --wsi wayland          # native Wayland window (DMA-BUF on exo)
mali-vk vkcube --wsi xcb              # X11 app inside its Xwayland window (SHM)
mali-gl eglinfo -B                    # OpenGL/GLES through Zink: renderer "zink ... Mali"
mali-gl glxinfo -B                    # X11 GLX through Zink (starts GLX Xwayland if needed)
mali-gl glxgears
mali-gl supertuxkart
```
Without a wrapper everything keeps using Venus/virgl. Wayland EGL apps present DMA-BUF
directly on exo, while X11 EGL and GLX apps (`glxgears`, SDL2/3, Qt, emulators...) run via
Zink over MIT-SHM (`mali-gl` automatically starts and reuses a session GLX-capable Xwayland
when `$DISPLAY` lacks GLX and clears conflicting defaults like `EGL_PLATFORM=wayland`;
`MALI_GL_XWAYLAND=0` disables the Xwayland fallback). `mali-gl firefox` runs WebRender,
WebGL and WebGPU on Mali: make sure Safe Mode / Troubleshoot Mode is off (or reset
`toolkit.startup.recent_crashes` to `0`) and, if acceleration or WebGPU remain blocklisted
by `mesa/software-unknown` (`LIBGL_ALWAYS_SOFTWARE=1`), enable `gfx.webrender.all`,
`webgl.force-enabled`, `dom.webgpu.enabled`, and `gfx.webgpu.ignore-blocklist` in
`about:config`.

### Steam
```sh
~/test_steam_mali.sh      # instead of Chard's usual Steam launcher
```
Vulkan is then the native Mali driver for every game (the Steam UI keeps virgl). Per-game
launch options (Steam > game > Properties > Launch options):

| Game API | Launch option | Path |
|---|---|---|
| Native Vulkan (Linux or Windows) | *(empty)* | libmali directly |
| DirectX 12 | `mali-vkd3d %command%` | vkd3d-proton |
| DirectX 9/10/11 | `mali-dxvk %command%` | DXVK (often faster) |
| DirectX 9/10/11, OpenGL | `mali-proton %command%` | WineD3D -> Zink (most compatible) |
| Fallback (old behaviour) | `PROTON_USE_WINED3D=1 %command%` | virgl |

Mouse capture in games works through Chard's `sommelier` with
`--application-id=org.chromium.arc.session.1` (set by `test_steam_mali.sh`).

The wrappers write logs to `/tmp`: `mali-vkd3d-<AppID>.log` / `mali-dxvk-<AppID>.log` (game
stderr, layer messages), `.log.wmark` (watchdog / kernel settings), `.log.mem` (memory every 5 s),
`vkd3d-<AppID>.log`, `mali-compat-fault.log` (GPU fault report). `mali-proton` only writes
`mali-proton-<AppID>.log.wmark` / `.log.mem` (game stderr stays in Steam's console).
Details and all options: `steam/README.md`.

### Blender
`mali-blender [file.blend]`: Blender on the Mali GPU (Vulkan). EEVEE and the UI use the GPU;
Cycles always renders on the CPU (no Cycles backend exists for Mali). See `blender/README.md`.

### LM Studio
`~/Applications/lmstudio-mali.sh`, then select the runtime
`llama.cpp-linux-arm64-vulkan-mali` (see `lmstudio/README.md`).

## Main environment variables

Set them before the command or in the Steam launch options (`VAR=value mali-vkd3d %command%`).

| Variable | Effect |
|---|---|
| `DISABLE_MALI_COMPAT=1` / `DISABLE_WSI_LAYER=1` | disable the compat / WSI layer |
| `MALI_COMPAT_DEBUG=1` | compat layer log on stderr |
| `MALI_FORCE_FIFO=1` | force vsync (FIFO present mode); `mali-vk` apps only, no effect in Steam games (see "How it works") |
| `MALI_COMPAT_EXIT_ON_DEVICE_LOST=1` | kill the process 3 s after a GPU fault (default in game wrappers) |
| `MALI_COMPAT_HEAP_SIZE_MB=N` | VRAM size reported to games (`mali-vkd3d`: 4096 / 2048 / 1024 on 16 / 8 / 4 GB machines) |
| `MALI_MEM_PROFILE=small\|medium\|large` | force the memory profile (default: from the RAM size, see `steam/README.md`) |
| `MALI_COMPAT_BC_TRANSCODE=0` | with `mali-vkd3d`: BC textures decompressed instead of transcoded to ETC2 (more memory) |
| `MALI_VKD3D_PSI_FULL=0` | disable the memory-pressure watchdog |
| `DXVK_HUD=fps,frametimes` | DXVK overlay (with `mali-dxvk`) |
| `MALI_COMPAT_BC_TRANSCODE=1` | with `mali-dxvk`: BC textures transcoded to ETC2 (4x less memory, slower loading; for texture-heavy games) |
| `MALI_COMPAT_STALL_MS=15` | log submits / GPU waits blocked >= 15 ms and where the time went (see `compat-layer/README.md`) |
| `MALI_COMPAT_FAKE_MULTIVIEWPORT=0` | report the real viewport limit (1) instead of 16 (set by `mali-blender`) |

Full lists: `compat-layer/README.md` (layer), `wsi/README.md` (WSI), `steam/README.md` (wrappers).

## Chard environment & integration

- **Why wrappers instead of global env vars**: Chard's `.bashrc` on `aarch64` exports
  `GALLIUM_DRIVER=virpipe`, `MESA_LOADER_DRIVER_OVERRIDE=virtio_gpu`, `VK_DRIVER_FILES`,
  `VN_DEBUG=vtest`, `VTEST_SOCKET_NAME`, `EGL_PLATFORM=wayland`, and `SDL_VIDEODRIVER=wayland`.
  Exporting Mali variables globally in `chard_sommelier` gets overwritten when `.bashrc` is
  sourced and can break other Chard apps; using `mali-vk` / `mali-gl` per process keeps the
  rest of Chard on virgl/Venus.
- **Apps failing under `virpipe`**: use `mali-gl <app>` (which unsets `GALLIUM_DRIVER`,
  `VTEST_SOCKET_NAME`, and `EGL_PLATFORM=wayland` and selects Zink), not `mali-vk`.
- **Mouse capture outside Steam**: native Wayland apps talk directly to `/run/chrome/wayland-0`
  without `sommelier`, so ChromeOS exo refuses pointer lock. Games needing mouse capture under
  `mali-gl` or `mali-vk` should run on X11 (e.g. `SDL_VIDEODRIVER=x11 mali-gl <app>`).
- **Flatpak**: `chard_flatpak` is not supported (bubblewrap isolates `/dev/mali0` and
  `/usr/local/lib/mali-native` and sets its own graphics environment).

## Known issues

- **GPU faults** in some DX12 games (e.g. Monster Hunter Rise: `TRANSLATION_FAULT` reported
  by the ADC, `CS_BUS_FAULT` in the kernel log). In MH Rise the fault depends on the scene
  being loaded (one save location crashes on "Continue"); none of the compat-layer
  workarounds tried changed it. Root cause unknown. The game is killed cleanly 3 s later
  instead of filling the RAM.
- **Texture streaming stutters** (DX9-12 games): BC textures are decoded/transcoded on the CPU
  inside `vkQueueSubmit`. Lines `mali-compat: BC STALL ...` in the game log list blocks > 30 ms.
  Transcoded textures are cached on disk, so a texture already seen (same area, next launch)
  no longer stalls (`mali-dxvk` decompresses by default and does not use the cache).
- **Blender**: OpenGL via Zink (`mali-blender --opengl`) fails with `EGL_BAD_MATCH`; Vulkan works.
- libmali reports all system RAM as VRAM and has no memory budget: keep texture quality
  modest; the wrappers cap the reported heap and watch memory pressure. Memory defaults
  scale with the RAM size; only the 16 GB values are tested on real hardware.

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
