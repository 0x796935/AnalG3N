#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define ODJI_WMS_TEST 1
#include "wms_probe.c"
int main(void) {
    uint8_t b[0x148]; memset(b, 0, sizeof b);
    b[1] = 2;
    uint16_t p = 0x1234, r = 8000;
    memcpy(b + 8, &p, 2); memcpy(b + 0x20, &r, 2);
    p = 0x5678; r = 12000;
    memcpy(b + 0x28 + 8, &p, 2); memcpy(b + 0x28 + 0x20, &r, 2);
    char out[256];
    int n = wp_parse(b, sizeof b, out, sizeof out);
    assert(n == 2);
    assert(strstr(out, "port=0x1234 bitrate=0x1f40 (8000)"));
    assert(strstr(out, "port=0x5678 bitrate=0x2ee0 (12000)"));
    printf("test_wms_probe: OK\n");
    return 0;
}
