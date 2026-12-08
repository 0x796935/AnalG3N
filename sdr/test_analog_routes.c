/* Host test for analog_routes.c — antenna modes, route toggles, diversity. */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "analog_routes.h"

static int fails;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s\n", msg); fails++; } } while (0)

int main(void)
{
    CHECK(odji_ant_parse("auto") == ODJI_ANT_AUTO, "parse auto");
    CHECK(odji_ant_parse("ANT2") == ODJI_ANT_ANT2, "parse ANT2 case-insensitive");
    CHECK(odji_ant_parse("ant2") == ODJI_ANT_ANT2, "parse ant2");
    CHECK(odji_ant_parse("ant3") == ODJI_ANT_ANT3, "parse ant3");
    CHECK(odji_ant_parse("rx0")  == ODJI_ANT_RX0,  "parse rx0");
    CHECK(odji_ant_parse("rx1")  == ODJI_ANT_RX1,  "parse rx1");
    CHECK(odji_ant_parse("mimo") == ODJI_ANT_MIMO, "parse mimo");
    CHECK(odji_ant_parse("mimo01") == ODJI_ANT_MIMO01, "parse mimo01");
    CHECK(odji_ant_parse("combine") == ODJI_ANT_COMBINE, "parse combine");
    CHECK(odji_ant_parse("div")  == ODJI_ANT_DIV,  "parse div");
    CHECK(odji_ant_parse("6")    == ODJI_ANT_DIV,  "parse numeric");
    CHECK(odji_ant_parse("bogus") == ODJI_ANT_COUNT, "reject bogus");

    CHECK(odji_route_parse("host16") == ODJI_ROUTE_HOST_I16, "route host16");
    CHECK(odji_route_parse("host16raw") == ODJI_ROUTE_HOST_I16_RAW, "route host16raw");
    CHECK(odji_route_parse("host8")  == ODJI_ROUTE_HOST_I8,  "route host8");
    CHECK(odji_route_parse("ap8")    == ODJI_ROUTE_AP_S8,    "route ap8");
    CHECK(odji_route_parse("raw")    == ODJI_ROUTE_RAW,      "route raw");
    CHECK(odji_route_parse("3")      == ODJI_ROUTE_RAW,      "route numeric");
    CHECK(odji_route_parse("4")      == ODJI_ROUTE_HOST_I16_RAW, "route numeric 4");
    CHECK(odji_route_parse("nope")   == ODJI_ROUTE_COUNT,    "route bogus");
    CHECK(strcmp(odji_route_label(ODJI_ROUTE_AP_S8), "AP8") == 0, "route label");

    CHECK(odji_ant_mask_for(ODJI_ANT_ANT2, 0) == 0x04, "n3 ant2 mask");
    CHECK(odji_ant_mask_for(ODJI_ANT_ANT3, 0) == 0x08, "n3 ant3 mask");
    CHECK(odji_ant_mask_for(ODJI_ANT_RX0, 0) == 0x0c, "n3 rx0 falls back to auto pair");
    CHECK(odji_ant_mask_for(ODJI_ANT_RX0, 1) == 0x01, "g3 rx0 mask");
    CHECK(odji_ant_mask_for(ODJI_ANT_RX1, 1) == 0x02, "g3 rx1 mask");
    CHECK(odji_ant_mask_for(ODJI_ANT_DIV, 1) == 0x0c, "div pair mask");
    CHECK(odji_ant_mask_for(ODJI_ANT_MIMO01, 1) == 0x03, "mimo01 pair mask");
    CHECK(odji_ant_mask_for(ODJI_ANT_MIMO01, 0) == 0x0c, "n3 mimo01 falls back");
    CHECK(odji_ant_mask_for(ODJI_ANT_COMBINE, 1) == 0x0c, "combine pair mask");
    CHECK(odji_ant_is_pair(ODJI_ANT_MIMO), "mimo is pair");
    CHECK(odji_ant_is_pair(ODJI_ANT_MIMO01), "mimo01 is pair");
    CHECK(odji_ant_is_pair(ODJI_ANT_DIV), "div is pair");
    CHECK(odji_ant_is_pair(ODJI_ANT_COMBINE), "combine is pair");
    CHECK(!odji_ant_is_pair(ODJI_ANT_ANT2), "ant2 is single");

    uint32_t masks[8];
    int n3 = odji_ant_scan_masks(0, masks, 8);
    CHECK(n3 == 2 && masks[0] == 0x04 && masks[1] == 0x08, "n3 scan masks");
    int g3 = odji_ant_scan_masks(1, masks, 8);
    CHECK(g3 == 4 && masks[0] == 0x01 && masks[3] == 0x08, "g3 scan masks");

    /* Diversity: chain 1 is 10x stronger. */
    static int16_t iq[4096 * 4];
    for (int k = 0; k < 4096; k++) {
        iq[4 * k + 0] = (int16_t)((k & 1) ? 100 : -100);
        iq[4 * k + 1] = (int16_t)((k & 2) ? 100 : -100);
        iq[4 * k + 2] = (int16_t)((k & 1) ? 1000 : -1000);
        iq[4 * k + 3] = (int16_t)((k & 2) ? 1000 : -1000);
    }
    uint64_t p0 = 0, p1 = 0;
    int pick = odji_div_choose(iq, 4096, &p0, &p1);
    CHECK(pick == 1, "div picks stronger chain 1");
    CHECK(p1 > p0, "div power ordering");

    /* Swap amplitudes -> chain 0 wins. */
    for (int k = 0; k < 4096; k++) {
        int16_t t0 = iq[4 * k + 0], t1 = iq[4 * k + 1];
        iq[4 * k + 0] = iq[4 * k + 2]; iq[4 * k + 1] = iq[4 * k + 3];
        iq[4 * k + 2] = t0; iq[4 * k + 3] = t1;
    }
    pick = odji_div_choose(iq, 4096, &p0, &p1);
    CHECK(pick == 0, "div picks stronger chain 0");
    CHECK(p0 > p1, "div power ordering 2");

    /* Combine: in-phase lanes align with +1; anti-phase lanes with -1. */
    static int16_t cbuf[4096 * 4], cout[4096 * 2];
    for (int k = 0; k < 4096; k++) {
        cbuf[4 * k + 0] = (int16_t)((k & 1) ? 1000 : -1000);
        cbuf[4 * k + 1] = (int16_t)((k & 2) ? 1000 : -1000);
        cbuf[4 * k + 2] = cbuf[4 * k + 0];
        cbuf[4 * k + 3] = cbuf[4 * k + 1];
    }
    int32_t dot = 0;
    int cs = odji_combine_sign(cbuf, 4096, &dot);
    CHECK(cs == 1 && dot > 0, "combine in-phase sign");
    odji_combine_i16(cbuf, 4096, cs, cout);
    CHECK(cout[0] == cbuf[0] && cout[1] == cbuf[1], "combine in-phase output");

    for (int k = 0; k < 4096; k++) {
        cbuf[4 * k + 2] = (int16_t)-cbuf[4 * k + 0];
        cbuf[4 * k + 3] = (int16_t)-cbuf[4 * k + 1];
    }
    cs = odji_combine_sign(cbuf, 4096, &dot);
    CHECK(cs == -1 && dot < 0, "combine anti-phase sign");
    odji_combine_i16(cbuf, 4096, cs, cout);
    CHECK(cout[0] == cbuf[0] && cout[1] == cbuf[1], "combine anti-phase output");

    if (fails) { printf("analog_routes host test: %d FAIL\n", fails); return 1; }
    printf("analog_routes host test: ALL PASS\n");
    return 0;
}
