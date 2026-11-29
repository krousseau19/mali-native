#!/bin/bash
# Runs the native Mali stack test suite and prints a summary.
#   tools/run-tests.sh               repository binaries (build/ if present, else tracked files)
#   tools/run-tests.sh --installed   installed layers (/usr/local/lib/mali-native/layers)
#   tools/run-tests.sh --tracked     git-tracked files only (ignores build/): what install.sh installs
#   tools/run-tests.sh --with-faults adds tests that DELIBERATELY cause a GPU fault (DEVICE_LOST)
#   tools/run-tests.sh --with-dri3   adds the DRI3 zero-copy tests (test Xwayland on Zink, ~30 s)
# Needs an installed libmali ICD (tools/install.sh vk) and vkmark (vkmark/build-vkmark.sh).
# container-* tests run inside Steam's pressure-vessel (the layer order games get) when the
# Steam Linux Runtime 4 arm64 is installed; skipped otherwise.
# Exit code 0 = all OK. Detailed logs in the directory printed at the end (kept on failure).
set -u
REPO=$(cd "$(dirname "$0")/.." && pwd)
INSTALLED=0; FAULTS=0; TRACKED=0; DRI3=0
for a in "$@"; do case "$a" in --installed) INSTALLED=1;; --with-faults) FAULTS=1;; --tracked) TRACKED=1;; --with-dri3) DRI3=1;; *) echo "unknown option: $a"; exit 2;; esac; done
VKH="${VULKAN_HEADERS:-$HOME/src/Vulkan-Headers-1.4.304}"
W=$(mktemp -d "${TMPDIR:-/tmp}/mali-tests.XXXXXX"); B=$W/bin; LOG=$W/logs; L=$W/layers
mkdir -p "$B" "$LOG" "$L"
ICD=/usr/local/lib/mali-native/mali_icd.json

