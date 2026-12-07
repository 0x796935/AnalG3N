/* Host unit test for mod_sdr_view (header validation + 2x centered blit geometry). */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <assert.h>

#define ODJI_SDR_VIEW_TEST
#include "sdr_view.c"

int main(void)
{
    sv_canvas_hdr_t h;
    memset(&h, 0, sizeof h);
    h.magic = SV_CANVAS_MAGIC;
    h.w = SV_CANVAS_W;
    h.h = SV_CANVAS_H;
    h.mode = 1;
    size_t full_sz = sizeof(h) + (size_t)SV_CANVAS_W * SV_CANVAS_H * 4u;
    assert(sv_validate_canvas(&h, full_sz) == 1);
    assert(sv_validate_canvas(&h, full_sz - 4) == 0);
    h.magic = 0x12345678u;
    assert(sv_validate_canvas(&h, full_sz) == 0);

    uint32_t *fb = calloc((size_t)SV_FRAME_W * SV_FRAME_H, 4u);
    uint32_t *src = calloc((size_t)SV_CANVAS_W * SV_CANVAS_H, 4u);
    assert(fb && src);
    src[0] = 0xff112233u;
    src[SV_CANVAS_W * SV_CANVAS_H - 1] = 0xffaabbccu;

    sv_blit_2x_centered(fb, SV_FRAME_W, SV_FRAME_H, src, (int)SV_CANVAS_W, (int)SV_CANVAS_H);
    /* Centered 1280x720 starts at (320, 180) */
    assert(fb[178 * SV_FRAME_W + 320] == 0xff2fd3c8u); /* top border */
    assert(fb[180 * SV_FRAME_W + 320] == 0xff112233u); /* top-left 2x2 block */
    assert(fb[180 * SV_FRAME_W + 321] == 0xff112233u);
    assert(fb[181 * SV_FRAME_W + 320] == 0xff112233u);
    assert(fb[181 * SV_FRAME_W + 321] == 0xff112233u);
    assert(fb[899 * SV_FRAME_W + 1599] == 0xffaabbccu); /* bottom-right pixel */
    assert(fb[0] == 0u); /* outside area untouched */

    free(src);
    free(fb);
    printf("sdr-view host test: PASS\n");
    return 0;
}
