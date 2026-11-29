# mali-wrapper-common.sh -- sourced by mali-vkd3d / mali-dxvk / mali-proton (not executable).
# The part the three game wrappers share. Sourcing it:
#   - reads the per-game overrides file,
#   - removes Steam's own Vulkan layers / FEX disk cache,
#   - selects the native Mali ICD and layers.
# Each wrapper then sets its own defaults; mali_dx_defaults and mali_run_game below are
# used by the DXVK / vkd3d-proton wrappers (mali-dxvk, mali-vkd3d).

# Per-game overrides without touching Steam's launch options:
# ~/.config/mali-native/game-<AppID>.env (shell assignments, e.g. MALI_COMPAT_MAX_INFLIGHT=0),
# or MALI_GAME_ENV_FILE=<file>. Values set there win over the launch options (every default
# below and in the wrappers is ${VAR:-default}).
GAME_ENV="${MALI_GAME_ENV_FILE:-$HOME/.config/mali-native/game-${SteamGameId:-none}.env}"
if [ -r "$GAME_ENV" ]; then
    set -a; . "$GAME_ENV"; set +a
fi

unset VN_DEBUG
# Strip Steam/Proton ARM64 Valve layers (VK_LAYER_VALVE_rpo, VK_LAYER_VALVE_fdm_injection)
# and Fossilize: they interfere with libmali + the WSI layer (Fossilize breaks its surfaces).
unset VK_INSTANCE_LAYERS
unset ENABLE_VK_LAYER_VALVE_steam_fossilize_1
export DISABLE_VK_LAYER_VALVE_steam_fossilize_1=1
# Proton Experimental ARM64 (2026-11-27) enables FEX's on-disk code cache by default
# (FEX_DISKCACHE=1 via setdefault). It gets corrupted when the game is killed
# (GPU fault, watchdog, Steam "Stop") and the next launch then deadlocks in the
# Wine loader before any window appears. Off unless explicitly set.
export FEX_DISKCACHE="${FEX_DISKCACHE:-0}"

# Native Mali Vulkan ICD + WSI/compat layers.
export VK_DRIVER_FILES=/usr/local/lib/mali-native/mali_icd.json
export VK_ICD_FILENAMES=/usr/local/lib/mali-native/mali_icd.json
export VK_ADD_IMPLICIT_LAYER_PATH=/usr/local/lib/mali-native/layers

# Defaults shared by mali-dxvk and mali-vkd3d (logs, memory, pipeline cache).
mali_dx_defaults() {
    # Diagnostics WITHOUT PROTON_LOG (its +seh tracing produced a 2GB log in 30s
    # because the game's DRM raises thousands of exceptions).
    export WINEDEBUG="${WINEDEBUG:-err+all,fixme-all,warn+dxgi}"
    export DXVK_LOG_PATH="${DXVK_LOG_PATH:-/tmp}"
    # Memory defaults chosen from the machine's RAM (large = 16 GB values, medium 8 GB, small 4 GB).
    PROFILE_LIB="${MALI_PROFILE_LIB:-/usr/local/lib/mali-native/mali-mem-profile.sh}"
    [ -r "$PROFILE_LIB" ] && . "$PROFILE_LIB"
    # libmali advertises all system RAM as VRAM and has no memory budget: games then keep
    # far too many (x4..x8 inflated, BC-emulated) textures resident. Report less, to the
    # layer and to DXVK's dxgi.
    export MALI_COMPAT_HEAP_SIZE_MB="${MALI_COMPAT_HEAP_SIZE_MB:-${MALI_PROFILE_HEAP_MB:-4096}}"
    export DXVK_CONFIG="dxgi.maxDeviceMemory = ${MALI_COMPAT_HEAP_SIZE_MB}${DXVK_CONFIG:+; $DXVK_CONFIG}"
    # Hidden tail padding per VkDeviceMemory: small GPU over-reads past a buffer end
    # fault on Mali (separately mapped allocations) instead of reading neighbour VRAM.
    export MALI_COMPAT_MEM_PAD_KB="${MALI_COMPAT_MEM_PAD_KB:-256}"
    # Persistent libmali pipeline cache (driver binaries), one file per game: libmali has no
    # on-disk shader cache. MALI_COMPAT_PIPELINE_CACHE=0 disables it.
    mkdir -p "$HOME/.cache/mali-compat" 2>/dev/null
    export MALI_COMPAT_PIPELINE_CACHE="${MALI_COMPAT_PIPELINE_CACHE:-$HOME/.cache/mali-compat/pipelines-${SteamGameId:-default}.bin}"
    [ "$MALI_COMPAT_PIPELINE_CACHE" = "0" ] && unset MALI_COMPAT_PIPELINE_CACHE
}

# mali_run_game <wrapper name> <log file> <command...>
# Keeps the previous run's logs, starts the memory watchdog (kernel settings + PSI /
# MemAvailable, mali-game-guard.sh), then exec's the game with stderr in <log file>.
mali_run_game() {
    MW_NAME=$1; LOGFILE=$2; shift 2
    # Keep the previous run's logs (a relaunch used to overwrite the crash log).
    for f in "$LOGFILE" "$LOGFILE.mem" "$LOGFILE.wmark"; do [ -f "$f" ] && mv -f "$f" "$f.prev"; done
    GUARD_LIB="${MALI_GUARD_LIB:-/usr/local/lib/mali-native/mali-game-guard.sh}"
    if [ -r "$GUARD_LIB" ]; then . "$GUARD_LIB"; else echo "$MW_NAME: $GUARD_LIB missing -> no memory watchdog" >> "$LOGFILE.wmark"; fi
    # Wine/vkd3d/DXVK stderr -> small per-game log (Steam console otherwise).
    exec "$@" 2>"$LOGFILE"
}
