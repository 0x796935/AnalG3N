/*
 * mod_hdvt_channel — odji-mod (original code, MIT).
 *
 * Purpose: make the HdvtManager channel list visible and (opt-in) seedable
 * from inside the goggles' UI process, without a host DUML session.
 *
 * Why: on N3 0900 the stock manual channel path is
 *
 *     UI -> gs_modem_settings_set_channel_idx -> hdvt_set_channel
 *        -> HdvtManager::modemSetChannel(index)
 *             nf = list[index]                 (HdvtManager +0x4a/+0x4b)
 *             if (nf == 0) return -1001
 *             send 09/0D {01, nf} to peer 0x0e
 *
 * and the list is only filled by the die's 09/1B push. Without a link the
 * list is empty, so the manual menu has nothing to select. This mod lets us
 * (a) log the list as the UI sees it and (b) optionally seed a static plan
 * (the 5.8 GHz plan from track F) so the stock menu/selector can be used.
 *
 * Safety:
 *   - Read-only by default. Seeding requires an explicit command file line.
 *   - Seeding is refused unless ro.build.version.incremental == 29024
 *     (fw 0900, the only build whose offsets are known). On any other build
 *     the mod stays read-only.
 *   - Only the HdvtManager singleton's list area is written; no DUML frames,
 *     no TX, no /system, no partitions. The loader's crash guard + DISABLED
 *     kill switch still apply.
 *   - No setter is called from the mod thread; the user selects a channel in
 *     the stock UI, which calls hdvt_set_channel on the UI thread.
 *
 * Commands (write to /data/local/tmp/odji/hdvt-channel.cmd, then rename):
 *     list                 log count/band/bw and every {nf,rssi}
 *     seed58               seed the static 5.8 GHz + HAM plan
 *     seed 2584,2619,...   seed up to 16 NFs (decimal or 0x...)
 *     clear                set count = 0
 *
 * Log: /data/local/tmp/odji/hdvt-channel.log (capped).
 *
 * Offsets are from artifacts/zv300-0900/decomp/libapp_util.so.c:
 *   modemSetChannel @0x2fa5d0, modemSdrSignalStrengthCb @0x2f1d50.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <unistd.h>
#include <dlfcn.h>
#include <sys/stat.h>
#include <time.h>

#ifndef ODJI_HDVT_NO_THREAD
#include <pthread.h>
#endif

#if defined(__ANDROID__) && !defined(ODJI_HDVT_TEST)
#include <sys/system_properties.h>
#endif

#include "../../api.h"

#define STATE_DIR   "/data/local/tmp/odji"
#define LOGFILE     STATE_DIR "/hdvt-channel.log"
#define CMDFILE     STATE_DIR "/hdvt-channel.cmd"
#define LOG_CAP     400

#define OFF_COUNT   0x4a
#define OFF_LIST    0x4b
#define OFF_STATS   0x28
#define STATS_N     17
#define OFF_MODE    0x1b
#define OFF_BAND    0x1c
#define OFF_BW      0x1d
#define OFF_NF      0x1e
#define OFF_DUAL    0x20
#define OFF_RACING  0x21
#define OFF_SEQ     0x168
#define OFF_ACK     0x172
#define OFF_PEER    0x225
#define MAX_CH      16
#define LIST_BYTES  (1 + MAX_CH * 4)

/* Track F, 20/10 MHz: 5770.5 / 5805.5 / 5839.5, 40 MHz: 5745.5 / 5829.5,
 * HAM: 5620.5 / 5660.5 / 5695.5 / 5880.5 / 5914.5 MHz. */
static const uint16_t PLAN58[] = {
    2584, 2619, 2653,   /* 5770.5 / 5805.5 / 5839.5 */
    2559, 2643,         /* 5745.5 / 5829.5 (40 MHz) */
    2434, 2474, 2509, 2694, 2728, /* HAM */
};

static void *g_mgr;
static void *(*g_getInstance)(void);
static int   (*g_modemSetChannel)(void *, uint16_t);
static void  (*g_hdvt_set_channel)(uint16_t);
static int   (*g_modemGetVTConfig)(void *, int);
static int    g_readonly = 1;
static int    g_log_lines;
static uint8_t g_last_count;
static uint16_t g_last_sig;
static uint16_t g_last_ssig;
static uint16_t g_last_vsig;

