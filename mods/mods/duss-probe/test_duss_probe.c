/* Host test for the DUSS probe parser (no device). */
#include <stdio.h>
#include <string.h>
#include <stdint.h>

#define ODJI_DUSS_TEST 1
#include "duss_probe.c"

int main(void)
{
    uint8_t buf[DP_HDR + 8];
    memset(buf, 0, sizeof buf);
    uint32_t id = 0x510003, len = 8;
    uint16_t mach = 0x0907, host = 0, attr = 0x1000, seq = 0x42;
    memcpy(buf, &id, 4);
    memcpy(buf + 4, &mach, 2);
    memcpy(buf + 6, &host, 2);
    memcpy(buf + 8, &attr, 2);
    memcpy(buf + 0xc, &seq, 2);
    memcpy(buf + 0x10, &len, 4);
    for (int i = 0; i < 8; i++) buf[DP_HDR + i] = (uint8_t)(0xa0 + i);

    dp_msg_t m;
    if (dp_parse(buf, sizeof buf, &m) != 0) { printf("FAIL parse\n"); return 1; }
    if (m.msg_id != 0x510003 || m.from_machine != 0x0907 ||
        m.from_host != 0 || m.attr != 0x1000 || m.seq != 0x42 ||
        m.len != 8 || m.payload_len != 8) {
        printf("FAIL fields id=%x mach=%x host=%x attr=%x seq=%x len=%u pl=%u\n",
               m.msg_id, m.from_machine, m.from_host, m.attr, m.seq, m.len,
               m.payload_len);
        return 1;
    }
    if (!dp_is_link_state(&m)) { printf("FAIL link-state\n"); return 1; }
    if (m.payload[0] != 0xa0 || m.payload[7] != 0xa7) {
        printf("FAIL payload\n");
        return 1;
    }
    /* a short buffer must be rejected */
    if (dp_parse(buf, DP_HDR - 1, &m) == 0) {
        printf("FAIL short buffer accepted\n");
        return 1;
    }
    /* a non-link-state id must not match */
    uint32_t other = 0x520001;
    memcpy(buf, &other, 4);
    dp_parse(buf, sizeof buf, &m);
    if (dp_is_link_state(&m)) { printf("FAIL other matched\n"); return 1; }

    printf("test_duss_probe: OK (header, payload, link-state)\n");
    return 0;
}
