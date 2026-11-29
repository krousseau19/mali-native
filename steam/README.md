# steam/ — Steam ARM64 and Proton games on native Mali

Steam ARM64 is installed by [Chard](https://github.com/shadowed1/Chard) (see `INSTALL-steam.md`
if it is missing). `tools/install.sh steam` then installs:

| File | Installed to | Role |
|---|---|---|
| `test_steam_mali.sh` | `~/test_steam_mali.sh` | Steam launcher with the native Mali Vulkan stack |
| `mali-vkd3d` | `/usr/local/bin/` | DX12 wrapper (vkd3d-proton) |
| `mali-dxvk` | `/usr/local/bin/` | DX9-11 wrapper (DXVK) |
| `mali-proton` | `/usr/local/bin/` | DX9-11 / OpenGL wrapper through WineD3D + Zink |
| `mali-wrapper-common.sh` | `/usr/local/lib/mali-native/` | part shared by the three wrappers (per-game `.env` file, Steam layers removed, Mali ICD, DXVK/vkd3d memory and log defaults), sourced by them |
| `mali-game-guard.sh` | `/usr/local/lib/mali-native/` | memory watchdog + kernel settings, sourced by the wrappers |
| `mali-mem-profile.sh` | `/usr/local/lib/mali-native/` | memory defaults chosen from the machine's RAM (4/8/16 GB) |
| `mali-pad-access.sh` | `/usr/local/lib/mali-native/` | controller access for Steam Input, started by `test_steam_mali.sh` |
| `make-sommelier-gaming.py` | -> `/usr/local/bin/sommelier-gaming` | patched copy of Chard's sommelier (mouse capture) |