# ---- layers under test ----
if [ $INSTALLED = 1 ]; then
    cp /usr/local/lib/mali-native/layers/*.json /usr/local/lib/mali-native/layers/*.so "$L/"
else
    pick() { [ $TRACKED = 0 ] && [ -f "$1" ] && echo "$1" || echo "$2"; }
    cp "$(pick "$REPO/compat-layer/build/libVkLayer_mali_compat.so" "$REPO/compat-layer/libVkLayer_mali_compat.so")" "$L/"
    cp "$(pick "$REPO/wsi/build/libVkLayer_window_system_integration.so" "$REPO/wsi/libVkLayer_window_system_integration.so")" "$L/"
    cp "$(pick "$REPO/dmabuf-export/build/libVkLayer_MALI_dmabuf_export.so" "$REPO/dmabuf-export/libVkLayer_MALI_dmabuf_export.so")" "$L/"
    cp "$REPO/compat-layer/VkLayer_mali_compat.json" "$REPO/wsi/VkLayer_window_system_integration.json" \
       "$REPO/dmabuf-export/VkLayer_MALI_dmabuf_export.json" "$L/"
fi
echo "layers under test: $([ $INSTALLED = 1 ] && echo installed || { [ $TRACKED = 1 ] && echo "repository (tracked files)" || echo repository; })"
for f in "$L"/*.so; do echo "  $(basename "$f") $(sha256sum "$f" | cut -c1-16)"; done

# ---- build the tests ----
T=$REPO/compat-layer/tests
CC="gcc -O1 -I$VKH/include -I$REPO/compat-layer"
(
  set -e
  $CC -o "$B/bc_test" "$T/bc/bc_test.c" -lvulkan -lm
  $CC -o "$B/clip_gpu_test" "$T/clip/clip_gpu_test.c" -lvulkan -lm
  $CC -o "$B/desc_test" "$T/desc/desc_test.c" -lvulkan -lm
  $CC -o "$B/uaf_test" "$T/defer/uaf_test.c" -lvulkan
  $CC -o "$B/noatt_test" "$T/noatt/noatt_test.c" -lvulkan -lm
  $CC -o "$B/cached_readback_test" "$REPO/wsi/tests/cached_readback_test.c" -lvulkan
  $CC -o "$B/pacing_test" "$REPO/wsi/tests/pacing_test.c" -lvulkan -lxcb
  cd "$B"
  spirv-as "$T/clip/vs.spvasm" -o vs.vert.spv
  spirv-as "$T/clip/fs_read.spvasm" -o fs_read.frag.spv
  glslc "$T/clip/fs_red.frag" -o fs_red.frag.spv
  glslc "$T/desc/read.comp" -o read.comp.spv
  glslc "$T/defer/long.comp" -o long.comp.spv
  glslc "$T/noatt/tri.vert" -o tri.vert.spv
  glslc "$T/noatt/uav.frag" -o uav.frag.spv
) > "$LOG/build.txt" 2>&1 || { echo "FAILED to build the tests (see $LOG/build.txt)"; exit 2; }

# ---- run ----
VK="env VK_DRIVER_FILES=$ICD VK_ICD_FILENAMES=$ICD VK_ADD_IMPLICIT_LAYER_PATH=$L"
pass=0; fail=0; RES=""
check() {  # check <name> <expected pattern (grep -E)> <command...>
    local name=$1 pat=$2; shift 2
    (cd "$B" && timeout 120 "$@") > "$LOG/$name.txt" 2>&1; local rc=$?
    if grep -qE "$pat" "$LOG/$name.txt"; then pass=$((pass+1)); RES+="OK    $name\n"
    else fail=$((fail+1)); RES+="FAIL  $name (rc=$rc, see $LOG/$name.txt)\n"; fi
}
check vulkaninfo      'deviceName += Mali'                 $VK vulkaninfo --summary
check vkcube-wayland  '^done$'                                     sh -c "$VK vkcube --wsi wayland --c 120 && echo done"
check vkcube-xcb      '^done$'                                     sh -c "$VK vkcube --wsi xcb --c 120 && echo done"
check vkcube-xcb-shm  'SHM images in cached memory'                sh -c "$VK WSI_NO_WAYLAND_BYPASS=1 VULKAN_WSI_DEBUG_LEVEL=3 vkcube --wsi xcb --c 120"
check wsi-cached-readback 'wrong frames -> OK$'                               $VK "$B/cached_readback_test" 200
# X11 SHM path (Steam games): frames of 12-18 ms (avg 15) must still give a steady 60 FPS
check shm-pacing      '= (59|60)\.[0-9] FPS'                  $VK WSI_NO_WAYLAND_BYPASS=1 "$B/pacing_test" 600 12 18
check vkmark-mailbox  'FPS: ([2-9][0-9]{2}|[0-9]{4,})'          $VK vkmark -b cube:duration=4
check vkmark-fifo     'FPS: (5[0-9]|6[0-9]|7[0-9])\b'           $VK vkmark -p fifo -b cube:duration=3
check zink-egl        'renderer: zink.*Mali'               $VK LIBGL_ALWAYS_SOFTWARE=1 MESA_LOADER_DRIVER_OVERRIDE=zink MALI_ZINK_KOPPER_WAYLAND=1 eglinfo -B
check bc-decode       'RESULT: ALL OK'                          $VK MALI_COMPAT_EMULATE_BC=1 MALI_COMPAT_BC_TRANSCODE=0 ./bc_test
for m in A B C; do
check clip-$m         "\[$m\] 0/4096 pixels wrong"              $VK MALI_COMPAT_EMULATE_CLIP=1 MALI_COMPAT_FAKE_CLIPCULL=1 ./clip_gpu_test $m
done
check desc-storage    'read without fault'                           $VK MALI_COMPAT_INIT_DESCRIPTORS=1 ./desc_test 0
check desc-texture    'read without fault'                           $VK MALI_COMPAT_INIT_DESCRIPTORS=1 ./desc_test 1
for m in mem dpool; do
check defer-$m        "RESULT: OK \\(no fault\\) mode $m acc=3000$"   $VK MALI_COMPAT_DEFER_DESTROY=1 MALI_COMPAT_EMULATE_BC=1 ./uaf_test $m
done
check noatt-4096x256  '4096000 fragments \(expected 4096000\)'   $VK ./noatt_test 4096 4096 256
# ---- Steam container (pressure-vessel): the layer order every Steam game gets ----
# pressure-vessel copies the layer manifests under new names, so the loader's order differs
# from the one above (on the reference machine: WSI above compat in the container, below with
# mali-vk). Same layers under test, one container start (~10 s) running several tests.
RT="${MALI_STEAM_RUNTIME:-$HOME/.local/share/Steam/steamapps/common/SteamLinuxRuntime_4-arm64}"
PVBWRAP=/usr/local/bubblepatch/bin/bwrap
if [ -x "$RT/_v2-entry-point" ] && [ -x "$PVBWRAP" ]; then
    env PRESSURE_VESSEL_BWRAP=$PVBWRAP DISABLE_VK_LAYER_VALVE_steam_fossilize_1=1 \
        VK_DRIVER_FILES=$ICD VK_ICD_FILENAMES=$ICD VK_ADD_IMPLICIT_LAYER_PATH=$L \
        timeout 300 "$RT/_v2-entry-point" --verb=run -- sh -c "
        cd '$B'
        VK_LOADER_DEBUG=layer WSI_NO_WAYLAND_BYPASS=1 ./pacing_test 600 12 18 > '$LOG/ct-pacing.out' 2>&1
        MALI_COMPAT_EMULATE_BC=1 MALI_COMPAT_BC_TRANSCODE=0 ./bc_test > '$LOG/ct-bc.out' 2>&1
        MALI_COMPAT_INIT_DESCRIPTORS=1 ./desc_test 0 > '$LOG/ct-desc.out' 2>&1
        ./noatt_test 4096 4096 256 > '$LOG/ct-noatt.out' 2>&1" > "$LOG/container.txt" 2>&1
    check container-shm-pacing '= (59|60)\.[0-9] FPS'                 cat "$LOG/ct-pacing.out"
    check container-bc-decode  'RESULT: ALL OK'                       cat "$LOG/ct-bc.out"
    check container-desc       'read without fault'                   cat "$LOG/ct-desc.out"
    check container-noatt      '4096000 fragments \(expected 4096000\)' cat "$LOG/ct-noatt.out"
    # informational (not a failure: the order depends on the machine's directory hashing)
    ORDER=$(grep 'Insert instance layer' "$LOG/ct-pacing.out" | sed 's/.*layer "VK_LAYER_//;s/".*//' | tac | tr '\n' ' ')
    RES+="INFO  container layer order (app first): ${ORDER:-unknown}\n"
    HORDER=$($VK VK_LOADER_DEBUG=layer vulkaninfo --summary 2>&1 | grep 'Insert instance layer' | sed 's/.*layer "VK_LAYER_//;s/".*//' | tac | tr '\n' ' ')
    RES+="INFO  mali-vk layer order (app first):   ${HORDER:-unknown}\n"
