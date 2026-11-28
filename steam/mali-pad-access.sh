#!/bin/sh
# mali-pad-access.sh -- make Steam Input work for Proton games in Chard.
#
# Steam Input creates a virtual gamepad ("Microsoft X-Box 360 pad N") through /dev/uinput,
# and Wine (winebus) reads it through /dev/input/eventN. On ChromeOS both belong to host
# groups the chroot user is not in (uinput: gid 258, input: gid 222, mode 0660), so:
#   - Steam logs "Couldn't initialize virtual gamepad: Couldn't open /dev/uinput for writing";
#   - the game sees no controller although Steam sees the real one (hidraw, opened up by
#     Chard's chard_hidraw).
# This grants the user read/write through an ACL (u:<uid>:rw) on /dev/uinput and on every
# Steam virtual gamepad as soon as it appears. Steam recreates the virtual pad (new eventN)
# on each game launch, hence the loop. Nothing is changed for other users or devices; the
# ACLs vanish with the device nodes (pad removed, reboot).
#
# NOTE: /dev in Chard is the host's devtmpfs: these ACLs apply to ChromeOS's device nodes.
#
#   sh mali-pad-access.sh               run in the foreground (Ctrl+C to stop)
#   sh mali-pad-access.sh --once        apply once and exit
#   sh mali-pad-access.sh --while PID   stop when process PID exits (used by test_steam_mali.sh)
U="${PAD_UID:-$(id -u)}"
ONCE=0; OWNER=""
case "${1:-}" in
    --once) ONCE=1 ;;
    --while) OWNER="${2:-}" ;;
esac
grant() { sudo -n setfacl -m "u:$U:rw" "$1" 2>/dev/null; }
grant /dev/uinput && echo "$(date '+%F %T') /dev/uinput -> uid $U rw"
while :; do
    for d in /sys/class/input/event*; do
        [ -e "$d/device/name" ] || continue
        case "$(cat "$d/device/name" 2>/dev/null)" in
            *"X-Box 360 pad"*|*"Steam Virtual Gamepad"*) ;;
            *) continue ;;
        esac
        dev="/dev/input/${d##*/}"
        # already granted (the ACL goes away with the node when Steam recreates the pad)
        getfacl -n -p "$dev" 2>/dev/null | grep -q "^user:$U:rw" && continue
        grant "$dev" && echo "$(date '+%F %T') $dev ($(cat "$d/device/name")) -> uid $U rw"
    done
    [ $ONCE = 1 ] && exit 0
    [ -n "$OWNER" ] && ! kill -0 "$OWNER" 2>/dev/null && exit 0
    sleep 0.5
done
