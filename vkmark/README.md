# vkmark/ — fixed vkmark build

`mali-vk vkmark` crashed immediately (SIGSEGV) with vkmark 2025.01 (Arch package). Not a Mali
stack bug: vkmark probes each window-system plugin; the `display` plugin creates an instance
with `VK_KHR_display`, which libmali lacks, and in 2025.01 that exception is thrown outside the
probe's try/catch, after `display.so` was unloaded. Fixed upstream by commit `adf1aa3`
("display: Properly handle Vulkan errors during probing"), not in a release yet.

```sh
sh vkmark/build-vkmark.sh        # vkmark 83a128d -> ~/.local/bin/vkmark (required by tools/run-tests.sh)
```
Builds against Vulkan-Headers v1.4.304 (1.4.33x headers break vkmark's vulkan.hpp code).
`~/.local/bin` must come first in `PATH`; `/usr/bin/vkmark` is left untouched.
Uninstall: `rm -rf ~/.local/bin/vkmark ~/.local/lib64/vkmark ~/.local/share/vkmark`.

Results: `../benchmarks/results-2026-11-24.txt`.