#ifndef ODJI_HDVT_NO_THREAD
static volatile int g_run;
static pthread_t g_thread;
#endif

/* ---- small helpers ---------------------------------------------------- */

static uint8_t rd8(void *base, size_t off)
{
    return *(volatile uint8_t *)((char *)base + off);
}

static uint16_t rd16(void *base, size_t off)
{
    uint16_t v;
    memcpy(&v, (char *)base + off, sizeof v);
    return v;
}

static void wr8(void *base, size_t off, uint8_t v)
{
    *(volatile uint8_t *)((char *)base + off) = v;
}

static void wr16(void *base, size_t off, uint16_t v)
{
    memcpy((char *)base + off, &v, sizeof v);
}

static double nf_to_mhz(uint16_t nf)
{
    if (nf >= 0x385 && nf <= 0x4b0) return 2400.5 + (nf - 1001);
    if (nf >= 0x824 && nf <= 0x8eb) return 5150.5 + (nf - 2084);
    if (nf >= 0x8ec && nf <= 0xa67) return 5470.5 + (nf - 2284);
    return 0.0;
}

static void logline(const char *fmt, ...)
{
    if (g_log_lines >= LOG_CAP) return;
    FILE *f = fopen(LOGFILE, "a");
    if (!f) return;
    fprintf(f, "[%ld] ", (long)time(NULL));
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
    g_log_lines++;
}

/* ---- build gate ------------------------------------------------------- */

#if defined(ODJI_HDVT_TEST)
static int supported_build(void) { return 1; }
#elif defined(__ANDROID__)
static int supported_build(void)
{
    /* Only 0900 (incremental 29024) has verified HdvtManager offsets. */
    char v[PROP_VALUE_MAX] = {0};
    __system_property_get("ro.build.version.incremental", v);
    return strcmp(v, "29024") == 0;
}
#else
static int supported_build(void) { return 0; }
#endif

/* ---- list operations -------------------------------------------------- */

static void log_list(const char *tag)
{
    if (!g_mgr) {
        logline("%s: no HdvtManager", tag);
        return;
    }
    uint8_t n = rd8(g_mgr, OFF_COUNT);
    if (n > MAX_CH) {
        logline("%s: implausible count %u (not ready?)", tag, n);
        return;
    }
    char buf[1200];
    int off = snprintf(buf, sizeof buf, "%s: count=%u band=%u bw=%u",
                       tag, n, rd8(g_mgr, OFF_BAND), rd8(g_mgr, OFF_BW));
    for (int i = 0; i < n; i++) {
        uint16_t nf = rd16(g_mgr, OFF_LIST + i * 4);
        uint16_t rssi = rd16(g_mgr, OFF_LIST + i * 4 + 2);
        off += snprintf(buf + off, sizeof buf - off,
                        " [%d]nf=%u(%.1fMHz)rssi=%u",
                        i, nf, nf_to_mhz(nf), rssi);
        if (off > (int)sizeof(buf) - 80) break;
    }
    logline("%s", buf);

    /* 09/40 per-channel stats: 17 x u16 at +0x28 (modemSdrChnlStatPush). */
    char sbuf[256];
    int soff = 0;
    for (int i = 0; i < STATS_N && soff < (int)sizeof(sbuf) - 16; i++)
        soff += snprintf(sbuf + soff, sizeof sbuf - soff, "%u%s",
                         rd16(g_mgr, OFF_STATS + i * 2),
                         (i == STATS_N - 1) ? "" : ",");
    logline("%s: stats=[%s]", tag, sbuf);
}

/* Applied VT config, as handleVTConfig stores it (libapp_util 0x2f0230):
 * mode +0x1b, bw +0x1d, nf +0x1e, band +0x1c, dual +0x20, racing +0x21. */
static void log_vt_config(const char *tag)
{
    if (!g_mgr) return;
    uint16_t nf = rd16(g_mgr, OFF_NF);
    logline("%s: vt mode=%u bw=%u nf=%u(%.1fMHz) band=%u dual=%u racing=%u "
            "ack=%u peer=%u", tag, rd8(g_mgr, OFF_MODE), rd8(g_mgr, OFF_BW),
            nf, nf_to_mhz(nf), rd8(g_mgr, OFF_BAND), rd8(g_mgr, OFF_DUAL),
            rd8(g_mgr, OFF_RACING), rd8(g_mgr, OFF_ACK), rd8(g_mgr, OFF_PEER));
}