else
    RES+="SKIP  container-* (no Steam Linux Runtime 4 arm64 or bubblepatch bwrap)\n"
fi
# ---- DRI3 zero-copy (--with-dri3): test Xwayland, glamor on Zink/libmali + dmabuf-export ----
if [ $DRI3 = 1 ]; then
    before=$(ls /tmp/.X11-unix)
    ( unset GALLIUM_DRIVER VTEST_SOCKET_NAME LIBGL_ALWAYS_SOFTWARE VN_DEBUG
      exec env MESA_LOADER_DRIVER_OVERRIDE=zink ZINK_DEBUG=quiet MALI_DMABUF_EXPORT=1 \
        VK_DRIVER_FILES=$ICD VK_ICD_FILENAMES=$ICD VK_ADD_IMPLICIT_LAYER_PATH=$L \
        sommelier -X --glamor --force-drm-device="${MALI_DRM_RENDER_NODE:-$(ls /dev/dri/renderD* | head -n 1)}" --display=/run/chrome/wayland-0 \
        --noop-driver --enable-linux-dmabuf --xwayland-path=/usr/bin/Xwayland -- sleep 300 ) > "$LOG/xwayland-dri3.txt" 2>&1 &
    XPID=$!
    D=""; for i in $(seq 1 50); do sleep 0.2; n=$(comm -13 <(echo "$before") <(ls /tmp/.X11-unix) | head -1); [ -n "$n" ] && { D=":${n#X}"; break; }; done
    sleep 1
    check dri3-xdpyinfo    '^    DRI3$'                           env DISPLAY=$D xdpyinfo
    check dri3-vkcube      'using DRI3 zero-copy presenter'         sh -c "$VK DISPLAY=$D VULKAN_WSI_DEBUG_LEVEL=3 vkcube --wsi xcb --c 120"
    check dri3-vkmark-fifo 'FPS: (5[0-9]|6[0-9])\b'                $VK DISPLAY=$D vkmark --winsys xcb -p fifo -b cube:duration=3
    check dri3-vkmark-mailbox 'FPS: (1[5-9][0-9]|[2-9][0-9]{2}|[0-9]{4,})\b'   $VK DISPLAY=$D vkmark --winsys xcb -s 1920x1080 -p mailbox -b cube:duration=4
    check dri3-xwayland-alive 'alive'                               sh -c "kill -0 $XPID && echo alive"
    kill $XPID 2>/dev/null
