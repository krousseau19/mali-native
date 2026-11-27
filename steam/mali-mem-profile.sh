# mali-mem-profile.sh -- sourced by mali-vkd3d / mali-dxvk and mali-game-guard.sh (not executable).
# Picks the memory defaults from the machine's total RAM. Every value can still be set
# explicitly (launch options), which always wins over the profile.
#
#   profile (MemTotal)          large (>= 11 GiB)  medium (>= 5 GiB)  small (< 5 GiB)
#   typical Chromebook          16 GB              8 GB (6 GB)        4 GB
#   MALI_COMPAT_HEAP_SIZE_MB    4096               2048               1024    VRAM reported to games
#   MALI_VKD3D_MINFREE_MB       1200               800                500     watchdog MemAvailable floor
#   MALI_VKD3D_MIN_FREE_KB      262144             131072             65536   vm.min_free_kbytes in game
#
# "large" = the values tuned and tested on the 16 GB reference machine (unchanged).
# The PSI watchdog and vm.watermark_scale_factor (a fraction of RAM) are the same for all.
# MALI_MEM_PROFILE=large|medium|small forces a profile; MALI_MEM_TOTAL_MB=N simulates a RAM size.
[ -n "${MALI_MEM_TOTAL_MB:-}" ] || MALI_MEM_TOTAL_MB=$(awk '/^MemTotal:/{print int($2/1024)}' /proc/meminfo 2>/dev/null)
case "$MALI_MEM_TOTAL_MB" in ''|*[!0-9]*) MALI_MEM_TOTAL_MB=16384 ;; esac
if [ -z "${MALI_MEM_PROFILE:-}" ]; then
    if [ "$MALI_MEM_TOTAL_MB" -ge 11264 ]; then MALI_MEM_PROFILE=large
    elif [ "$MALI_MEM_TOTAL_MB" -ge 5120 ]; then MALI_MEM_PROFILE=medium
    else MALI_MEM_PROFILE=small; fi
fi
case "$MALI_MEM_PROFILE" in
    small)  MALI_PROFILE_HEAP_MB=1024; MALI_PROFILE_MINFREE_MB=500;  MALI_PROFILE_MIN_FREE_KB=65536 ;;
    medium) MALI_PROFILE_HEAP_MB=2048; MALI_PROFILE_MINFREE_MB=800;  MALI_PROFILE_MIN_FREE_KB=131072 ;;
    *)      MALI_MEM_PROFILE=large
            MALI_PROFILE_HEAP_MB=4096; MALI_PROFILE_MINFREE_MB=1200; MALI_PROFILE_MIN_FREE_KB=262144 ;;
esac
