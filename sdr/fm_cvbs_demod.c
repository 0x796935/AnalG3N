/*
 * fm_cvbs_demod.c — Real-time Analog FPV (NTSC / PAL) FM-CVBS demodulator
 *
 * Self-contained C99 implementation (no libm dependency in the hot path — uses
 * fast rational atan2 and small lookup tables so it compiles both on host and
 * into freestanding -nostdlib aarch64 E3T binaries like s2_sdr_daemon).
 */

#include "fm_cvbs_demod.h"

#define PI_F          3.14159265358979323846f
#define TWO_PI_F      6.28318530717958647692f
#define INV_TWO_PI_F  0.15915494309189533577f
#define HALF_PI_F     1.57079632679489661923f

/* Fast rational atan2 approximation: max error < 0.004 rad, zero libm calls */
static inline float fast_atan2f(float y, float x)
{
    float ax = x < 0.0f ? -x : x;
    float ay = y < 0.0f ? -y : y;
    float mn = ax < ay ? ax : ay;
    float mx = ax > ay ? ax : ay;
    if (mx < 1e-12f) return 0.0f;
    float a = mn / mx;
    float s = a * a;
    float r = ((-0.0464964749f * s + 0.15931422f) * s - 0.327622764f) * s * a + a;
    if (ay > ax) r = HALF_PI_F - r;
    if (x < 0.0f) r = PI_F - r;
    if (y < 0.0f) r = -r;
    return r;
}

/* O(1) fast sin/cos approximation via Bhaskara/parabolic polynomial for chroma LO */
static inline float fast_sinf(float x)
{
    /* O(1) wrap to [-pi, pi] */
    float k = (float)(int)(x * INV_TWO_PI_F + (x >= 0.0f ? 0.5f : -0.5f));
    x -= k * TWO_PI_F;
    const float B = 4.0f / PI_F;
    const float C = -4.0f / (PI_F * PI_F);
    float y = B * x + C * x * (x < 0.0f ? -x : x);
    return 0.225f * (y * (y < 0.0f ? -y : y) - y) + y;
}

static inline float fast_cosf(float x)
{
    return fast_sinf(x + HALF_PI_F);
}

static inline int clamp_u8(float v)
{
    int iv = (int)(v + 0.5f);
    if (iv < 0) return 0;
    if (iv > 255) return 255;
    return iv;
}

void fm_cvbs_init(fm_cvbs_demod_t *d, uint32_t sample_rate_hz, int enable_color)
{
    uint8_t *p = (uint8_t *)d;
    for (uint32_t i = 0; i < sizeof(*d); i++) p[i] = 0;

    if (sample_rate_hz == 0) sample_rate_hz = 15360000u;
    d->sample_rate_hz = sample_rate_hz;
    d->enable_color   = enable_color;
    d->force_std      = CVBS_STD_AUTO;
    d->detected_std   = CVBS_STD_NTSC;
    d->out_h          = 240;

    /* Nominal NTSC line period = 63.5555 us */
    d->nom_line_samples = (float)sample_rate_hz / 15734.2657f;

    /* 1-pole baseband LPF around ~5.5 MHz (or 0.38 * fs for lower rates) */
    float fc = (float)sample_rate_hz * 0.36f;
    if (fc > 5600000.0f) fc = 5600000.0f;
    float rc = 1.0f / (TWO_PI_F * fc);
    float dt = 1.0f / (float)sample_rate_hz;
    d->lpf_alpha = dt / (rc + dt);

    /* Dedicated ~450 kHz LM1881-style sync-separator LPF (crushes FM noise clicks!) */
    float rc_s = 1.0f / (TWO_PI_F * 450000.0f);
    d->sync_lpf_alpha = dt / (rc_s + dt);

    d->sync_level  = -1.0f;
    d->white_level =  1.0f;
    d->level_init  =  0.0f;
    d->line_pos    =  0.0f;
    d->cur_line    =  0;
}