fi
# ---- memory watchdog (fake game + fake PSI file; repository wrappers/library) ----
printf 'some avg10=90.00 avg60=50 avg300=10 total=1\nfull avg10=80.00 avg60=40 avg300=5 total=1\n' > "$W/psi-high"
GUARD="env MALI_GUARD_LIB=$REPO/steam/mali-game-guard.sh MALI_PROFILE_LIB=$REPO/steam/mali-mem-profile.sh"
[ $INSTALLED = 1 ] && GUARD="env"
WRAP() { [ $INSTALLED = 1 ] && echo "/usr/local/bin/$1" || echo "$REPO/steam/$1"; }
check guard-vkd3d-psi-kill 'WATCHDOG: memory pressure PSI' sh -c "SteamGameId=t1 MALI_VKD3D_LOG=$W/g1.log MALI_VKD3D_PSI_FILE=$W/psi-high $GUARD sh $(WRAP mali-vkd3d) sh -c 'sleep 15 & wait'; sleep 2; cat $W/g1.log.wmark"
check guard-vkd3d-restore  'restored to 10$|restored to [0-9]+$' sh -c "SteamGameId=t2 MALI_VKD3D_LOG=$W/g2.log $GUARD sh $(WRAP mali-vkd3d) sh -c 'sleep 3 & wait'; sleep 3; cat $W/g2.log.wmark"
check guard-proton-psi-nosysctl '^SYSCTL-UNCHANGED.*WATCHDOG' sh -c "a=\$(cat /proc/sys/vm/min_free_kbytes); SteamGameId=t3 MALI_PROTON_LOG=$W/g3.log MALI_VKD3D_PSI_FILE=$W/psi-high $GUARD sh $(WRAP mali-proton) sh -c 'cat /proc/sys/vm/min_free_kbytes > $W/g3.during; sleep 15 & wait'; sleep 2; [ \"\$(cat $W/g3.during)\" = \"\$a\" ] && printf 'SYSCTL-UNCHANGED '; cat $W/g3.log.wmark | tr '\\n' ' '"
# memory profiles: simulated RAM sizes; 16 GB must keep the reference values
# (.wmark joined on one line: a 'watermarks ... compensates' line may come first,
#  depending on the machine's current free memory)
for p in "15372 large 4096 1200" "7680 medium 2048 800" "3800 small 1024 500"; do
    set -- $p
    check "mem-profile-$2" "HEAP=$3 DXVK=dxgi.maxDeviceMemory = $3 .*profile $2 \\(heap $3 MiB, watchdog floor $4 MiB" \
        sh -c "SteamGameId=p$1 MALI_MEM_TOTAL_MB=$1 MALI_VKD3D_LOG=$W/p$1.log MALI_VKD3D_WATERMARK=0 MALI_VKD3D_MIN_FREE_KB=0 $GUARD sh $(WRAP mali-vkd3d) sh -c 'printf \"HEAP=\$MALI_COMPAT_HEAP_SIZE_MB DXVK=\$DXVK_CONFIG \"; sleep 2 & wait'; sleep 1; cat $W/p$1.log.wmark | tr '\\n' ' '"
