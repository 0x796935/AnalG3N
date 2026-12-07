/* Host test for the display-hook pass-through logic (x86-64, no device). */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define ODJI_DISPLAY_HOOK_TEST 1
#include "display_hook.c"

static int calls;
static void *last_h;
static int last_plane;
static void *last_buf;

static int fake_push(void *h, int plane, void *buf)
{
    calls++;
    last_h = h;
    last_plane = plane;
    last_buf = buf;
    return 42;
}

int main(void)
{
    unsigned long n = 0;
    assert(dh_forward(NULL, (void *)1, 4, (void *)2, &n) == 0);
    assert(n == 1);

    n = 0;
    int r = dh_forward(fake_push, (void *)0xAA, 4, (void *)0xBB, &n);
    assert(r == 42 && n == 1 && calls == 1);
    assert(last_h == (void *)0xAA && last_plane == 4 && last_buf == (void *)0xBB);

    /* the exported interposition forwards through g_real and counts */
    g_real = fake_push;
    g_pushes = 0;
    assert(duss_hal_display_push_frame((void *)0xCC, 5, (void *)0xDD) == 42);
    assert(g_pushes == 1 && last_plane == 5 && last_h == (void *)0xCC);

    /* pre-push callback runs before the real push */
    static int pre_calls;
    void pre(void) { pre_calls++; }
    odji_display_hook_set_pre_push(pre);
    assert(duss_hal_display_push_frame((void *)0xEE, 6, (void *)0xFF) == 42);
    assert(pre_calls == 1 && g_pushes == 2 && last_plane == 6);
    odji_display_hook_set_pre_push(NULL);

    /* repush re-presents the captured arguments through the real function */
    calls = 0;
    assert(odji_display_hook_repush() == 42);
    assert(calls == 1 && last_plane == 6 && last_h == (void *)0xEE);

    printf("test_display_hook: OK\n");
    return 0;
}
