/* Verify Switch Aircraft Analog FPV row across menu reopens (static EW XStrings). */
#include <assert.h>
#define ODJI_SWITCH_AIRCRAFT_TEST
#include "switch_aircraft.c"

static uint64_t stock[2][SA_ITEM_SIZE / 8];

static int stock_size(void *ds) { (void)ds; return 2; }
static void *stock_at(void *ds, int idx)
{
    (void)ds;
    return idx >= 0 && idx < 2 ? stock[idx] : NULL;
}

static int ew_str_equals(const uint16_t *s, const char *ascii)
{
    if (!s || s[-1] != 0x4557u) return 0;
    size_t i = 0;
    for (; ascii[i]; i++) {
        if (s[i] != (uint16_t)(unsigned char)ascii[i]) return 0;
    }
    return s[i] == 0u;
}

int main(void)
{
    int same_datasource = 0;
    g_orig_size = stock_size;
    g_orig_at = stock_at;
    stock[1][5] = 0x1234; /* Preserve the live row's icon and metadata. */
    stock[1][16] = 0xaaaa;
    stock[1][17] = 0xbbbb;
    assert(hook_uav_size(&same_datasource) == 3);
    assert(hook_uav_at(&same_datasource, 0) == stock[0]);

    for (int reopen = 0; reopen < 8; reopen++) {
        stock[1][5] = 0x1234u + (uint64_t)reopen;
        uint64_t *row = hook_uav_at(&same_datasource, 2);
        assert(row != NULL);
        const uint16_t *title = (const uint16_t *)(uintptr_t)row[16];
        const uint16_t *tag = (const uint16_t *)(uintptr_t)row[17];
        assert(ew_str_equals(title, "Analog FPV"));
        assert(ew_str_equals(tag, "analog_fpv"));
        assert(row[5] == stock[1][5]);
        /* Verify defensive header re-assertion if anything clobbered word -1. */
        g_ew_title_buf[0] = 0;
        g_ew_tag_buf[0] = 0;
    }

    uint64_t *row = hook_uav_at(&same_datasource, 2);
    assert(ew_str_equals((const uint16_t *)(uintptr_t)row[16], "Analog FPV"));
    assert(ew_str_equals((const uint16_t *)(uintptr_t)row[17], "analog_fpv"));
    puts("Switch Aircraft menu reopen/XString regressions: OK");
    return 0;
}
