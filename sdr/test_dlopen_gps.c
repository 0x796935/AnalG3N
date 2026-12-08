#include <stdio.h>
#include <dlfcn.h>
#include <stdint.h>
struct hw_module_t {
    uint32_t tag;
    uint16_t module_api_version;
    uint16_t hal_api_version;
    const char *id;
    const char *name;
    const char *author;
};
int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1] : "/vendor/lib64/gps.default.so";
    void *h = dlopen(path, RTLD_NOW);
    if (!h) {
        fprintf(stderr, "dlopen(%s) FAILED: %s\n", path, dlerror());
        return 1;
    }
    struct hw_module_t *hmi = (struct hw_module_t *)dlsym(h, "HMI");
    if (!hmi) {
        fprintf(stderr, "dlsym(HMI) FAILED: %s\n", dlerror());
        return 2;
    }
    printf("OK! dlopen(%s) + HMI: tag=0x%08x id=%s name=%s\n",
           path, hmi->tag, hmi->id ? hmi->id : "(null)", hmi->name ? hmi->name : "(null)");
    void *hb = dlopen("libodji_boot.so", RTLD_NOW | RTLD_NOLOAD);
    printf("libodji_boot.so loaded in process: %s (%p)\n", hb ? "YES" : "NO", hb);
    return hb ? 0 : 3;
}
