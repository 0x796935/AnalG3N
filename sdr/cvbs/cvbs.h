/* cvbs.h - analog FPV composite video decoder for the int8 FM-baseband stream (v10).
 *
 * Input: one signed byte per sample, FM discriminator output (127 codes = pi rad/sample) at 15.36, 10.24 or
 * 7.68 MSPS, read in place from the daemon's ring through a cvbs_view_t (absolute sample positions). Gap-fill
 * holes (radio DMA seizes) are blank-filled by the daemon with cvbs_fill_byte() and listed in the view.
 * Output: one field at a time (640 x 240 NTSC / 288 PAL, ARGB8888, or YUV rows in the HYBRID preset), finished strip by strip (4 per field),
 * missing rows concealed per strip, so staged rows are final.
 *
 *   cvbs_init(d, &cfg);
 *   loop: wait until wr >= cvbs_need(d)  (or a present deadline passed: cvbs_close_field(d, &out))
 *         cvbs_step(d, &view, &out);  stage rows [out.rows_from, out.rows_to);  if out.field_done: present
 */
#ifndef CVBS_H
#define CVBS_H

#include <stdint.h>
#include "cvbs_std.h"

#define CVBS_W      640
#define CVBS_H_MAX  288
#define CVBS_STRIPS 4
#define CVBS_STATE_BYTES (6u << 20)   /* >= sizeof(cvbs_t), for static storage */

enum { CVBS_AUTO = 0, CVBS_NTSC = 1, CVBS_PAL = 2 };
enum { CVBS_MODE_COLOR = 0, CVBS_MODE_MONO = 1 };
enum { CVBS_DEINT_BOB = 0, CVBS_DEINT_ELA = 1, CVBS_DEINT_WEAVE = 2, CVBS_DEINT_ADAPTIVE = 3 };
/* QUALITY: ARGB8888 fields (v10).  HYBRID: YUV fields (layout below), motion-adaptive temporal grain filter on
 * all planes (cfg.no_tnr = off), cross-line burst agreement holding weak colour, concealment held <= 2 fields. */
enum { CVBS_PRESET_QUALITY = 0, CVBS_PRESET_HYBRID = 1 };

/* HYBRID field rows (cvbs_field, and cvbs_render_native_rows at 2 * stride bytes per row): CVBS_YUV_ROW bytes,
 * Y[640] then Cb[320], Cr[320] (half width, each the mean of a pixel pair); BT.709 video range (Y 16..235). */
#define CVBS_YUV_ROW (2 * CVBS_W)

enum {                     /* cvbs_out_t.err, stable for logs */
    CVBS_OK = 0,
    CVBS_E_NOSIG = 1,      /* acquisition: no sync structure */
    CVBS_E_NOVSYNC = 2,    /* acquisition: line grid but no V-sync yet */
    CVBS_E_WEAK = 3,       /* strip: too few H edges (coasted on the grid) */
    CVBS_E_HOLE = 4,       /* strip: mostly inside gap-fill holes (rows concealed) */
    CVBS_E_SLIP = 5,       /* strip: stream discontinuity, grid re-anchored */
    CVBS_E_LOST = 6,       /* lock dropped, re-acquiring */
    CVBS_E_LATE = 7,       /* data overwritten in the ring before it was decoded */
};

typedef struct { uint64_t s, e; } cvbs_span_t;     /* absolute sample range [s, e) */

typedef struct {
    const uint8_t     *buf;    /* ring base */
    uint64_t           mask;   /* ring size - 1 (power of two) */
    uint64_t           wr;     /* samples [.., wr) are written */
    uint64_t           floor;  /* nothing before this is valid (stream start / retune) */
    const cvbs_span_t *holes;  /* gap-fill ranges, any order */
    int                n_holes;
} cvbs_view_t;

typedef void (*cvbs_slice_fn)(int i0, int i1, int slice, void *ctx);
typedef void (*cvbs_parfor_fn)(int n, cvbs_slice_fn fn, void *ctx);   /* run fn over [0, n) in <= 4 slices */

typedef struct {
    uint32_t fs;               /* sample rate, Hz */
    int      std;              /* CVBS_AUTO / NTSC / PAL */
    int      mode;             /* CVBS_MODE_* */
    int      deint;            /* CVBS_DEINT_* */
    int      invert;           /* 1 = inverted FM polarity */
    int      ntsc_vsign;       /* +1 (SMPTE 170M) or -1 */
    cvbs_parfor_fn parfor;     /* optional worker threads (slice ids 0..3) */
    int      no_tnr;           /* 1: no temporal noise reduction (default 0 = on) */
    int      sat_pct;          /* colour saturation, % of the standard (burst-referenced) level; 0 = 60 */
    int      fp16;             /* 1: render in half precision (AArch64 FEAT_FP16 only: check HWCAP_ASIMDHP) */
    int      preset;           /* CVBS_PRESET_*; a change drops the field history (different pixel format) */
} cvbs_cfg_t;

typedef struct {
    int rows_from, rows_to;    /* field rows finished by this call */
    int field_done;            /* 1 = field closed, ready to present */
    int err;                   /* CVBS_E_* of this call */
    int locked;
} cvbs_out_t;

typedef struct {               /* telemetry, cumulative */
    uint32_t fields, strips, rows_concealed, cuts, reacq, slips, weak, late, vsync_fix;
    float    sync_h, blank, burst;
    float    click_rate;       /* fraction of samples that were FM clicks (EMA over fields) */
    double   line_len;
    int      std, interlaced, parity, color;
} cvbs_stats_t;

typedef struct cvbs cvbs_t;

uint32_t cvbs_sizeof(void);
void     cvbs_init(cvbs_t *d, const cvbs_cfg_t *cfg);
void     cvbs_config(cvbs_t *d, const cvbs_cfg_t *cfg);
void     cvbs_reset(cvbs_t *d);                         /* drop lock (retune, antenna, epoch restart) */

uint64_t cvbs_need(const cvbs_t *d);
void     cvbs_step(cvbs_t *d, const cvbs_view_t *v, cvbs_out_t *o);
void     cvbs_close_field(cvbs_t *d, cvbs_out_t *o);    /* deadline: conceal the rest, close now */
int      cvbs_fill_byte(const cvbs_t *d);                /* raw ring byte for blank (gap fill) */
const cvbs_stats_t *cvbs_stats(const cvbs_t *d);

const uint32_t *cvbs_field(const cvbs_t *d, int *rows, int *parity);   /* HYBRID: YUV rows, cast to bytes */
int      cvbs_is_yuv(const cvbs_t *d);                                  /* fields hold YUV rows (HYBRID) */
void     cvbs_native_geometry(const cvbs_t *d, int *rows, int *frame_h, int *full_frame);
int      cvbs_native_rows_ready(const cvbs_t *d, int field_rows_done);
void     cvbs_render_native_rows(const cvbs_t *d, uint32_t *dst, int stride, int r0, int r1);   /* dst = frame row 0 */
void     cvbs_blit_640x360(const cvbs_t *d, uint32_t *dst, int aspect_16_9);                  /* ARGB in both presets */

#endif