/* Render one completed scanline from d->line_buf[0 .. d->line_len-1] into d->fb */
static void decode_scanline(fm_cvbs_demod_t *d)
{
    const int is_pal = (d->detected_std == CVBS_STD_PAL);
    const int first_active = is_pal ? 23 : 20;
    const int active_h     = is_pal ? 288 : 240;
    d->out_h = active_h;

    int y = d->cur_line - first_active;
    if (y < 0 || y >= active_h || d->line_len < 64) return;

    const float fs = (float)d->sample_rate_hz;
    const float us_to_s = fs * 1e-6f;

    /* Standard video line geometry (measured from H-sync falling edge = 0 us):
     *   Sync tip:    0.0 ..  4.7 us
     *   Back porch:  4.7 ..  9.4 us  (color burst ~5.3 .. 7.8 us)
     *   Active video: 9.4 .. 62.0 us (NTSC, 52.6 us) / 10.5 .. 62.5 us (PAL, 52.0 us)
     */
    int bp_s0 = (int)(5.0f * us_to_s);
    int bp_s1 = (int)(8.8f * us_to_s);
    int st_s0 = (int)(0.8f * us_to_s);
    int st_s1 = (int)(3.9f * us_to_s);
    if (bp_s1 >= d->line_len) bp_s1 = d->line_len - 1;
    if (st_s1 >= d->line_len) st_s1 = d->line_len - 1;

    /* Per-line DC clamping using this line's sync-tip and back-porch averages */
    float sync_avg = 0.0f;
    int sync_n = 0;
    for (int i = st_s0; i < st_s1; i++) { sync_avg += d->line_buf[i]; sync_n++; }
    if (sync_n > 0) sync_avg /= (float)sync_n;
    else sync_avg = d->sync_level;

    float blank_avg = 0.0f;
    int blank_n = 0;
    for (int i = bp_s0; i < bp_s1; i++) { blank_avg += d->line_buf[i]; blank_n++; }
    if (blank_n > 0) blank_avg /= (float)blank_n;
    else blank_avg = sync_avg + 0.286f * (d->white_level - d->sync_level);

    /* Sync pulse height = 0.2857 of full composite swing (40 IRE / 140 IRE).
     * Blend per-line sync height with global envelope for noise immunity. */
    float line_sync_h = blank_avg - sync_avg;
    float glob_span   = d->white_level - d->sync_level;
    if (glob_span < 0.05f) glob_span = 0.05f;
    float video_span = glob_span * 0.7143f;
    if (line_sync_h > glob_span * 0.14f && line_sync_h < glob_span * 0.45f) {
        /* 40 IRE sync -> 100 IRE white = 2.5 * sync_h */
        video_span = 0.65f * (line_sync_h * 2.5f) + 0.35f * video_span;
        /* Anchor sync_thr_locked at exact 50% sync-to-blanking midpoint (20 IRE, bright-scene invariant) */
        if (d->hsync_locked) {
            float mid = 0.5f * (sync_avg + blank_avg);
            d->sync_thr_locked = (d->sync_thr_locked == 0.0f) ? mid : (0.75f * d->sync_thr_locked + 0.25f * mid);
        }
    }
    if (video_span < 0.04f) video_span = 0.04f;
    float inv_video_span = 1.0f / video_span;

    /* Optional quadrature color burst phase lock (requires fs >= 10 MSPS) */
    int use_chroma = 0;
    float burst_cos = 1.0f, burst_sin = 0.0f;
    const float fsc = is_pal ? 4433618.75f : 3579545.45f;
    const float w_sc = TWO_PI_F * fsc / fs;

    if (d->enable_color && fs >= 10000000.0f && bp_s1 > bp_s0 + 12) {
        int cb0 = (int)(5.3f * us_to_s);
        int cb1 = (int)(7.8f * us_to_s);
        if (cb1 > d->line_len - 1) cb1 = d->line_len - 1;
        float acc_c = 0.0f, acc_s = 0.0f;
        int cn = 0;
        for (int i = cb0; i < cb1; i++) {
            float v = (d->line_buf[i] - blank_avg) * inv_video_span;
            float ph = w_sc * (float)i;
            acc_c += v * fast_cosf(ph);
            acc_s += v * fast_sinf(ph);
            cn++;
        }
        if (cn > 8) {
            acc_c = (2.0f * acc_c) / (float)cn;
            acc_s = (2.0f * acc_s) / (float)cn;
            float amp2 = acc_c * acc_c + acc_s * acc_s;
            /* Color killer window: valid NTSC/PAL burst sits around amp 0.12..0.25 (amp2 0.014..0.16);
             * reject weak noise (<0.014) and broadband back-porch FM spikes (>0.16) */
            d->last_burst_amp = amp2;
            if (amp2 > 0.014f && amp2 < 0.16f) {
                float r = amp2;
                for (int k = 0; k < 5; k++) r = 0.5f * (r + amp2 / (r + 1e-9f));
                float inv_amp = 1.0f / (r + 1e-6f);
                /* NTSC color burst is at 180 deg (-U axis), so reference cos/sin = (-acc_c, -acc_s)/amp */
                burst_cos = -acc_c * inv_amp;
                burst_sin = -acc_s * inv_amp;
                use_chroma = 1;
                d->color_locked = 1;
            } else {
                d->color_locked = 0;
            }
        }
    }

    const float act_start = (is_pal ? 10.6f : 9.75f) * us_to_s;
    const float act_dur   = (is_pal ? 52.0f : 52.4f) * us_to_s;
    const float step      = act_dur / (float)CVBS_OUT_W;

    /* Exact fractional half-subcarrier-cycle offset for clean zero-dot-crawl comb notch */
    const float sc_half_f = 0.5f * fs / fsc;
    const int   sc_margin = (int)sc_half_f + 2;

    uint32_t *row = &d->fb[y * CVBS_OUT_W];

    /* Simple boxcar chroma LPF over 1 subcarrier cycle + LPF rolloff gain comp (1.22x) */
    float u_filt = 0.0f, v_filt = 0.0f;

    for (int x = 0; x < CVBS_OUT_W; x++) {
        float fpos = act_start + (float)x * step;
        if (fpos < (float)sc_margin) fpos = (float)sc_margin;
        if (fpos > (float)(d->line_len - sc_margin - 2)) fpos = (float)(d->line_len - sc_margin - 2);

        int idx = (int)fpos;
        float frac = fpos - (float)idx;
        float raw = d->line_buf[idx] + frac * (d->line_buf[idx + 1] - d->line_buf[idx]);
        float comp = (raw - blank_avg) * inv_video_span;

        /* Fractional +/- half-cycle interpolation completely cancels subcarrier dot-crawl */
        float fp = fpos - sc_half_f;
        int   ip = (int)fp;
        float rp = d->line_buf[ip] + (fp - (float)ip) * (d->line_buf[ip + 1] - d->line_buf[ip]);

        float fn = fpos + sc_half_f;
        int   in_ = (int)fn;
        float rn = d->line_buf[in_] + (fn - (float)in_) * (d->line_buf[in_ + 1] - d->line_buf[in_]);

        float s_prev = (rp - blank_avg) * inv_video_span;
        float s_next = (rn - blank_avg) * inv_video_span;
        float y_val  = 0.5f * comp + 0.25f * (s_prev + s_next);

        if (use_chroma) {
            float c_sig  = comp - y_val;

            float ph = w_sc * fpos;
            float c_lo = fast_cosf(ph);
            float s_lo = fast_sinf(ph);
            /* Rotate by burst phase: cos(ph - phi_b) = c_lo*bc + s_lo*bs */
            float ref_u = c_lo * burst_cos + s_lo * burst_sin;
            float ref_v = s_lo * burst_cos - c_lo * burst_sin;

            float u_inst = 2.45f * c_sig * ref_u;
            float v_inst = -2.45f * c_sig * ref_v;
            /* Low-pass chroma (~1.2 MHz) */
            u_filt = 0.70f * u_filt + 0.30f * u_inst;
            v_filt = 0.70f * v_filt + 0.30f * v_inst;

            /* YUV -> RGB (Rec.601) */
            float r = (y_val + 1.140f * v_filt) * 255.0f;
            float g = (y_val - 0.395f * u_filt - 0.581f * v_filt) * 255.0f;
            float b = (y_val + 2.032f * u_filt) * 255.0f;
            row[x] = 0xff000000u |
                     ((uint32_t)clamp_u8(r) << 16) |
                     ((uint32_t)clamp_u8(g) << 8)  |
                     (uint32_t)clamp_u8(b);
        } else {
            uint32_t g8 = (uint32_t)clamp_u8(y_val * 255.0f);
            row[x] = 0xff000000u | (g8 << 16) | (g8 << 8) | g8;
        }
    }
}

