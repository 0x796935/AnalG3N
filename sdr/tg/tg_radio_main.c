// SPDX-License-Identifier: AGPL-3.0-or-later
/* s2_tg_radio: the tinkerglass radio front end (mods/analog/view, commit 6e9e780) as a helper of AnalG3N's daemon.
 *
 *   s2_tg_radio load <hook.bin>      restart the radio with tinkerglass's receive hook (radio_load), else stock
 *   s2_tg_radio stock                restart the radio as the goggles do (radio_stock)
 *   s2_tg_radio stream -f MHz [-a 1|2|4] [-n] [-o shm]
 *                                    stream: -a antennas combined (4 all, default; 2 the best two; 1 the best one),
 *                                    -n 10 MHz instead of 20
 *
 * The stream's frames go through tinkerglass's cleaner (view.c clean/block_done: mrc4 + channel low-pass, pair,
 * offset_remove, antenna_join) to one phase byte per sample; the FM discriminator with tinkerglass's phase-impulse
 * click filter (fm_cvbs_demod.c phase8_impulses, scalar form) turns them into the signed bytes AnalG3N's decoder reads
 * (128 = pi rad/sample; -128 is never written, so 0x7f/0x80 runs mean lost samples, as from AnalG3N's own hook).
 * Output: a shared ring (tg_shm.h), read by s2_sdr_daemon in the FAST preset.
 *
 * Derived from tinkerglass (AGPL-3.0-or-later, see NOTICE). AnalG3N changes: the decoder and the display are
 * AnalG3N's; this process only feeds them. */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sched.h>
#include <pthread.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/futex.h>
#endif
#include "gain.h"
#include "iqlp.h"
#include "load.h"
#include "mrc4.h"
#include "offset.h"
#include "pair.h"
#include "radio.h"
#include "antenna.h"
#include "tg_shm.h"

static volatile int g_exit;
static void on_signal(int s) { (void)s; g_exit = 1; }

static tg_shm_t *S;
static uint8_t *R;

/* ---- the shared ring ---- */
static int shm_open_ring(const char *path, int mhz)
{
    const size_t size = TG_SHM_HDR + TG_RING;
    int fd = open(path, O_RDWR | O_CREAT, 0666);
    if (fd < 0 || ftruncate(fd, (off_t)size) != 0) { perror(path); return -1; }
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) { perror("mmap"); return -1; }
    S = (tg_shm_t *)p;
    R = (uint8_t *)p + TG_SHM_HDR;
    S->ring_size = TG_RING;
    S->hdr_size = TG_SHM_HDR;
    S->version = TG_SHM_VERSION;
    S->mhz = (uint32_t)mhz;
    S->state = TG_ST_STARTING;
    __atomic_store_n(&S->stream_id, S->stream_id + 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&S->magic, TG_SHM_MAGIC, __ATOMIC_RELEASE);
    return 0;
}

static void ring_put(const int8_t *src, uint32_t n)
{
    uint64_t wr = S->wr;
    while (n) {
        const uint32_t off = (uint32_t)(wr & (TG_RING - 1u)), k = n < TG_RING - off ? n : TG_RING - off;
        memcpy(R + off, src, k);
        src += k; n -= k; wr += k;
    }
    __atomic_store_n(&S->wr, wr, __ATOMIC_RELEASE);
}

static void ring_publish(void)
{
    __atomic_add_fetch(&S->seq, 1u, __ATOMIC_RELEASE);
#ifdef __linux__
    syscall(SYS_futex, &S->seq, FUTEX_WAKE, 4, NULL, NULL, 0);
#endif
}

/* lost samples: a 0x7f/0x80 run (>= 256, AnalG3N's hole marker, blanked by the daemon), shorter ones as no change */
static void ring_lost(uint32_t n)
{
    static int8_t buf[4096];
    int8_t fill_a = n >= 256u ? 0x7f : 0, fill_b = n >= 256u ? (int8_t)0x80 : 0;
    for (uint32_t i = 0; i < sizeof buf; i += 2) { buf[i] = fill_a; buf[i + 1] = fill_b; }
    if (n > 1u << 20) n = 1u << 20;               /* the decoder only needs to know a gap is long */
    while (n) { const uint32_t k = n < sizeof buf ? n : (uint32_t)sizeof buf; ring_put(buf, k); n -= k; }
}

/* ---- discriminator with the phase-impulse click filter (fm_cvbs_demod.c, CVBS_CLICK_IMPULSES) ---- */
#define CVBS_IMPULSE 24
static inline int8_t impulse_e(int8_t a, int8_t b)
{
    const int big = (a < 0 ? -a : a) >= CVBS_IMPULSE && (b < 0 ? -b : b) >= CVBS_IMPULSE;
    return ((a ^ b) < 0 && big) ? (int8_t)(((int)b - (int)a) >> 1) : 0;
}
static struct { uint8_t ph; int8_t d, e; int have; } F;     /* last phase, pending delta, its predecessor's e */

