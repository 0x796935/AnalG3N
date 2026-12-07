/* odji hook kit — the atomic one-word detour pattern (natartos lesson 1).
 *
 * A small, shared inline-hook helper: encode a 16-byte absolute jump
 * (`ldr x16,#8; br x16; <target>`), patch an entry point with mprotect when
 * allowed, otherwise write through our own /proc/self/mem (SELinux execmod
 * denies mprotect on file-backed code). Header-only so a host test can check
 * the encoding without a device.
 *
 * MIT, original code. The pattern is generic; no natartos/E420Z code copied.
 */
#ifndef ODJI_HOOKKIT_H
#define ODJI_HOOKKIT_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <dlfcn.h>
#include <sys/mman.h>

#define ODJI_HK_JUMP_LEN 16

static inline void odji_hk_encode_jump(uint8_t *out, uint64_t target)
{
    uint32_t insn[2] = {0x58000050u, 0xD61F0200u}; /* ldr x16,#8; br x16 */
    memcpy(out, insn, 8);
    memcpy(out + 8, &target, 8);
}

/* Pure helper for host tests: write the jump into a writable buffer. */
static inline void odji_hk_patch_buffer(uint8_t *buf, size_t n, uint64_t target)
{
    if (n >= ODJI_HK_JUMP_LEN)
        odji_hk_encode_jump(buf, target);
}

#if defined(__aarch64__)
static inline int odji_hk_patch_entry(void *target, void *hook)
{
    uint8_t jump[ODJI_HK_JUMP_LEN];
    odji_hk_encode_jump(jump, (uint64_t)hook);
    long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0) ps = 4096;
    void *page = (void *)((uintptr_t)target & ~((uintptr_t)ps - 1));
    if (mprotect(page, (size_t)ps, PROT_READ | PROT_WRITE | PROT_EXEC) == 0) {
        memcpy(target, jump, ODJI_HK_JUMP_LEN);
        __builtin___clear_cache((char *)target,
                                (char *)target + ODJI_HK_JUMP_LEN);
        mprotect(page, (size_t)ps, PROT_READ | PROT_EXEC);
        return 0;
    }
    int saved = errno;
    int fd = open("/proc/self/mem", O_RDWR);
    if (fd < 0) { errno = saved; return -1; }
    ssize_t w = pwrite(fd, jump, ODJI_HK_JUMP_LEN, (off_t)(uintptr_t)target);
    close(fd);
    if (w != ODJI_HK_JUMP_LEN) { errno = saved; return -1; }
    __builtin___clear_cache((char *)target, (char *)target + ODJI_HK_JUMP_LEN);
    return 0;
}
#endif

/* Forwarding hook: save the first 16 bytes, build a trampoline that runs
 * them and jumps back to target+16, then patch the entry to the hook. The
 * hook calls the trampoline to reach the original function. */
static inline void odji_hk_build_trampoline(uint8_t *out, const uint8_t *saved,
                                            uint64_t resume)
{
    memcpy(out, saved, ODJI_HK_JUMP_LEN);
    odji_hk_encode_jump(out + ODJI_HK_JUMP_LEN, resume);
}

#if defined(__aarch64__)
static inline void *odji_hk_install_forward(void *target, void *hook)
{
    uint8_t saved[ODJI_HK_JUMP_LEN];
    memcpy(saved, target, ODJI_HK_JUMP_LEN);
    void *tr = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (tr == MAP_FAILED) return NULL;
    odji_hk_build_trampoline((uint8_t *)tr, saved,
                             (uint64_t)target + ODJI_HK_JUMP_LEN);
    if (mprotect(tr, 4096, PROT_READ | PROT_EXEC) != 0) {
        munmap(tr, 4096);
        return NULL;
    }
    if (odji_hk_patch_entry(target, hook) != 0) {
        munmap(tr, 4096);
        return NULL;
    }
    return tr;
}
#endif

/* dlopen without RTLD_NOLOAD: on this linker NOLOAD returns NULL even when
 * the library is loaded, which silently resolves to our own preload symbols.
 * The soname form returns the existing handle (same soname). */
static inline void *odji_hk_resolve_lib(const char *soname, const char *path)
{
    void *h = dlopen(soname, RTLD_NOW);
    if (!h && path) h = dlopen(path, RTLD_NOW);
    return h;
}

static inline void *odji_hk_resolve(void *lib, const char *sym)
{
    if (!sym) return NULL;
    return lib ? dlsym(lib, sym) : dlsym(RTLD_DEFAULT, sym);
}

#endif /* ODJI_HOOKKIT_H */
