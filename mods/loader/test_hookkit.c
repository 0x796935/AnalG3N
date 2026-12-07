/* Host test for mods/hookkit.h: jump encoding, buffer patch, lib resolve. */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <dlfcn.h>

#include "../hookkit.h"

int main(void)
{
    int fail = 0;
    uint8_t buf[32];
    memset(buf, 0xAA, sizeof buf);

    odji_hk_encode_jump(buf, 0x123456789ABCDEF0ULL);
    uint32_t a, b;
    uint64_t t;
    memcpy(&a, buf, 4);
    memcpy(&b, buf + 4, 4);
    memcpy(&t, buf + 8, 8);
    if (a != 0x58000050u || b != 0xD61F0200u || t != 0x123456789ABCDEF0ULL) {
        printf("test_hookkit: FAIL encoding %08x %08x %llx\n", a, b,
               (unsigned long long)t);
        fail = 1;
    }

    memset(buf, 0xAA, sizeof buf);
    odji_hk_patch_buffer(buf, sizeof buf, 0x42);
    memcpy(&t, buf + 8, 8);
    if (t != 0x42) {
        printf("test_hookkit: FAIL patch_buffer %llx\n",
               (unsigned long long)t);
        fail = 1;
    }

    /* forwarding trampoline: saved prologue + jump back to resume */
    uint8_t saved[ODJI_HK_JUMP_LEN], tr[ODJI_HK_JUMP_LEN * 2];
    for (int i = 0; i < ODJI_HK_JUMP_LEN; i++) saved[i] = (uint8_t)(0x40 + i);
    odji_hk_build_trampoline(tr, saved, 0xCAFEBABEULL);
    if (memcmp(tr, saved, ODJI_HK_JUMP_LEN) != 0) {
        printf("test_hookkit: FAIL trampoline prologue\n");
        fail = 1;
    }
    memcpy(&t, tr + ODJI_HK_JUMP_LEN + 8, 8);
    if (t != 0xCAFEBABEULL) {
        printf("test_hookkit: FAIL trampoline resume %llx\n",
               (unsigned long long)t);
        fail = 1;
    }

    void *lib = odji_hk_resolve_lib("libc.so.6", "libc.so");
    void *p = odji_hk_resolve(lib, "getpid");
    if (!p) {
        printf("test_hookkit: FAIL resolve getpid\n");
        fail = 1;
    }

    if (!fail)
        printf("test_hookkit: OK (jump, patch, resolve)\n");
    return fail;
}
