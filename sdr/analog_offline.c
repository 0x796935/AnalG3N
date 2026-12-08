/*
 * analog_offline.c — host-side decoder for the three live routes.
 *
 *   analog_offline host16 <in.iq>  <out.ppm> [rate_hz] [word]
 *   analog_offline host8  <in.iq8> <out.ppm> [rate_hz]
 *   analog_offline ap8    <in.s8>  <out.ppm> [rate_hz]
 *
 * host16 expects 2x2 int16 captures (8 bytes per sample pair) and decodes the
 * selected word.  host8 expects interleaved int8 I/Q.  ap8 expects the AP
 * FM-S8 phase bytes (127 codes == pi).  This is the offline companion to the
 * RAW route and to s2_usb3_ctl iq/stream/demods8 captures.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "fm_cvbs_demod.h"
#include "analog_routes.h"

static uint8_t *read_file(const char *path, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long n = ftell(f);
    if (n <= 0) { fclose(f); return NULL; }
    rewind(f);
    uint8_t *buf = (uint8_t *)malloc((size_t)n);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); fclose(f); return NULL; }
    fclose(f);
    *out_len = (size_t)n;
    return buf;
}

static int write_ppm(const char *path, const fm_cvbs_demod_t *d)
{
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    int h = d->out_h > 0 ? d->out_h : 240;
    fprintf(f, "P6\n640 %d\n255\n", h);
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < 640; x++) {
            uint32_t p = d->fb[y * 640 + x];
            uint8_t rgb[3] = { (uint8_t)(p >> 16), (uint8_t)(p >> 8), (uint8_t)p };
            fwrite(rgb, 1, 3, f);
        }
    }
    fclose(f);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr,
                "Usage: %s <host16|host8|ap8> <in> <out.ppm> [rate_hz] [word]\n"
                "  host16: 2x2 int16 I/Q (8 B/pair), word 0/1\n"
                "  host8 : interleaved int8 I/Q (2 B/sample)\n"
                "  ap8   : FM-S8 phase bytes (1 B/sample)\n", argv[0]);
        return 2;
    }
    odji_route_t route = odji_route_parse(argv[1]);
    if (route == ODJI_ROUTE_RAW || route >= ODJI_ROUTE_COUNT) {
        fprintf(stderr, "unknown route '%s'\n", argv[1]);
        return 2;
    }
    size_t len = 0;
    uint8_t *buf = read_file(argv[2], &len);
    if (!buf) { fprintf(stderr, "cannot read %s\n", argv[2]); return 1; }

    uint32_t rate = (argc >= 5) ? (uint32_t)strtoul(argv[4], NULL, 0) : 0;
    int word = (argc >= 6) ? atoi(argv[5]) : 0;
    if (rate == 0) rate = (route == ODJI_ROUTE_HOST_I8) ? 7680000u : 15360000u;

    fm_cvbs_demod_t d;
    fm_cvbs_init(&d, rate, 1);
    int fields = 0;

    if (route == ODJI_ROUTE_HOST_I16) {
        uint32_t npairs = (uint32_t)(len / 8u);
        int16_t *iq = (int16_t *)malloc((size_t)npairs * 4u + 4u);
        if (!iq) { free(buf); return 1; }
        const int16_t *s = (const int16_t *)buf;
        for (uint32_t k = 0; k < npairs; k++) {
            iq[2u * k + 0u] = s[4u * k + (word ? 2u : 0u)];
            iq[2u * k + 1u] = s[4u * k + (word ? 3u : 1u)];
        }
        fields = fm_cvbs_process_i16(&d, iq, npairs);
        free(iq);
    } else if (route == ODJI_ROUTE_HOST_I8) {
        fields = fm_cvbs_process_i8(&d, (const int8_t *)buf, (uint32_t)(len / 2u));
    } else { /* ODJI_ROUTE_AP_S8 */
        fields = fm_cvbs_process_phase_i8(&d, (const int8_t *)buf, (uint32_t)len);
    }

    printf("route=%s rate=%u fields=%d hsync=%u vsync=%u color=%d out=%dx%d\n",
           odji_route_name(route), rate, fields, d.hsync_count, d.vsync_count,
           d.color_locked, 640, d.out_h > 0 ? d.out_h : 240);
    if (write_ppm(argv[3], &d) != 0) {
        fprintf(stderr, "cannot write %s\n", argv[3]);
        free(buf);
        return 1;
    }
    printf("wrote %s\n", argv[3]);
    free(buf);
    return fields > 0 ? 0 : 1;
}
