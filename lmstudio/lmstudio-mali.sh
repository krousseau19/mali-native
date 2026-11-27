#!/bin/sh
# LM Studio on the native Mali Vulkan driver (ChromeOS libmali) instead of Venus.
# libgpushim.so makes the Vulkan GPU visible in the UI (GPU offload slider):
# LM Studio's ARM64 runtime is built without Vulkan GPU detection.
SHIM="$HOME/Applications/lmstudio-shims/libgpushim.so"
[ -f "$SHIM" ] && export LD_PRELOAD="$SHIM${LD_PRELOAD:+:$LD_PRELOAD}"
exec mali-vk "$HOME/Applications/lmstudio/AppRun" --no-sandbox "$@"