static void disc_reset(void) { F.have = 0; F.d = 0; F.e = 0; }

static void disc(const uint8_t *p, int n)
{
    static int8_t out[OFFSET_BLOCK + 16];
    int m = 0;
    for (int i = 0; i < n; i++) {
        if (!F.have) { F.ph = p[i]; F.have = 1; F.d = 0; F.e = 0; continue; }
        const int8_t dn = (int8_t)(uint8_t)(p[i] - F.ph);
        F.ph = p[i];
        const int8_t e = impulse_e(F.d, dn);
        int8_t o = (int8_t)(uint8_t)(F.d + e - F.e);
        if (o == -128) o = -127;
        out[m++] = o;
        F.e = e; F.d = dn;
    }
    if (m) ring_put(out, (uint32_t)m);
}

/* ---- the cleaner (view.c clean / block_done) ---- */
static int g_gain;
static uint32_t g_flags;
static int g_mrc4_dc, g_lowpass = 1;
static uint8_t g_ph[OFFSET_BLOCK];

static void gain_follow(const struct iqp_frame_hdr *h)
{
    static gain_t k; static int begun;
    const int step = (h->fmt & IQP_FMT_MASK) == IQP_FMT_IQ8X4 ? 16 : 1;
    if (begun != step) { begun = step; gain_init_step(&k, step); }
    const int g = gain_frame(&k, h->n, h->peak, g_gain);
    if (g != g_gain) radio_gain(g_gain = g);
}

static void clean(const radio_frame_t *r)
{
    static uint8_t iq44[256];
    static uint32_t lost;
    static uint32_t epoch;
    static antenna_join_t join;
    lost += r->u.h.lost;
    const int n = (int)r->u.h.n;
    if (!n) return;
    if (n > OFFSET_BLOCK) return;                 /* not a frame the cleaner knows */
    const uint8_t *src = r->u.bytes + sizeof r->u.h;
    const int ant = (int)IQP_FMT_ANT(r->u.h.fmt);
    uint8_t *ph = g_ph;
    if ((r->u.h.fmt & IQP_FMT_MASK) == IQP_FMT_IQ44) {
        if (!iq44[0]) iqp_build_iq44_lut(iq44);
        for (int i = 0; i < n; i++) ph[i] = iq44[src[i]];
    } else if ((r->u.h.fmt & IQP_FMT_MASK) == IQP_FMT_IQ8X4) {
        static mrc4_t m; static uint8_t lut[IQP_LUT_SIZE]; static int built;
        static iqlp_t lp; static int lp_on;
        if (!built) { iqp_build_phase_lut(lut); built = 1; }
        m.dc = g_mrc4_dc;
        if (g_lowpass != lp_on || lost) { iqlp_reset(&lp); lp_on = g_lowpass; }   /* no history across a gap */
        if (lp_on && n <= IQLP_MAX) {
            mrc4_iq(&m, (const int8_t *)src, n, iqlp_i(&lp), iqlp_q(&lp));
            iqlp_phase(&lp, n, lut, ph);
        } else mrc4_phase(&m, (const int8_t *)src, n, lut, ph);
        double t = m.p[0] + m.p[1] + m.p[2] + m.p[3];
        if (t > 0) for (int a = 0; a < 4; a++) S->ant_pct[a] = (uint32_t)(m.p[a] * 100.0 / t + 0.5);
    } else if ((r->u.h.fmt & IQP_FMT_MASK) == IQP_FMT_PH8X2) {
        static pair_t pair; static uint8_t lut[IQP_LUT_SIZE]; static int built;
        if (!built) { iqp_build_phase_lut(lut); built = 1; }
        pair_phase(&pair, src, n, ant, lut, ph);
    } else memcpy(ph, src, (size_t)n);
    if (r->gain_epoch != epoch) { epoch = r->gain_epoch; offset_regain(); }
    float d[2];
    const int sure = __atomic_load_n(&S->locked, __ATOMIC_ACQUIRE) != 0u;
    offset_remove(ph, n, ant, sure, d);
    antenna_join(&join, ph, n, ant, !lost);
    if (lost) { ring_lost(lost); disc_reset(); S->lost_total += lost; lost = 0; }
    disc(ph, n);
    S->ant = (uint32_t)ant;
}

