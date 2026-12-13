# mali-game-guard.sh -- sourced by mali-vkd3d / mali-dxvk / mali-proton (not executable).
# Needs: LOGFILE (base name for <LOGFILE>.wmark / <LOGFILE>.mem), called right before
# the wrapper exec's the game ($$ = the process that becomes the game tree).
# Caller knobs: MALI_GUARD_SYSCTL=0 (don't change kernel settings),
#               MALI_GUARD_MINFREE_DEFAULT (MemAvailable kill threshold default, 0 = off).
# User knobs (launch options): MALI_VKD3D_WATERMARK, _MIN_FREE_KB, _MINFREE_MB,
#   _HARDFLOOR_MB, _PSI_FULL, _PSI_SECS, _PSI_FILE (see steam/README.md).
# Defaults of _MIN_FREE_KB and _MINFREE_MB come from mali-mem-profile.sh (machine RAM).
if [ -z "${MALI_PROFILE_HEAP_MB:-}" ]; then
    PROFILE_LIB="${MALI_PROFILE_LIB:-/usr/local/lib/mali-native/mali-mem-profile.sh}"
    [ -r "$PROFILE_LIB" ] && . "$PROFILE_LIB"
fi
# Kernel free-memory cushion while the game runs. Mali kbase allocates GPU memory
# without direct reclaim: with the default watermark_scale_factor=10 (~100 MB free
# kept) big GPU allocation bursts fail ("couldn't handle the OoM event" / GPU page
# fault) although zram swap is mostly free. 500 = kswapd keeps ~0.8-1.5 GB free by
# swapping idle pages early. Restored when the game exits. 0 = don't touch.
WMARK="${MALI_VKD3D_WATERMARK:-200}"
MINFREEK="${MALI_VKD3D_MIN_FREE_KB:-${MALI_PROFILE_MIN_FREE_KB:-262144}}"   # vm.min_free_kbytes during the game (0 = don't touch)
PROGTIMO="${MALI_VKD3D_PROGRESS_TIMEOUT:-0}"   # Mali CSF progress_timeout in GPU cycles (0 = don't touch)
PROGTIMO_SYSFS="${MALI_PROGRESS_TIMEOUT_SYSFS:-/sys/class/misc/mali0/device/progress_timeout}"
case "$PROGTIMO" in ''|*[!0-9]*) PROGTIMO=0 ;; esac
# MALI_GUARD_SYSCTL=0 (set by mali-proton): never touch the kernel settings
if [ "${MALI_GUARD_SYSCTL:-1}" = "0" ]; then WMARK=0; MINFREEK=0; PROGTIMO=0; fi
OLD_WMARK=""
OLD_MINFREEK=""
OLD_PROGTIMO=""
# Original kernel values are saved here BEFORE being changed. If the previous run
# was killed (ChromeOS session closed, Terminal killed...) the restore never ran:
# restore the real originals first, otherwise we would take the raised values
# for the originals and the watchdog would lose its reserve compensation.
# State file: "<watermark> <min_free_kbytes> <pid of the owning game run>". A run is
# active while that pid is alive (pgrep on command lines was unreliable: Steam's parent
# processes carry "mali-vkd3d" in their arguments -> a leftover was never restored).
SYSCTL_STATE=/tmp/mali-vkd3d.sysctl-orig
OWN_STATE=0
if [ -f "$SYSCTL_STATE" ]; then
    read -r ST_WMARK ST_MINFREEK ST_PID ST_PROGTIMO < "$SYSCTL_STATE"
    if [ -n "$ST_PID" ] && [ "$ST_PID" != "$$" ] && kill -0 "$ST_PID" 2>/dev/null; then
        echo "mali-vkd3d: another game run (pid $ST_PID) owns the kernel settings" >> "$LOGFILE.wmark"
    else
        [ -n "$ST_WMARK" ] && sudo -n sh -c "echo $ST_WMARK > /proc/sys/vm/watermark_scale_factor" 2>/dev/null
        [ -n "$ST_MINFREEK" ] && sudo -n sh -c "echo $ST_MINFREEK > /proc/sys/vm/min_free_kbytes" 2>/dev/null
        [ -n "$ST_PROGTIMO" ] && [ -e "$PROGTIMO_SYSFS" ] && \
            sudo -n sh -c "echo $ST_PROGTIMO > $PROGTIMO_SYSFS" 2>/dev/null
        echo "mali-vkd3d: previous run did not restore kernel settings -> restored watermark=$ST_WMARK min_free_kbytes=$ST_MINFREEK${ST_PROGTIMO:+ progress_timeout=$ST_PROGTIMO}" >> "$LOGFILE.wmark"
        rm -f "$SYSCTL_STATE"
    fi