/* Core per-sample baseband processor shared by i16 and i8 inputs */
static inline int process_baseband_sample(fm_cvbs_demod_t *d, float bb)
{
    int field_done = 0;

    /* 1-pole video LPF (~5.6 MHz) + dedicated LM1881-style sync-separator LPF (~450 kHz) */
    d->lpf_y    += d->lpf_alpha      * (bb - d->lpf_y);
    d->sync_lpf += d->sync_lpf_alpha * (bb - d->sync_lpf);
    float v  = d->lpf_y;
    float vs = d->sync_lpf;

    /* Adaptive envelope tracking on the clean 450 kHz sync_lpf (immune to FM noise clicks!) */
    if (d->level_init < 128.0f) {
        if (d->level_init == 0.0f) {
            d->sync_level  = vs;
            d->white_level = vs + 0.2f;
        } else {
            if (vs < d->sync_level)  d->sync_level  = vs;
            if (vs > d->white_level) d->white_level = vs;
        }
        d->level_init += 1.0f;
    } else {
        float ds = vs - d->sync_level;
        if (ds < -0.35f) ds = -0.35f;
        if (vs < d->sync_level)  d->sync_level  += 0.03f * ds;
        else                     d->sync_level  += 0.00003f * ds;

        float dw = vs - d->white_level;
        if (dw > 0.35f) dw = 0.35f;
        if (vs > d->white_level) d->white_level += 0.015f * dw;
        else                     d->white_level += 0.00002f * dw;
    }

    float span = d->white_level - d->sync_level;
    if (span < 0.08f) span = 0.08f;

    /* Sync slice threshold sits halfway between sync-tip (0.0) and blanking (0.286) = 0.145;
     * when locked, prefer the scene-brightness-invariant 50% sync/blanking plateau midpoint */
    float sync_thr = (d->hsync_locked && d->sync_thr_locked != 0.0f)
                         ? d->sync_thr_locked
                         : (d->sync_level + 0.145f * span);

    /* Store clean video sample into current scanline buffer */
    if (d->line_len < 2048) {
        d->line_buf[d->line_len++] = v;
    }

    const float fs = (float)d->sample_rate_hz;
    const int min_hsync_s = (int)(fs * 2.0e-6f);   /* >= 2.0 us -> valid H-sync */
    const int vsync_s     = (int)(fs * 13.5e-6f);  /* >= 13.5 us -> broad V-sync pulse */

    /* Leaky sync integrator tolerates single-sample FM clicks even at 8-10 dB SNR */
    if (vs < sync_thr) {
        d->sync_int += 1.0f;
        d->sync_run = (int)d->sync_int;
        /* Falling-edge H-sync detection: reject V-sync broad pulses (< 0.55*nom) during initial lock,
         * and tighten to [0.78 .. 1.06]*nom once flywheel PLL is locked */
        if (!d->in_sync && d->sync_run >= min_hsync_s) {
            d->in_sync = 1;
            int min_phase_ok = d->hsync_locked ? (d->line_pos > d->nom_line_samples * 0.78f)
                                               : (d->line_pos > d->nom_line_samples * 0.55f);
            if (min_phase_ok) {
                /* Trim back to the actual falling edge (sync_run + ~0.35 us sync LPF delay) */
                int lead = d->sync_run + (int)(fs * 0.35e-6f);
                int trim = d->line_len - lead;
                if (trim > 0) d->line_len = trim;
                if (d->hsync_locked) {
                    decode_scanline(d);
                }

                /* Preserve the exact leading sync samples already in line_buf */
                int keep = lead;
                if (keep > 2048) keep = 2048;
                if (trim > 0 && trim + keep <= 2048) {
                    for (int k = 0; k < keep; k++) d->line_buf[k] = d->line_buf[trim + k];
                } else {
                    for (int k = 0; k < keep; k++) d->line_buf[k] = d->sync_level;
                }
                d->line_len = keep;
                d->line_pos = (float)keep;
                d->cur_line++;
                d->hsync_count++;
                d->hsync_locked = 1;
                d->missed_hsync = 0;
                if (d->vsync_cooldown > 0) d->vsync_cooldown--;
            }
        }
        /* Broad V-sync pulse detection (>= 13.5 us continuous sync) */
        if (d->sync_run >= vsync_s && d->vsync_cooldown == 0) {
            d->vsync_count++;
            d->lines_last_field = d->cur_line;
            if (d->force_std == CVBS_STD_AUTO && d->cur_line > 200 && d->cur_line < 350) {
                if (d->cur_line > 285) {
                    d->detected_std = CVBS_STD_PAL;
                    d->nom_line_samples = fs / 15625.0f;
                    d->out_h = 288;
                } else {
                    d->detected_std = CVBS_STD_NTSC;
                    d->nom_line_samples = fs / 15734.2657f;
                    d->out_h = 240;
                }
            }
            if (d->cur_line > 100) {
                d->frames_completed++;
                field_done = 1;
            }
            d->cur_line = 0;
            d->vsync_cooldown = 180;
        }
    } else {
        d->sync_int -= 2.0f;
        if (d->sync_int <= 0.0f) {
            d->sync_int = 0.0f;
            d->in_sync = 0;
            d->sync_run = 0;
        }
    }

    /* Flywheel free-run if an H-sync pulse was lost in heavy FPV noise */
    d->line_pos += 1.0f;
    if (d->line_pos >= d->nom_line_samples * 1.06f) {
        decode_scanline(d);
        d->line_len = 0;
        d->line_pos -= d->nom_line_samples;
        d->cur_line++;
        d->missed_hsync++;
        if (d->missed_hsync >= 10) {
            d->hsync_locked = 0;
            d->sync_thr_locked = 0.0f;
        }
        if (d->vsync_cooldown > 0) d->vsync_cooldown--;
        if (d->cur_line >= (d->detected_std == CVBS_STD_PAL ? 313 : 263)) {
            d->cur_line = 0;
            d->frames_completed++;
            field_done = 1;
        }
    }

    return field_done;
}

