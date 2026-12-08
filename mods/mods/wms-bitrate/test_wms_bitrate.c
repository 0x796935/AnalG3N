#include <assert.h>
#include <stdio.h>
#include <string.h>
#define ODJI_WMS_BITRATE_TEST 1
#include "wms_bitrate.c"

static int calls;
static short last_port;
static unsigned short last_rate;

static int fake_set(short port, unsigned short rate)
{
    calls++;
    last_port = port;
    last_rate = rate;
    return port == 0x1234 ? 0 : -1;
}

int main(void)
{
    wb_pair_t p[8];
    const char *cfg = "# comment\n0x1234 8000\n0x5678 0x2ee0\nbad line\n";
    int n = wb_parse(cfg, p, 8);
    assert(n == 2);
    assert(p[0].port == 0x1234 && p[0].rate == 8000);
    assert(p[1].port == 0x5678 && p[1].rate == 0x2ee0);

    int failed = 0;
    int ok = wb_apply(p, n, fake_set, &failed);
    assert(ok == 1 && failed == 1 && calls == 2);
    assert(last_port == 0x5678 && last_rate == 0x2ee0);
    printf("test_wms_bitrate: OK\n");
    return 0;
}