static int seed_nfs(const uint16_t *nfs, int n)
{
    if (!g_mgr) {
        logline("seed refused: no HdvtManager");
        return -1;
    }
    if (g_readonly) {
        logline("seed refused: read-only (build != 0900/29024)");
        return -1;
    }
    if (n < 0) n = 0;
    if (n > MAX_CH) n = MAX_CH;
    /* Write entries first, count last: a concurrent stock reader then sees
     * either the old count with new entries (ignored) or the new count. */
    for (int i = 0; i < MAX_CH; i++) {
        uint16_t nf = (i < n) ? nfs[i] : 0;
        wr16(g_mgr, OFF_LIST + i * 4, nf);
        wr16(g_mgr, OFF_LIST + i * 4 + 2, 0);
    }
    wr8(g_mgr, OFF_COUNT, (uint8_t)n);
    logline("seeded %d channels", n);
    log_list("after-seed");
    return n;
}

static int parse_nf(const char *s, uint16_t *out)
{
    char *end = NULL;
    long v = strtol(s, &end, 0);
    if (end == s || v < 0 || v > 0xFFFF) return -1;
    *out = (uint16_t)v;
    return 0;
}

static void handle_command(const char *line)
{
    while (*line == ' ' || *line == '\t') line++;
    if (!*line || *line == '#') return;
    if (!strcmp(line, "list") || !strcmp(line, "dump")) {
        log_list("cmd");
    } else if (!strcmp(line, "get") || !strcmp(line, "vt")) {
        if (g_modemGetVTConfig && g_mgr) {
            int rc = g_modemGetVTConfig(g_mgr, 1);
            logline("vt request rc=%d", rc);
            log_vt_config("vt-after-get");
        } else {
            logline("vt request unavailable (symbol or manager missing)");
        }
    } else if (!strcmp(line, "seed58")) {
        seed_nfs(PLAN58, (int)(sizeof PLAN58 / sizeof PLAN58[0]));
    } else if (!strcmp(line, "clear")) {
        seed_nfs(NULL, 0);
    } else if (!strncmp(line, "seed ", 5)) {
        uint16_t nfs[MAX_CH];
        int n = 0;
        const char *p = line + 5;
        while (*p && n < MAX_CH) {
            while (*p == ' ' || *p == ',') p++;
            if (!*p) break;
            char tmp[32];
            size_t k = 0;
            while (*p && *p != ',' && *p != ' ' && k < sizeof tmp - 1) tmp[k++] = *p++;
            tmp[k] = 0;
            uint16_t nf;
            if (parse_nf(tmp, &nf) == 0) nfs[n++] = nf;
        }
        seed_nfs(nfs, n);
    } else {
        logline("unknown command: %s", line);
    }
}

static void process_cmd(void)
{
    /* Claim the file atomically: rename it first, so a new command written
     * while we read is not deleted by our unlink(). */
    char done[256];
    snprintf(done, sizeof done, "%s.done", CMDFILE);
    struct stat st;
    if (stat(CMDFILE, &st) != 0)
        return;
    /* Ignore stale commands left over from an earlier session/boot. */
    if (time(NULL) - st.st_mtime > 120) {
        rename(CMDFILE, done);
        unlink(done);
        logline("ignored stale command file (mtime %ld)", (long)st.st_mtime);
        return;
    }
    if (rename(CMDFILE, done) != 0)
        return;
    FILE *f = fopen(done, "r");
    if (f) {
        char line[512];
        while (fgets(line, sizeof line, f)) {
            char *nl = strpbrk(line, "\r\n");
            if (nl) *nl = 0;
            handle_command(line);
        }
        fclose(f);
    }
    unlink(done);
}