done
# separate wrappers: DX9-11 (mali-dxvk) and DX12 (mali-vkd3d) keep their own defaults
SHOWENV='printf "INFLIGHT=$MALI_COMPAT_MAX_INFLIGHT TRANSCODE=$MALI_COMPAT_BC_TRANSCODE FL=$VKD3D_FEATURE_LEVEL TEXEL=$MALI_COMPAT_FAKE_TEXEL_ALIGN BC=$MALI_COMPAT_EMULATE_BC RB2=$MALI_COMPAT_FAKE_ROBUSTNESS2 HEAP=$MALI_COMPAT_HEAP_SIZE_MB WINED3D=${PROTON_USE_WINED3D:-0} "'
check wrapper-dxvk-defaults '^INFLIGHT=0 TRANSCODE=0 FL= TEXEL= BC=1 RB2=1 HEAP=4096 WINED3D=0 .*profile large' \
    sh -c "SteamGameId=w1 MALI_MEM_TOTAL_MB=15372 MALI_DXVK_LOG=$W/w1.log MALI_VKD3D_WATERMARK=0 MALI_VKD3D_MIN_FREE_KB=0 PROTON_USE_WINED3D=1 $GUARD sh $(WRAP mali-dxvk) sh -c '$SHOWENV; sleep 2 & wait'; sleep 1; cat $W/w1.log.wmark | tr '\\n' ' '"
check wrapper-vkd3d-defaults '^INFLIGHT=3 TRANSCODE=1 FL=12_0 TEXEL=1 BC=1 RB2=1 HEAP=4096 WINED3D=0 .*profile large' \
    sh -c "SteamGameId=w2 MALI_MEM_TOTAL_MB=15372 MALI_VKD3D_LOG=$W/w2.log MALI_VKD3D_WATERMARK=0 MALI_VKD3D_MIN_FREE_KB=0 $GUARD sh $(WRAP mali-vkd3d) sh -c '$SHOWENV; sleep 2 & wait'; sleep 1; cat $W/w2.log.wmark | tr '\\n' ' '"
