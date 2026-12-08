/* Host test for the compositor-hook dispatch (x86-64, no device). */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define ODJI_COMPOSITOR_TEST 1
#include "compositor_hook.c"

static int calls;
static void *last_fb;

static void fake_blit(void *fb)
{
    calls++;
    last_fb = fb;
}

int main(void)
{
    volatile unsigned long n = 0;
    ch_dispatch(fake_blit, (void *)0x1234, &n);
    assert(n == 1 && calls == 1 && last_fb == (void *)0x1234);
    ch_dispatch(NULL, NULL, &n);
    assert(n == 2 && calls == 1);
    printf("test_compositor_hook: OK\n");
    return 0;
}