static void poll_once(void)
{
    if (!g_mgr && g_getInstance) {
        g_mgr = g_getInstance();
        if (g_mgr) {
            logline("HdvtManager=%p", g_mgr);
            /* Log the initial state even when count == 0; otherwise a
             * link-less session looks like the mod did nothing. */
            log_list("initial");
        }
    }
    if (g_mgr) {
        uint8_t n = rd8(g_mgr, OFF_COUNT);
        uint16_t sig = 0;
        uint16_t ssig = 0;
        if (n <= MAX_CH) {
            for (int i = 0; i < n; i++)
                sig = (uint16_t)(sig * 31 + rd16(g_mgr, OFF_LIST + i * 4));
        }
        for (int i = 0; i < STATS_N; i++)
            ssig = (uint16_t)(ssig * 31 + rd16(g_mgr, OFF_STATS + i * 2));
        if (n != g_last_count || sig != g_last_sig || ssig != g_last_ssig) {
            g_last_count = n;
            g_last_sig = sig;
            g_last_ssig = ssig;
            log_list("list");
        }
        uint16_t vsig = (uint16_t)(rd8(g_mgr, OFF_MODE) * 31 +
                                   rd8(g_mgr, OFF_BW));
        vsig = (uint16_t)(vsig * 31 + rd16(g_mgr, OFF_NF));
        vsig = (uint16_t)(vsig * 31 + rd8(g_mgr, OFF_BAND));
        vsig = (uint16_t)(vsig * 31 + rd8(g_mgr, OFF_DUAL));
        vsig = (uint16_t)(vsig * 31 + rd8(g_mgr, OFF_RACING));
        if (vsig != g_last_vsig) {
            g_last_vsig = vsig;
            log_vt_config("vt");
        }
    }
    process_cmd();
}

/* ---- mod lifecycle ---------------------------------------------------- */

#ifndef ODJI_HDVT_NO_THREAD
static void *worker(void *arg)
{
    (void)arg;
    /* Let the UI finish its own init before we read the singleton. */
    sleep(2);
    while (g_run) {
        poll_once();
        usleep(500000);
    }
    return NULL;
}
#endif

static int mod_init(void)
{
    mkdir(STATE_DIR, 0755);
    logline("hdvt-channel: init");
    g_getInstance = (void *(*)(void))dlsym(RTLD_DEFAULT,
                                           "_ZN11HdvtManager11getInstanceEv");
    g_modemSetChannel = (int (*)(void *, uint16_t))dlsym(
        RTLD_DEFAULT, "_ZN11HdvtManager15modemSetChannelEt");
    g_hdvt_set_channel = (void (*)(uint16_t))dlsym(RTLD_DEFAULT,
                                                    "hdvt_set_channel");
    g_modemGetVTConfig = (int (*)(void *, int))dlsym(
        RTLD_DEFAULT, "_ZN11HdvtManager16modemGetVTConfigEb");
    g_readonly = !supported_build();
    logline("symbols: getInstance=%p modemSetChannel=%p hdvt_set_channel=%p "
            "modemGetVTConfig=%p readonly=%d", (void *)g_getInstance,
            (void *)g_modemSetChannel, (void *)g_hdvt_set_channel,
            (void *)g_modemGetVTConfig, g_readonly);
    if (!g_getInstance) {
        logline("HdvtManager::getInstance not found; staying passive");
        return 0;
    }
#ifndef ODJI_HDVT_NO_THREAD
    g_run = 1;
    if (pthread_create(&g_thread, NULL, worker, NULL) != 0) {
        logline("pthread_create failed; passive");
        g_run = 0;
    }
#endif
    return 0;
}

static void mod_exit(void)
{
#ifndef ODJI_HDVT_NO_THREAD
    if (g_run) {
        g_run = 0;
        pthread_join(g_thread, NULL);
    }
#endif
    logline("hdvt-channel: exit");
}

static const odji_mod_t MOD = {
    .name = "hdvt-channel",
    .version = "0.1.0",
    .api_version = ODJI_MOD_API_VERSION,
    .init = mod_init,
    .exit = mod_exit,
    .register_menu = NULL,
};

ODJI_MOD_API_EXPORT const odji_mod_t *odji_mod_entry(void)
{
    return &MOD;
}

/* ---- host-test hooks (not used on device) ----------------------------- */
#ifdef ODJI_HDVT_TEST
void odji_hdvt_test_poll(void) { poll_once(); }
void odji_hdvt_test_set_mgr(void *m) { g_mgr = m; }
int  odji_hdvt_test_seed(const uint16_t *nfs, int n) { return seed_nfs(nfs, n); }
void odji_hdvt_test_readonly(int v) { g_readonly = v; }
#endif
