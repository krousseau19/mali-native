#!/bin/sh
# Installs repository components on the system, only from COMMITTED files
# (the installed system always matches a commit).
#   tools/install.sh [--no-test] [--force] vk|wsi|compat-layer|dmabuf-export|gl|steam|all ...
#   tools/install.sh lmstudio        LM Studio Vulkan runtime + launchers (not part of "all")
#   tools/install.sh blender         mali-blender launcher; offers to BUILD Blender (1-2 h) if
#                                    /opt/blender is missing, asks first (not part of "all")
# --no-test : do not run tools/run-tests.sh --tracked before installing
# --force   : install even if the component has uncommitted changes
set -e
cd "$(dirname "$0")/.."
TEST=1; FORCE=0; COMPS=""
for a in "$@"; do
    case "$a" in
        --no-test) TEST=0 ;; --force) FORCE=1 ;;
        all) COMPS="$COMPS vk wsi compat-layer dmabuf-export gl steam" ;;
        compat-layer|wsi|dmabuf-export|vk|gl|steam|lmstudio|blender) COMPS="$COMPS $a" ;;
        *) echo "unknown argument: $a"; exit 2 ;;
    esac
done
[ -n "$COMPS" ] || { echo "usage: $0 [--no-test] [--force] vk|wsi|compat-layer|dmabuf-export|gl|steam|lmstudio|blender|all"; exit 2; }
for c in $COMPS; do
    d=$c
    if [ -n "$(git status --porcelain -- "$d")" ] && [ $FORCE = 0 ]; then
        echo "REFUSED: $d has uncommitted changes (commit first, or use --force):"
        git status --short -- "$d"; exit 1
    fi
done
I=/usr/local/lib/mali-native
inst() { sudo -n install -m "$1" "$2" "$3"; echo "  $2 -> $3"; }
# vk first: the tests below need an installed libmali ICD.
case " $COMPS " in *" vk "*)
    echo "== install: vk (libmali from /opt/libmali, patched)"
    sh vk/install-mali-native.sh ;;
esac
if [ $TEST = 1 ]; then
    case "$COMPS" in *compat-layer*|*wsi*|*dmabuf-export*|*steam*)
        echo "== tests on committed files"
        if ! out=$(tools/run-tests.sh --tracked 2>&1); then
            echo "$out" | grep -E "^(FAIL|==)"; echo "REFUSED: tests failed, nothing else was installed"; exit 1
        fi
        echo "$out" | tail -1 ;;
    esac
fi
for c in $COMPS; do
    case "$c" in
        vk) continue ;;
    esac
    echo "== install: $c"
    case "$c" in
        compat-layer)
            inst 755 compat-layer/libVkLayer_mali_compat.so $I/layers/
            inst 644 compat-layer/VkLayer_mali_compat.json  $I/layers/ ;;
        wsi)
            inst 755 wsi/libVkLayer_window_system_integration.so $I/layers/
            inst 644 wsi/VkLayer_window_system_integration.json  $I/layers/ ;;
        dmabuf-export)   # implicit layer, inactive unless MALI_DMABUF_EXPORT=1
            inst 755 dmabuf-export/libVkLayer_MALI_dmabuf_export.so $I/layers/
            inst 644 dmabuf-export/VkLayer_MALI_dmabuf_export.json  $I/layers/ ;;
        gl)
            inst 755 gl/mali-gl /usr/local/bin/ ;;
        steam)
            # mali-dxvk used to be a symlink to mali-vkd3d: replace it by the real script
            [ -L /usr/local/bin/mali-dxvk ] && sudo -n rm -f /usr/local/bin/mali-dxvk
            for f in steam/mali-*; do
                case "$f" in steam/mali-game-guard.sh|steam/mali-mem-profile.sh|steam/mali-pad-access.sh|steam/mali-wrapper-common.sh) continue ;; esac
                [ -L "$f" ] || inst 755 "$f" /usr/local/bin/
            done
            inst 644 steam/mali-wrapper-common.sh $I/
            inst 644 steam/mali-game-guard.sh $I/
            inst 644 steam/mali-mem-profile.sh $I/
            inst 644 steam/mali-pad-access.sh $I/
            # sommelier-gaming = Chard's sommelier with one patched branch (mouse capture)
            if python3 -I steam/make-sommelier-gaming.py /usr/local/bin/sommelier steam/build/sommelier-gaming; then
                inst 755 steam/build/sommelier-gaming /usr/local/bin/
            else
                echo "  WARNING: sommelier-gaming not built; test_steam_mali.sh falls back to plain sommelier (no pointer lock)"
            fi
            install -m 755 steam/test_steam_mali.sh "$HOME/test_steam_mali.sh"; echo "  steam/test_steam_mali.sh -> ~/" ;;
        lmstudio)
            sh lmstudio/install.sh ;;
        blender)
            # Only the launcher is quick. Building Blender takes 1-2 h and ~15 GB: always ask.
            if [ ! -x /opt/blender/blender ]; then
                echo "  Blender is not built yet (/opt/blender/blender missing)."
                echo "  Building it from source takes 1-2 hours on 8 cores and ~15 GB of disk (blender/README.md)."
                ans=n
                if [ -t 0 ]; then
                    printf "  Build Blender now? [y/N] "; read -r ans || ans=n
                else
                    echo "  (no terminal: not asking)"
                fi
                case "$ans" in
                    [yYoO]*) sh blender/build-blender.sh ;;
                    *) echo "  skipped; build later with: sh blender/build-blender.sh" ;;
                esac
            fi
            inst 755 blender/mali-blender /usr/local/bin/ ;;
    esac
done
REV=$(git rev-parse --short HEAD)
[ -n "$(git status --porcelain)" ] && REV="$REV+uncommitted"
echo "$(date '+%F %T') $REV :$COMPS" | sudo -n tee -a $I/INSTALL_LOG >/dev/null
echo "== check"
tools/check-installed.sh | grep -v '^OK' || true
tools/check-installed.sh >/dev/null && echo "installed system matches the repository ($REV)" || echo "WARNING: some installed files differ from the repository (see above)"