# ---- BC transcode disk cache (needs upstream etcpak's BC encoders, cloned like run-bench.sh) ----
ETCPAK="${ETCPAK:-$HOME/src/etcpak}"
[ -f "$ETCPAK/ProcessDxtc.cpp" ] || { git clone -q https://github.com/wolfpld/etcpak.git "$ETCPAK" && git -C "$ETCPAK" checkout -q 3d716e1; } > "$LOG/etcpak-clone.txt" 2>&1
if [ -f "$ETCPAK/ProcessDxtc.cpp" ] && (
    E=$ETCPAK; X="$E/ProcessDxtc.cpp $E/bc7enc.cpp $E/Tables.cpp $E/ProcessRGB.cpp $E/Dither.cpp"
    g++ -O2 -std=c++17 -w -I"$VKH/include" -I"$E" -o "$B/etc_gpu_test" "$T/etc/etc_gpu_test.cpp" $X -lvulkan -lpthread &&
    g++ -O2 -std=c++17 -w -I"$VKH/include" -I"$E" -o "$B/bc_upload_perf" "$T/perf/bc_upload_perf.cpp" $X -lvulkan -lpthread &&
    glslc "$T/etc/fetch.comp" -o "$B/fetch.spv" ) > "$LOG/build-bccache.txt" 2>&1; then
BCC="$VK MALI_COMPAT_EMULATE_BC=1 MALI_COMPAT_BC_TRANSCODE=1 XDG_CACHE_HOME=$W/xdg MALI_COMPAT_BC_CACHE_MIN_KB=0"
# same GPU result with the cache off, empty and full; the full run must hit
check bc-cache-identical 'IDENTICAL [1-9][0-9]* hits' sh -c "
    $BCC MALI_COMPAT_BC_CACHE=0 ./etc_gpu_test 2>&1 | grep -E 'PSNR|RESULT' > off.txt
    $BCC ./etc_gpu_test 2>&1 | grep -E 'PSNR|RESULT' > cold.txt; sleep 1
    $BCC ./etc_gpu_test > warm.log 2>&1; grep -E 'PSNR|RESULT' warm.log > warm.txt
    grep -q 'RESULT: ALL OK' off.txt && cmp -s off.txt cold.txt && cmp -s off.txt warm.txt &&
    echo IDENTICAL \$(grep -o '[0-9][0-9]* hits,' warm.log | tail -1)"
# a full cache makes the 16 x BC3 2048^2 upload at least 3x faster
check bc-cache-speed 'FASTER' sh -c "
    rm -rf $W/xdg; c=\$($BCC ./bc_upload_perf 16 2>&1 | sed -n 's/^submit 0 .*vkQueueSubmit \([0-9]*\) ms.*/\1/p'); sleep 1
    w=\$($BCC ./bc_upload_perf 16 2>&1 | sed -n 's/^submit 0 .*vkQueueSubmit \([0-9]*\) ms.*/\1/p')
    echo cold=\$c warm=\$w; [ \$((w * 3)) -lt \$c ] && echo FASTER"
# a damaged entry (data or size) is a miss: removed, then rewritten identical
check bc-cache-corrupt 'CORRUPT-IGNORED' sh -c "
    f=\$(ls -S $W/xdg/mali-compat/etc2/*.etc | head -1); ref=\$(md5sum < \$f)
    dd if=/dev/urandom of=\$f bs=1 count=16 seek=4000 conv=notrunc 2>/dev/null
    $BCC ./bc_upload_perf 1 2>&1 | grep -q '^submit 2' && sleep 1 && [ \"\$(md5sum < \$f)\" = \"\$ref\" ] && echo data-ok &&
    truncate -s 100 \$f && $BCC ./bc_upload_perf 1 2>&1 | grep -q '^submit 2' && sleep 1 &&
    [ \"\$(md5sum < \$f)\" = \"\$ref\" ] && echo CORRUPT-IGNORED"
else
    RES+="SKIP  bc-cache-* (etcpak or build failed, see $LOG/build-bccache.txt)\n"
fi
if [ $FAULTS = 1 ]; then
check fault-exit-on-device-lost 'EXIT_ON_DEVICE_LOST -> killing process' \
      $VK MALI_COMPAT_FAULT_REPORT=1 MALI_COMPAT_CLAMP_NOATT=0 MALI_COMPAT_EXIT_ON_DEVICE_LOST=1 NOATT_KEEP_SECONDS=15 ./noatt_test 65536 65536 256
check fault-no-exit-by-default 'still running after 3 s' \
      $VK MALI_COMPAT_CLAMP_NOATT=0 NOATT_KEEP_SECONDS=3 ./noatt_test 65536 65536 256
fi
echo; printf "$RES"
if [ $fail = 0 ] && [ -z "${KEEP_TEST_DIR:-}" ]; then
    rm -rf "$W"; echo "== $pass OK, $fail FAIL"
else
    echo "== $pass OK, $fail FAIL  (logs: $LOG)"
fi
[ $fail = 0 ]
