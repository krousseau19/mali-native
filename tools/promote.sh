#!/bin/sh
# Copies the built binary (build/) over the git-tracked file, to be committed afterwards.
#   tools/promote.sh compat-layer|wsi
set -e
cd "$(dirname "$0")/.."
for c in "$@"; do
    case "$c" in
        compat-layer) f=libVkLayer_mali_compat.so ;;
        wsi)          f=libVkLayer_window_system_integration.so ;;
        *) echo "unknown component: $c (compat-layer|wsi)"; exit 2 ;;
    esac
    [ -f "$c/build/$f" ] || { echo "$c/build/$f missing: run sh $c/build.sh first"; exit 1; }
    cp "$c/build/$f" "$c/$f"
    echo "$c/$f <- build ($(sha256sum "$c/$f" | cut -c1-16))"
done
git status --short -- "$@"