Used from Chard as is: `/usr/local/bin/sommelier` (built from [shadowed1/chardonnay](https://github.com/shadowed1/chardonnay))
and `/usr/local/bubblepatch/bin/bwrap` ([shadowed1/bubblepatch](https://github.com/shadowed1/bubblepatch)).

## `test_steam_mali.sh`
Starts Xwayland through `sommelier-gaming` (falls back to `sommelier`) with the gaming options
of Chard's `chard_sommelier.sh` (`--fullscreen-mode=plain --direct-scale --stable-scaling`,
`--application-id=org.chromium.arc.session.1` for mouse capture...), then Steam:
- Vulkan = native Mali for everything Steam starts (`VK_DRIVER_FILES`, layer path); Steam's
  own UI (CEF, GLX) keeps virgl (`GALLIUM_DRIVER=virpipe`, `VTEST_SOCKET_NAME`).
- pressure-vessel: `PRESSURE_VESSEL_BWRAP=/usr/local/bubblepatch/bin/bwrap` and
  `PRESSURE_VESSEL_FILESYSTEMS_RW` for the virgl and Wayland sockets. `/dev/mali0`,
  `/dev/dma_heap` and `/usr/local/lib/mali-native` reach the container automatically
  (libmali uses RUNPATH, see `../vk/README.md`).
- Steam's Fossilize Vulkan layer is disabled (breaks the WSI layer's surfaces:
  `VK_ERROR_OUT_OF_HOST_MEMORY` in `vkCreateSwapchainKHR`).
- `LD_PRELOAD=libpng16.so.16`: the publicbeta client's `steamui.so` exports an embedded libpng
  1.6.37 that interposes the system libpng (SIGSEGV in `png_create_info_struct`).
- `WAYLAND_DISPLAY=wayland-0` (sommelier sets an invalid `.`).
- `MALI_STEAM_DRI3=1`: experimental Xwayland glamor on Zink/libmali, see `../dmabuf-export/`.
- Controllers: starts `mali-pad-access.sh` for as long as Steam runs (log
  `/tmp/mali-pad-access.log`, `MALI_STEAM_PAD_ACCESS=0` disables it). Steam Input creates a
  virtual gamepad through `/dev/uinput` and Wine reads it through `/dev/input/eventN`; on
  ChromeOS both are 0660 nodes of host groups (258, 222) the chroot user is not in, so Steam
  logged `Couldn't initialize virtual gamepad: Couldn't open /dev/uinput for writing` and games
  saw no controller. The script adds an ACL `u:<uid>:rw` on `/dev/uinput` and on each Steam
  virtual pad as it appears (Steam recreates it at every game launch). `/dev` is the host's
  devtmpfs: the ACLs are on ChromeOS's nodes and vanish with them (pad removed, reboot).
  The real controller is read by Steam through hidraw, opened up by Chard's `chard_hidraw`.

**sommelier-gaming**: Chard's sommelier sends the window application id
`org.chromium.arc.session.1` and overwrites it with `org.chromium.guest_os.termina.xprop.*`
before the first commit; exo then refuses pointer lock. `make-sommelier-gaming.py` retargets
one branch in `sl_update_application_id()` so the first id is kept. It locates the code by
symbol (sommelier is not stripped) and refuses to patch an unexpected layout. Also enable
`chrome://flags/#exo-pointer-lock`.

## Launch options
| Game | Option |
|---|---|
| native Vulkan | *(empty)* |
| DX12 | `mali-vkd3d %command%` |
| DX9/10/11 via DXVK | `mali-dxvk %command%` |
| DX9/10/11, OpenGL via WineD3D -> Zink | `mali-proton %command%` |

Variables go before the wrapper: `MALI_COMPAT_HEAP_SIZE_MB=3072 mali-vkd3d %command%`.
Or, without touching Steam (works while Steam runs): put shell assignments in
`~/.config/mali-native/game-<AppID>.env`; all three wrappers read it at launch and its
values win over the launch options (`MALI_GAME_ENV_FILE=<file>` picks another file).

### `mali-vkd3d` (DX12)
- Unsets Valve's Vulkan layers and Fossilize, keeps `VTEST_SOCKET_NAME` (Wine's
  `explorer.exe` still uses virgl; without it the game window never appears).
- Keeps DXVK's `dxgi.dll`: vkd3d-proton creates swapchains only through DXVK's
  `IDXGIVkSwapChainFactory`.
- `VKD3D_FEATURE_LEVEL=12_0` (vkd3d-proton caps Mali at 11_0).
- Enables in the compat layer: `FAKE_TEXEL_ALIGN`, `FAKE_ROBUSTNESS2`,
  `EMULATE_CLIP` (also reports clip/cull distances), `EMULATE_BC` + `BC_TRANSCODE`, `CLAMP_NOATT`, `INIT_DESCRIPTORS`,
  `FAULT_REPORT`, `EXIT_ON_DEVICE_LOST`, `CRASHLOG`, `HEAP_SIZE_MB` from the memory profile
  (+ DXVK `dxgi.maxDeviceMemory`), `MEM_PAD_KB=256`, `MAX_INFLIGHT=3`, pipeline cache
  `~/.cache/mali-compat/pipelines-<AppID>.bin` (`MALI_COMPAT_PIPELINE_CACHE=0` disables).
  `MALI_COMPAT_ZINK_SAFE=0` (vkd3d-proton needs dynamic rendering / maintenance6).
  See `../compat-layer/README.md`; each one can be overridden in the launch options.
- `WSI_NO_WAYLAND_BYPASS=1` (the bypass window gets no input).
- No `PROTON_LOG` (some DRM layers produce GBs of `+seh` logs);
  `WINEDEBUG=err+all,fixme-all,warn+dxgi`, `VKD3D_DEBUG=warn`.
- Memory watchdog with kernel settings (below).
- Log: `/tmp/mali-vkd3d-<AppID>.log` (+ `.mem`, `.wmark`; previous run kept as `*.prev`).

### `mali-dxvk` (DX9-11)
Separate script since 2026-11-28 (it used to be a symlink to `mali-vkd3d` and inherited its
DX12 workarounds). Same base as `mali-vkd3d` (Valve layers / Fossilize removed,
`FEX_DISKCACHE=0`, `WSI_NO_WAYLAND_BYPASS=1`, `ZINK_SAFE=0`, memory profile + DXVK
`dxgi.maxDeviceMemory`, `MEM_PAD_KB=256`, pipeline cache, memory watchdog with kernel
settings), with these differences:
- `MAX_INFLIGHT=0`: DXVK limits its own frames in flight and makes 2-3 submits per frame;
  the cap of 3 made the CPU wait for the GPU mid-frame (Retrowave: frame-time spikes).
- `BC_TRANSCODE=0`: BC textures are decompressed (several times faster than the ETC2
  transcoder, Retrowave load stalls 100-450 ms -> 35-107 ms) but use ~4x the memory.
  Texture-heavy games (Skyrim SE): `MALI_COMPAT_BC_TRANSCODE=1 mali-dxvk %command%`.
- None of the vkd3d-proton-only workarounds (`VKD3D_FEATURE_LEVEL`, `FAKE_TEXEL_ALIGN`,
  `INIT_DESCRIPTORS`). Kept: `FAKE_ROBUSTNESS2` (DXVK requires robustBufferAccess2 too:
  without it dxgi finds no adapter and the game crashes at start) and `CLAMP_NOATT`.
- Log: `/tmp/mali-dxvk-<AppID>.log` (+ `.mem`, `.wmark`, `*.prev`).
- Frame-time spikes: `MALI_COMPAT_STALL_MS=15 mali-dxvk %command%` logs each long frame with
  the time spent in the layer / waiting for the GPU / elsewhere. With vsync at 60 Hz, a GPU
  frame slightly above 16.7 ms is shown for 33 ms: lower the resolution or cap with
  `DXVK_FRAME_RATE=30` (a divisor of 60) for even frame times.

### `mali-proton`
WineD3D (`PROTON_USE_WINED3D=1`) -> OpenGL 4.5 -> Zink -> libmali, no virgl.
`MALI_COMPAT_ZINK_SAFE=1`, `MAX_INFLIGHT=3`, `EXIT_ON_DEVICE_LOST=1`, `ZINK_HANG_ABORT=1`,
`ZINK_DEBUG=quiet,noreorder,nobgc,nopc,norp,nogeneral,noshobj,flushsync` (Zink async paths
caused CSF faults; without `flushsync` Zink can pile up hundreds of batch states and freeze the
system on Unity/DX11 startup). Memory watchdog in PSI-only mode, kernel settings untouched.

## Memory watchdog (`mali-game-guard.sh`)
Why: kbase allocates GPU memory without direct reclaim. With ChromeOS's small free-memory
reserve, large GPU allocation bursts fail ("couldn't handle the OoM event", GPU page faults)
while zram is still mostly free; a game left running on a dead GPU can fill the RAM and take
the whole Chromebook down.

| Variable (launch options) | Default (`mali-vkd3d` / `mali-proton`) | Effect |
|---|---|---|
| `MALI_VKD3D_WATERMARK` | 200 / untouched | `vm.watermark_scale_factor` during the game (0 = don't touch) |
| `MALI_VKD3D_MIN_FREE_KB` | profile / untouched | `vm.min_free_kbytes` during the game (0 = don't touch) |
| `MALI_VKD3D_PSI_FULL` | 40 | kill the game when `/proc/pressure/memory` "full avg10" >= N % (0 = off)... |
| `MALI_VKD3D_PSI_SECS` | 5 | ... for N consecutive seconds |
| `MALI_VKD3D_MINFREE_MB` | profile / 0 | kill below this MemAvailable (compensated for the raised reserve) |
| `MALI_VKD3D_HARDFLOOR_MB` | 0 | kill below this raw MemAvailable (0 = off) |

**Memory profile** (`mali-mem-profile.sh`), chosen from the total RAM; any value set in the
launch options wins:

| Profile | RAM (MemTotal) | `MALI_COMPAT_HEAP_SIZE_MB` | `MALI_VKD3D_MINFREE_MB` | `MALI_VKD3D_MIN_FREE_KB` |
|---|---|---|---|---|
| large | >= 11 GiB (16 GB models) | 4096 | 1200 | 262144 |
| medium | >= 5 GiB (8 GB, 6 GB) | 2048 | 800 | 131072 |
| small | < 5 GiB (4 GB) | 1024 | 500 | 65536 |

"large" holds the values tuned on the 16 GB reference machine; medium/small are scaled down
and not yet tested on real hardware. `MALI_MEM_PROFILE=small|medium|large` forces one. The
chosen profile is logged in `<log>.wmark`. PSI and the watermark factor (a fraction of RAM)
are the same for all.

Kernel settings are changed with `sudo -n` and restored when the game exits. The originals are
saved in `/tmp/mali-vkd3d.sysctl-orig` first; if a previous run was killed before restoring
them, the next run restores them. Tested by `tools/run-tests.sh` (`guard-*`).

## Logs
| File | Content |
|---|---|
| `/tmp/mali-vkd3d-<AppID>.log`, `/tmp/mali-dxvk-<AppID>.log` | game stderr: Wine, DXVK, `mali-compat:` lines (BC STALL, warnings, EXIT_ON_DEVICE_LOST). `mali-proton` does not redirect stderr (Steam console) |
| `<log>.wmark` (also `/tmp/mali-proton-<AppID>.log.wmark`) | memory profile, kernel settings changes, `WATCHDOG` kill reason |
| `<log>.mem` | MemAvailable, free, swap, PSI every 5 s |
| `/tmp/vkd3d-<AppID>.log` | vkd3d-proton |
| `/tmp/mali-compat-fault.log`, `/tmp/mali-compat-crash.log` | GPU fault report, shader compiler crash |
| kernel | `sudo dmesg` / host `/proc/1/root/var/log/messages` (`mali` lines: CS faults, page faults) |

## Tools
- `d3d12test/`: minimal D3D12 program (device creation, feature level, BC format support)
  run through Proton + `mali-vkd3d` without starting a game:
  `steam/d3d12test/run.sh <AppID of any installed Proton game>` (Steam must be running).
- `memmon.sh <exe pattern> <out.csv> [seconds]`: per-second system memory + the game's CPU
  (RssAnon) vs GPU (`/dev/mali0` mappings) memory, top mappings in `<out>-maps.txt`.

## Notes per game type
- Monster Hunter Rise (DX12): playable with `mali-vkd3d`; GPU faults in some scenes (see main
  README, known issues). MH Rise writes its own shader cache on a clean exit: quit from the game menu.
- Skyrim SE (DX11): ~45 FPS with `mali-dxvk`; stutters while streaming terrain = BC transcode
  (`BC STALL` lines).
- Unity / DX11 games via `mali-proton` (Megabonk, The Long Drive...): need the WSI
  `swapchain_mutable_format` fix (included).
