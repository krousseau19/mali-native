// Forces registration of the Vulkan backend inside LM Studio's llama-server
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dlfcn.h>
#include <libgen.h>
#include <unistd.h>
typedef void *(*load_fn)(const char *);
__attribute__((constructor)) static void vkshim_init(void) {
    if (getenv("LMS_VKSHIM_DISABLE")) return;
    char exe[4096]; ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n <= 0) return; exe[n] = 0;
    char path[4200]; snprintf(path, sizeof path, "%s/libggml-vulkan.so", dirname(exe));
    load_fn f = (load_fn)dlsym(RTLD_DEFAULT, "ggml_backend_load");
    if (!f) { fprintf(stderr, "vkshim: ggml_backend_load not found\n"); return; }
    void *r = f(path);
    fprintf(stderr, "vkshim: loading %s -> %s\n", path, r ? "OK" : "FAILED");
}
