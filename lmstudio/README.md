# lmstudio/ — LM Studio with Vulkan on native Mali

LM Studio publishes no Vulkan runtime for Linux ARM64 (CPU and CUDA only). This directory
adds one, built from the same llama.cpp as the official CPU runtime.

## Install
1. Extract the LM Studio AppImage (tested 0.4.28-2 arm64) to `~/Applications/lmstudio`
   (`./LM-Studio-*.AppImage --appimage-extract && mv squashfs-root ~/Applications/lmstudio`).
2. Start it once (`lmstudio/lmstudio-venus.sh`) and let it download its CPU runtime
   `llama.cpp-linux-arm64` **2.82.0**.
3. `tools/install.sh lmstudio` (or `sh lmstudio/install.sh`).
4. Start `~/Applications/lmstudio-mali.sh`, then select the runtime
   `llama.cpp-linux-arm64-vulkan-mali` (Developer > Runtimes, or
   `lms runtime select llama.cpp-linux-arm64-vulkan-mali@2.82.0`), and set GPU offload to max.

## What `install.sh` does
- Builds `libggml-vulkan.so` (llama.cpp's Vulkan backend) with `build-ggml-vulkan.sh`, at the
  llama.cpp commit the LM Studio runtime was built from (2.82.0: `1094646c1` = b12665): only
  the `ggml-vulkan` target, ~2 min on 8 cores, sources and result kept in `~/src/llama.cpp-lms`
  (`LLAMA_BUILD_DIR`), so later installs reuse it. Needs `git cmake ninja glslc` (packages of
  the main README); Vulkan-Headers v1.4.369 and SPIRV-Headers are cloned into a private prefix.
  The backend has no CPU-specific code (`GGML_NATIVE=OFF`; the shaders are SPIR-V compiled by
  libmali at run time), so the result is the same for every ARM64 Chromebook.
- Runtime `~/.lmstudio/extensions/backends/llama.cpp-linux-arm64-vulkan-mali-2.82.0` = copy
  of the official CPU runtime + that `libggml-vulkan.so` (patchelf:
  `NEEDED libggml-base.so`, `RUNPATH $ORIGIN`), new name in `backend-manifest.json`,
  `libggml-vulkan.so` added to `engine-protocol-server-artifacts.json`.
- LM Studio's `llama-server` never calls `ggml_backend_load_all` (`GGML_BACKEND_PATH` is
  ignored -> "no usable GPU found"). It is renamed `llama-server.real`; the new `llama-server`
  script preloads `libvkshim.so` (`vkshim.c`: a constructor that calls
  `ggml_backend_load(<dir>/libggml-vulkan.so)`). Log: `/tmp/lms-vk-server.log`.
  `LMS_VKSHIM_DISABLE=1` disables it.
- `~/Applications/lmstudio-shims/libgpushim.so` (`gpushim.cpp`): the app's hardware survey
  (`liblmstudiocore.so`, `SurveyGpus`) is built without Vulkan on ARM64. The shim redefines
  `lm_studio::system::SurveyGpus()` (called through the PLT) and returns the real Vulkan GPUs,
  so the UI shows the GPU offload slider. Structure layout taken from the disassembly of the
  2.82.0 runtime: re-check it before using the shim with another version.
  `LMS_GPUSHIM_VRAM_MB=8192` (reported VRAM), `LMS_GPUSHIM_DISABLE=1`.
- Launchers `lmstudio-mali.sh` (mali-vk + shim) and `lmstudio-venus.sh` (default Vulkan).

## Performance
libmali's `KHR_cooperative_matrix` path is slow: with it, prompt processing on the GPU is
slower than on the CPU. The `llama-server` wrapper therefore sets `GGML_VK_DISABLE_COOPMAT=1`
(about 3x faster prompt processing; `LMS_VK_COOPMAT=1` re-enables it). Token generation is
memory-bound and about the same on CPU and GPU.

## Another runtime version
The Vulkan backend must come from the same llama.cpp commit as the runtime's
`libggml-base.so`. For another LM Studio runtime version, find its llama.cpp commit (build
number in LM Studio's runtime notes) and run
`LMS_VER=<version> LLAMA_COMMIT=<commit> sh lmstudio/install.sh`. `gpushim.cpp` also depends
on the runtime's internal structure layout (see above).
