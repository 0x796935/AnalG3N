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

static const char *fake_sym_name(uint32_t sidx, void *ctx)
{
    const char *const *names = (const char *const *)ctx;
    return (sidx < 5u) ? names[sidx] : NULL;
}

static size_t append_sleb128(uint8_t *dst, size_t pos, int64_t val)
{
    int more = 1;
    while (more) {
        uint8_t byte = (uint8_t)(val & 0x7f);
        val >>= 7;
        if ((val == 0 && (byte & 0x40) == 0) || (val == -1 && (byte & 0x40) != 0)) {
            more = 0;
        } else {
            byte |= 0x80u;
        }
        dst[pos++] = byte;
    }
    return pos;
}

static void test_dynamic_offset_resolvers(void)
{
    /* 1. VMT slot discovery */
    void *vmt[20] = {0};
    int dummy_size = 1, dummy_at = 2;
    vmt[13] = &dummy_size;
    vmt[14] = &dummy_at;
    assert(sa_find_vmt_slot(vmt, 4, 20, &dummy_size) == 13);
    assert(sa_find_vmt_slot(vmt, 4, 20, &dummy_at) == 14);
    assert(sa_find_vmt_slot(vmt, 4, 20, (void *)0xdeadbeefUL) == -1);

    /* 2. APS2 packed .rela.dyn GOT slot discovery */
    const char *syms[5] = {
        "",
        "SomeOtherSym",
        "DuStatusMenuUavSwitchDataSource_OnGetToSetUavType",
        "DuStatusMenuUavSwitchDataSource_OnSetToSetUavType",
        "TrailingSym"
    };
    uint8_t aps2[128];
    size_t p = 0;
    aps2[p++] = 'A'; aps2[p++] = 'P'; aps2[p++] = 'S'; aps2[p++] = '2';
    p = append_sleb128(aps2, p, 4);        /* total relocs = 4 */
    p = append_sleb128(aps2, p, 0x6cc0000);/* initial offset */
    /* Group 1: 1 reloc, grouped by info (R_AARCH64_RELATIVE = 1027, sym 0), flags=1|8 */
    p = append_sleb128(aps2, p, 1);
    p = append_sleb128(aps2, p, 1 | 8);
    p = append_sleb128(aps2, p, 1027);     /* r_info */
    p = append_sleb128(aps2, p, 0x100);    /* offset -> 0x6cc0100 */
    p = append_sleb128(aps2, p, 0x1234);   /* addend */
    /* Group 2: 3 relocs, grouped by offset_delta (+8), ungrouped info, flags=2 */
    p = append_sleb128(aps2, p, 3);
    p = append_sleb128(aps2, p, 2);
    p = append_sleb128(aps2, p, 8);        /* offset delta = +8 each */
    p = append_sleb128(aps2, p, ((int64_t)1 << 32) | SA_R_AARCH64_GLOB_DAT); /* 0x6cc0108 */
    p = append_sleb128(aps2, p, ((int64_t)2 << 32) | SA_R_AARCH64_GLOB_DAT); /* 0x6cc0110 (Get) */
    p = append_sleb128(aps2, p, ((int64_t)3 << 32) | SA_R_AARCH64_GLOB_DAT); /* 0x6cc0118 (Set) */

    uintptr_t off_get = 0, off_set = 0;
    int found = sa_decode_aps2_got(
        aps2, p, fake_sym_name, (void *)syms,
        "DuStatusMenuUavSwitchDataSource_OnGetToSetUavType", &off_get,
        "DuStatusMenuUavSwitchDataSource_OnSetToSetUavType", &off_set);
    assert(found == 2);
    assert(off_get == 0x6cc0110UL);
    assert(off_set == 0x6cc0118UL);

    /* 3. AArch64 field-offset & item-size decoder (shifted firmware simulation) */
    uint32_t get_fn[2]  = { 0xb9400000u | ((0x240u / 4u) << 10), 0xd65f03c0u };
    uint32_t size_fn[3] = { 0xa9bf7bfdu, 0xb9400000u | ((0x280u / 4u) << 10), 0xd65f03c0u };
    uint32_t set_fn[4]  = { 0xd10103ffu, 0xb9400000u | ((0x240u / 4u) << 10),
                            0x39400000u | (0x285u << 10) | (19u << 5) | 8u, 0xd65f03c0u };
    uint32_t item_vmt[10] = { 0x434c4153u, 0, 0, 0, 0, 0, 0, 0, 0xa0u, 0 };
    sa_decode_field_offsets(get_fn, set_fn, size_fn, item_vmt);
    assert(g_off_cur_idx == 0x240);
    assert(g_off_lut_count == 0x280);
    assert(g_off_syncing == 0x285);
    assert(g_item_size == 0xa0u);

    /* Restore default G3 01.00.1600 values for subsequent tests */
    g_off_cur_idx = SA_DS_OFF_CUR_IDX;
    g_off_lut_count = SA_DS_OFF_LUT_COUNT;
    g_off_syncing = SA_DS_OFF_SYNCING;
    g_item_size = SA_ITEM_SIZE;
}

/* MD5 known-answer vectors + per-firmware GOT-delta table sanity. */
static void test_md5_fw_table(void)
{
    char h[33];
    sa_md5_buf("", 0, h);          assert(strcmp(h, "d41d8cd98f00b204e9800998ecf8427e") == 0);
    sa_md5_buf("abc", 3, h);       assert(strcmp(h, "900150983cd24fb0d6963f7d28e17f72") == 0);

    /* Every table entry's set slot is get+8, and selecting it yields the right deltas. */
    for (size_t i = 0; i < sizeof(SA_FW_TABLE) / sizeof(SA_FW_TABLE[0]); i++) {
        assert(SA_FW_TABLE[i].got_set == SA_FW_TABLE[i].got_get + 8u);
        g_got_get_delta = SA_FW_TABLE[i].got_get - SA_FW_TABLE[i].vmt;
        g_got_set_delta = SA_FW_TABLE[i].got_set - SA_FW_TABLE[i].vmt;
        assert(g_got_set_delta == g_got_get_delta + 8u);
    }
    /* Spot-check the three shipped deltas against fw_offset_finder output. */
    assert(SA_FW_TABLE[0].got_get - SA_FW_TABLE[0].vmt == 0x2bb78UL);  /* G3 1600  */
    assert(SA_FW_TABLE[1].got_get - SA_FW_TABLE[1].vmt == 0x128fb0UL); /* G3 62.24 */
    assert(SA_FW_TABLE[2].got_get - SA_FW_TABLE[2].vmt == 0x122608UL); /* N3 0900  */
    puts("MD5 vectors + per-firmware GOT table: OK");
}

int main(void)
{
    test_dynamic_offset_resolvers();
    test_md5_fw_table();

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
