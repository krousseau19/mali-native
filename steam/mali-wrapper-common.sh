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
# FEX's on-disk code cache corrupts when a process is killed (GPU fault, watchdog,
# Steam Stop) and deadlocks on the next launch. Off unless explicitly enabled.
export FEX_DISKCACHE="${FEX_DISKCACHE:-0}"

# Native Mali Vulkan ICD + WSI/compat layers.
export VK_DRIVER_FILES=/usr/local/lib/mali-native/mali_icd.json
export VK_ICD_FILENAMES=/usr/local/lib/mali-native/mali_icd.json
export VK_ADD_IMPLICIT_LAYER_PATH=/usr/local/lib/mali-native/layers

# Defaults shared by mali-dxvk and mali-vkd3d (logs, memory, pipeline cache).
mali_dx_defaults() {
    # Bounded Wine diagnostics (avoid PROTON_LOG=+seh, which grows huge under DRM).
    export WINEDEBUG="${WINEDEBUG:-err+all,fixme-all,warn+dxgi}"
    export DXVK_LOG_PATH="${DXVK_LOG_PATH:-/tmp}"
    # Memory defaults scaled from total RAM (4 / 8 / 16 GB).
    PROFILE_LIB="${MALI_PROFILE_LIB:-/usr/local/lib/mali-native/mali-mem-profile.sh}"
    [ -r "$PROFILE_LIB" ] && . "$PROFILE_LIB"
    # libmali exposes all system RAM as VRAM without a budget; cap the reported heap.
    export MALI_COMPAT_HEAP_SIZE_MB="${MALI_COMPAT_HEAP_SIZE_MB:-${MALI_PROFILE_HEAP_MB:-4096}}"
    export DXVK_CONFIG="dxgi.maxDeviceMemory = ${MALI_COMPAT_HEAP_SIZE_MB}${DXVK_CONFIG:+; $DXVK_CONFIG}"
    # Tail padding per VkDeviceMemory turns small GPU over-reads into caught faults.
    export MALI_COMPAT_MEM_PAD_KB="${MALI_COMPAT_MEM_PAD_KB:-256}"
    # Persistent pipeline cache per game (libmali has no on-disk shader cache).
    mkdir -p "$HOME/.cache/mali-compat" 2>/dev/null
    export MALI_COMPAT_PIPELINE_CACHE="${MALI_COMPAT_PIPELINE_CACHE:-$HOME/.cache/mali-compat/pipelines-${SteamGameId:-default}.bin}"
    [ "$MALI_COMPAT_PIPELINE_CACHE" = "0" ] && unset MALI_COMPAT_PIPELINE_CACHE
}

# mali_run_game <wrapper name> <log file> <command...>
# Rotates previous logs, starts the memory watchdog, and redirects stderr to <log file>.
mali_run_game() {
    MW_NAME=$1; LOGFILE=$2; shift 2
    # Keep the previous run's logs (a relaunch used to overwrite the crash log).
    for f in "$LOGFILE" "$LOGFILE.mem" "$LOGFILE.wmark"; do [ -f "$f" ] && mv -f "$f" "$f.prev"; done
    GUARD_LIB="${MALI_GUARD_LIB:-/usr/local/lib/mali-native/mali-game-guard.sh}"
    if [ -r "$GUARD_LIB" ]; then . "$GUARD_LIB"; else echo "$MW_NAME: $GUARD_LIB missing -> no memory watchdog" >> "$LOGFILE.wmark"; fi
    # Wine/vkd3d/DXVK stderr -> small per-game log (Steam console otherwise).
    exec "$@" 2>"$LOGFILE"
}