fi
if { [ "$WMARK" -gt 0 ] || [ "$MINFREEK" -gt 0 ] || [ "$PROGTIMO" -gt 0 ]; } 2>/dev/null && [ ! -f "$SYSCTL_STATE" ]; then
    CUR_PROGTIMO=""
    [ "$PROGTIMO" -gt 0 ] && [ -r "$PROGTIMO_SYSFS" ] && CUR_PROGTIMO=$(cat "$PROGTIMO_SYSFS" 2>/dev/null)
    echo "$(cat /proc/sys/vm/watermark_scale_factor) $(cat /proc/sys/vm/min_free_kbytes) $$${CUR_PROGTIMO:+ $CUR_PROGTIMO}" > "$SYSCTL_STATE" 2>/dev/null && OWN_STATE=1
fi
# MemAvailable already subtracts the kernel watermarks: raising them lowers it
# without any real change. Measure that shift so the watchdog can compensate.
AVAIL_BEFORE=$(awk '/^MemAvailable:/{print int($2/1024)}' /proc/meminfo)
if [ "$WMARK" -gt 0 ] 2>/dev/null && sudo -n true 2>/dev/null; then
    OLD_WMARK=$(cat /proc/sys/vm/watermark_scale_factor 2>/dev/null)
    if sudo -n sh -c "echo $WMARK > /proc/sys/vm/watermark_scale_factor" 2>/dev/null; then
        echo "mali-vkd3d: vm.watermark_scale_factor $OLD_WMARK -> $WMARK (restored at exit)" >> "$LOGFILE.wmark"
    else
        OLD_WMARK=""
    fi
fi
if [ "$MINFREEK" -gt 0 ] 2>/dev/null && sudo -n true 2>/dev/null; then
    OLD_MINFREEK=$(cat /proc/sys/vm/min_free_kbytes 2>/dev/null)
    if [ -n "$OLD_MINFREEK" ] && [ "$MINFREEK" -gt "$OLD_MINFREEK" ] && \
       sudo -n sh -c "echo $MINFREEK > /proc/sys/vm/min_free_kbytes" 2>/dev/null; then
        echo "mali-vkd3d: vm.min_free_kbytes $OLD_MINFREEK -> $MINFREEK (restored at exit)" >> "$LOGFILE.wmark"
    else
        OLD_MINFREEK=""
    fi
fi
if [ "$PROGTIMO" -gt 0 ] 2>/dev/null && [ -r "$PROGTIMO_SYSFS" ] && sudo -n true 2>/dev/null; then
    OLD_PROGTIMO=$(cat "$PROGTIMO_SYSFS" 2>/dev/null)
    if [ -n "$OLD_PROGTIMO" ] && [ "$PROGTIMO" != "$OLD_PROGTIMO" ] && \
       sudo -n sh -c "echo $PROGTIMO > $PROGTIMO_SYSFS" 2>/dev/null; then
        echo "mali-vkd3d: mali progress_timeout $OLD_PROGTIMO -> $PROGTIMO (restored at exit)" >> "$LOGFILE.wmark"
    else
        OLD_PROGTIMO=""
    fi
fi

AVAIL_AFTER=$(awk '/^MemAvailable:/{print int($2/1024)}' /proc/meminfo)
RESERVE_SHIFT=$(( ${AVAIL_BEFORE:-0} - ${AVAIL_AFTER:-0} ))
[ "$RESERVE_SHIFT" -lt 0 ] && RESERVE_SHIFT=0
[ "$RESERVE_SHIFT" -gt 0 ] && echo "mali-vkd3d: watermarks lower MemAvailable by ${RESERVE_SHIFT} MiB -> watchdog compensates" >> "$LOGFILE.wmark"