int fm_cvbs_process_i16(fm_cvbs_demod_t *d, const int16_t *iq, uint32_t count)
{
    int fields = 0;
    int32_t pi = d->prev_i;
    int32_t pq = d->prev_q;
    const float sign = d->invert_fm ? -1.0f : 1.0f;

    for (uint32_t n = 0; n < count; n++) {
        int32_t ci = iq[2u * n];
        int32_t cq = iq[2u * n + 1u];
        float cross = (float)(pi * cq - pq * ci);
        float dot   = (float)(pi * ci + pq * cq);
        pi = ci;
        pq = cq;
        float df = sign * fast_atan2f(cross, dot);
        fields += process_baseband_sample(d, df);
    }
    d->prev_i = pi;
    d->prev_q = pq;
    return fields;
}

int fm_cvbs_process_i8(fm_cvbs_demod_t *d, const int8_t *iq, uint32_t count)
{
    int fields = 0;
    int32_t pi = d->prev_i;
    int32_t pq = d->prev_q;
    const float sign = d->invert_fm ? -1.0f : 1.0f;

    for (uint32_t n = 0; n < count; n++) {
        int32_t ci = iq[2u * n];
        int32_t cq = iq[2u * n + 1u];
        float cross = (float)(pi * cq - pq * ci);
        float dot   = (float)(pi * ci + pq * cq);
        pi = ci;
        pq = cq;
        float df = sign * fast_atan2f(cross, dot);
        fields += process_baseband_sample(d, df);
    }
    d->prev_i = pi;
    d->prev_q = pq;
    return fields;
}

int fm_cvbs_process_phase_i8(fm_cvbs_demod_t *d, const int8_t *phase, uint32_t count)
{
    int fields = 0;
    const float sign = d->invert_fm ? -1.0f : 1.0f;
    const float scale = PI_F / 127.0f;

    for (uint32_t n = 0; n < count; n++) {
        float df = sign * (float)phase[n] * scale;
        fields += process_baseband_sample(d, df);
    }
    return fields;
}

void fm_cvbs_blit_640x360(const fm_cvbs_demod_t *d, uint32_t *dst_argb, int dst_stride_px)
{
    int src_h = d->out_h > 0 ? d->out_h : 240;
    for (int y = 0; y < 360; y++) {
        int sy = (y * src_h) / 360;
        if (sy >= src_h) sy = src_h - 1;
        const uint32_t *src = &d->fb[sy * CVBS_OUT_W];
        uint32_t *dst = &dst_argb[y * dst_stride_px];
        for (int x = 0; x < CVBS_OUT_W; x++) {
            dst[x] = src[x];
        }
    }
}
