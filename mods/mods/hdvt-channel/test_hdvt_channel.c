/*
 * Host test for mod_hdvt_channel (x86-64, no device).
 *
 * Provides fake HdvtManager symbols (the mangled getInstance name) and a fake
 * singleton buffer, then exercises the list/seed/clear logic through the
 * mod's test hooks. Compile with -rdynamic so dlsym(RTLD_DEFAULT, ...) finds
 * the stubs.
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <assert.h>

#include "../../api.h"

/* The mod's offsets; keep in sync with hdvt_channel.c. */
#define OFF_COUNT 0x4a
#define OFF_LIST  0x4b

static unsigned char fake[0x400];

/* Test hooks exported by hdvt_channel.c under -DODJI_HDVT_TEST. */
void odji_hdvt_test_poll(void);
void odji_hdvt_test_readonly(int v);
int  odji_hdvt_test_seed(const uint16_t *nfs, int n);

/* Mangled symbol expected by the mod. */
void *fake_getInstance(void) __asm__("_ZN11HdvtManager11getInstanceEv");
void *fake_getInstance(void)
{
    return fake;
}

static void put16(size_t off, uint16_t v)
{
    memcpy(fake + off, &v, sizeof v);
}

static uint16_t get16(size_t off)
{
    uint16_t v;
    memcpy(&v, fake + off, sizeof v);
    return v;
}

int main(void)
{
    /* Pre-load a plausible stock list: two channels. */
    memset(fake, 0, sizeof fake);
    fake[0x1c] = 3;       /* band */
    fake[0x1d] = 1;       /* bandwidth */
    put16(OFF_LIST + 0, 2613);
    put16(OFF_LIST + 2, 5);
    put16(OFF_LIST + 4, 2291);
    put16(OFF_LIST + 6, 7);
    fake[OFF_COUNT] = 2;

    const odji_mod_t *m = odji_mod_entry();
    assert(m != NULL);
    assert(m->api_version == ODJI_MOD_API_VERSION);
    assert(m->init != NULL);
    assert(m->init() == 0);

    /* poll_once() resolves the singleton via the fake symbol. */
    odji_hdvt_test_poll();
    odji_hdvt_test_readonly(0);

    /* Seed the 5.8 GHz plan through the test hook. */
    const uint16_t plan[] = {2584, 2619, 2653};
    assert(odji_hdvt_test_seed(plan, 3) == 3);
    assert(fake[OFF_COUNT] == 3);
    assert(get16(OFF_LIST + 0) == 2584);
    assert(get16(OFF_LIST + 2) == 0);
    assert(get16(OFF_LIST + 4) == 2619);
    assert(get16(OFF_LIST + 8) == 2653);
    /* Slots beyond the seed must be zeroed. */
    assert(get16(OFF_LIST + 12) == 0);
    assert(get16(OFF_LIST + 3 * 4) == 0);

    /* Clear. */
    assert(odji_hdvt_test_seed(NULL, 0) == 0);
    assert(fake[OFF_COUNT] == 0);

    /* Read-only gate: seed must be refused and leave the count at 0. */
    odji_hdvt_test_readonly(1);
    assert(odji_hdvt_test_seed(plan, 3) == -1);
    assert(fake[OFF_COUNT] == 0);

    /* Re-enable and seed more than 16: must clamp to 16. */
    odji_hdvt_test_readonly(0);
    uint16_t many[20];
    for (int i = 0; i < 20; i++) many[i] = (uint16_t)(2500 + i);
    assert(odji_hdvt_test_seed(many, 20) == 16);
    assert(fake[OFF_COUNT] == 16);
    assert(get16(OFF_LIST + 15 * 4) == 2500 + 15);

    m->exit();
    printf("test_hdvt_channel: OK\n");
    return 0;
}