static int stream(int mhz, int antennas, int wide, const char *shm)
{
    if (shm_open_ring(shm, mhz) < 0) return 1;
    if (radio_open() < 0) { S->state = TG_ST_FAILED; fprintf(stderr, "tg_radio: no radio, or no hook in it\n"); return 1; }
    radio_gain(g_gain);
    if (radio_tune(mhz) < 0) { S->state = TG_ST_FAILED; fprintf(stderr, "tg_radio: cannot tune to %d MHz\n", mhz); radio_close(); return 1; }
    g_flags = (wide ? RADIO_FLAGS_20 : RADIO_FLAGS) | (antennas >= 4 ? IQP_F_FOUR : antennas == 2 ? IQP_F_COMBINE : 0u);
    g_mrc4_dc = wide ? 3 : 2;
    if (radio_start(RADIO_ALL, g_flags) < 0) { S->state = TG_ST_FAILED; radio_close(); return 1; }
    /* the first stream after the radio's load can run at twice the rate asked for: started again it runs right */
    for (const uint64_t t0 = now_us(); now_us() - t0 < 150000u;) if (radio_next(20)) radio_done();
    radio_stats_t rs;
    radio_stats(&rs);
    if (rs.packed && rs.ring_lost * 4 > rs.packed) {
        fprintf(stderr, "tg_radio: %.0f%% lost at the start, the stream starts again\n", rs.ring_lost * 100.0 / (double)(rs.packed + rs.ring_lost));
        radio_stop();
        if (radio_start(RADIO_ALL, g_flags) < 0) { S->state = TG_ST_FAILED; radio_close(); return 1; }
    }
    struct sched_param sp = { .sched_priority = 3 };
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != 0) setpriority(PRIO_PROCESS, 0, -10);
    S->state = TG_ST_STREAMING;
    fprintf(stderr, "tg_radio: streaming %d MHz, %s MHz, antennas %d\n", mhz, wide ? "20" : "10", antennas);
    uint64_t last = now_us();
    while (!g_exit) {
        radio_frame_t *r = radio_next(500);
        if (!r) {
            radio_stats(&rs);
            if (rs.failed) { S->state = TG_ST_FAILED; break; }
            continue;
        }
        if (r->u.h.n) {
            const int pk = (int)r->u.h.peak;
            S->signal_db = (int32_t)lrint(20 * log10((pk < 1 ? 1 : pk) / 2047.0)) - g_gain - 30;
        }
        gain_follow(&r->u.h);
        clean(r);
        radio_done();
        S->frames++;
        S->gain = g_gain;
        ring_publish();
        const uint64_t t = now_us();
        if (t - last > 1000000u) {
            last = t;
            radio_stats(&rs);
            S->ring_lost = (uint32_t)rs.ring_lost; S->pauses = rs.pauses; S->restarts = rs.restarts;
            __atomic_add_fetch(&S->alive, 1u, __ATOMIC_RELEASE);
        }
    }
    radio_stop();
    S->state = g_exit ? TG_ST_STOPPED : TG_ST_FAILED;
    ring_publish();
    return S->state == TG_ST_FAILED;
}

#ifndef TG_NO_MAIN   /* test_tg_clean.c includes this file */
int main(int argc, char **argv)
{
    struct sigaction sa = { .sa_handler = on_signal };
    sigaction(SIGINT, &sa, NULL); sigaction(SIGTERM, &sa, NULL); sigaction(SIGHUP, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stderr, NULL, _IOLBF, 0);
    if (argc == 3 && !strcmp(argv[1], "load")) return radio_load(argv[2], &g_exit) < 0 ? (radio_stock(1), 1) : 0;
    if (argc == 2 && !strcmp(argv[1], "stock")) return radio_stock(1) < 0;
    if (argc >= 2 && !strcmp(argv[1], "stream")) {
        int mhz = 0, antennas = 4, wide = 1;
        const char *shm = TG_SHM_PATH;
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "-f") && i + 1 < argc) mhz = atoi(argv[++i]);
            else if (!strcmp(argv[i], "-a") && i + 1 < argc) antennas = atoi(argv[++i]);
            else if (!strcmp(argv[i], "-n")) wide = 0;
            else if (!strcmp(argv[i], "-o") && i + 1 < argc) shm = argv[++i];
        }
        if (mhz < 5000 || mhz > 6100) { fprintf(stderr, "tg_radio: -f MHz\n"); return 2; }
        const int rc = stream(mhz, antennas, wide, shm);
        fflush(NULL);
        _exit(rc);
    }
    fprintf(stderr, "usage: %s load <hook> | stock | stream -f MHz [-a 1|2|4] [-n] [-o shm]\n", argv[0]);
    return 2;
}
#endif