# Memory watchdog: kill the game BEFORE ChromeOS runs out of RAM and kills the
# Terminal / crosh session. Set MALI_VKD3D_MINFREE_MB=0 to disable.
# This subshell also restores the kernel watermark when the game is gone.
MINFREE="${MALI_VKD3D_MINFREE_MB:-${MALI_GUARD_MINFREE_DEFAULT:-${MALI_PROFILE_MINFREE_MB:-1200}}}"
case "$MINFREE" in ''|*[!0-9]*) MINFREE=0 ;; esac
echo "mali-vkd3d: RAM ${MALI_MEM_TOTAL_MB:-?} MiB -> memory profile ${MALI_MEM_PROFILE:-none} (heap ${MALI_COMPAT_HEAP_SIZE_MB:-uncapped} MiB, watchdog floor ${MINFREE} MiB, min_free_kbytes ${MINFREEK})" >> "$LOGFILE.wmark"
# Hard floor on the RAW MemAvailable: the reserve compensation above can exceed
# MINFREE (1.4 GB with watermark 200), which alone would never fire. Below this
# the system is near exhaustion whatever the watermarks (2026-11-25: whole
# Chromebook went down). 0 = disabled.
HARDFLOOR="${MALI_VKD3D_HARDFLOOR_MB:-0}"   # 500 killed MH Rise while zram was unused (2026-11-25): off by default
case "$HARDFLOOR" in ''|*[!0-9]*) HARDFLOOR=0 ;; esac
# Memory PRESSURE watchdog (PSI): "full avg10" = % of the last 10 s during which ALL
# non-idle tasks were stalled on memory (reclaim / zram swap). Unlike MemAvailable
# (misleading here: 30 GB zram), it rises only when the system really chokes.
# Kill the game if full avg10 >= PSI_FULL for PSI_SECS consecutive seconds.
PSI_FILE="${MALI_VKD3D_PSI_FILE:-/proc/pressure/memory}"
PSI_FULL="${MALI_VKD3D_PSI_FULL:-40}"     # percent, 0 = disabled
PSI_SECS="${MALI_VKD3D_PSI_SECS:-5}"
case "$PSI_FULL" in ''|*[!0-9]*) PSI_FULL=0 ;; esac
case "$PSI_SECS" in ''|*[!0-9]*) PSI_SECS=5 ;; esac
[ -r "$PSI_FILE" ] || PSI_FULL=0
MEMLOG="$LOGFILE.mem"
: > "$MEMLOG" 2>/dev/null
(
    parent=$$
    self=$(exec sh -c 'echo $PPID')
    killtree() { for c in $(pgrep -P "$1"); do [ "$c" = "$self" ] || killtree "$c"; done; kill -9 "$1" 2>/dev/null; }
    # $parent is whatever %command% exec's into (e.g. pw-audio-namespace), which
    # waits for ALL its children -- including us. So we must stop as soon as
    # the parent has no other child left, not wait for the parent to die.
    others() { pgrep -P "$parent" | grep -vx "$self"; }
    n=0
    while kill -0 "$parent" 2>/dev/null && [ -z "$(others)" ] && [ $n -lt 120 ]; do sleep 1; n=$((n+1)); done
    while kill -0 "$parent" 2>/dev/null && [ -n "$(others)" ]; do
        psi=$(awk '/^full/{for(i=2;i<=NF;i++) if($i ~ /^avg10=/){sub("avg10=","",$i); print int($i)}}' "$PSI_FILE" 2>/dev/null)
        psi=${psi:-0}
        if [ "$PSI_FULL" -gt 0 ] && [ "$psi" -ge "$PSI_FULL" ]; then psi_hits=$(( ${psi_hits:-0} + 1 )); else psi_hits=0; fi
        raw=$(awk '/^MemAvailable:/{print int($2/1024)}' /proc/meminfo)
        raw=${raw:-99999}
        avail=$(( raw + RESERVE_SHIFT ))
        n=$((n+1))
        if [ $((n % 5)) -eq 0 ]; then
            echo "$(date +%T) MemAvailable=${raw} MiB (+${RESERVE_SHIFT}) $(awk '/^(MemFree|SwapFree):/{printf "%s=%d ",$1,$2/1024}' /proc/meminfo) PSI[$(awk '{printf "%s %s ",$1,$2}' "$PSI_FILE" 2>/dev/null)]" >> "$MEMLOG"
        fi
        if [ "$PSI_FULL" -gt 0 ] && [ "$psi_hits" -ge "$PSI_SECS" ]; then
            echo "mali-vkd3d WATCHDOG: memory pressure PSI full avg10=${psi}% >= ${PSI_FULL}% for ${psi_hits} s (MemAvailable=${raw} MiB) -> killing game (pid $parent tree)" >> "$LOGFILE.wmark"
            killtree "$parent"
            break
        fi
        if { [ "$MINFREE" -gt 0 ] && [ "$avail" -lt "$MINFREE" ]; } || { [ "$HARDFLOOR" -gt 0 ] && [ "$raw" -lt "$HARDFLOOR" ]; }; then
            echo "mali-vkd3d WATCHDOG: MemAvailable=${raw} MiB (+${RESERVE_SHIFT} reserve=${avail}) below ${MINFREE} compensated / ${HARDFLOOR} raw floor -> killing game (pid $parent tree)" >> "$LOGFILE.wmark"
            killtree "$parent"
            break
        fi
        sleep 1
    done
    if [ -n "$OLD_PROGTIMO" ]; then
        sudo -n sh -c "echo $OLD_PROGTIMO > $PROGTIMO_SYSFS" 2>/dev/null
        echo "mali-vkd3d: mali progress_timeout restored to $OLD_PROGTIMO" >> "$LOGFILE.wmark"
    fi
    if [ -n "$OLD_MINFREEK" ]; then
        sudo -n sh -c "echo $OLD_MINFREEK > /proc/sys/vm/min_free_kbytes" 2>/dev/null
        echo "mali-vkd3d: vm.min_free_kbytes restored to $OLD_MINFREEK" >> "$LOGFILE.wmark"
    fi
    if [ -n "$OLD_WMARK" ]; then
        sudo -n sh -c "echo $OLD_WMARK > /proc/sys/vm/watermark_scale_factor" 2>/dev/null
        echo "mali-vkd3d: vm.watermark_scale_factor restored to $OLD_WMARK" >> "$LOGFILE.wmark"
    fi
    [ "$OWN_STATE" = 1 ] && rm -f "$SYSCTL_STATE"
) </dev/null >/dev/null 2>&1 &
