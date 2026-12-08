/*
 * mod_sdr_status — example odji-mod (original code, MIT).
 *
 * Purpose: keep a device-side log of the SDR/OFDM control surface
 * (DUML cmd_set 0x09 on target 0x0E — see FINDINGS_2026-11-28_entrypoints.md §3:
 * 09/A0 = live u32 tick ~1800/s, 09/45 and 09/89 = static config pairs).
 *
 * The goggles are the USB *device*, so the DUML query runs on the host
 * (mods/host/sdr_status.py, read-only, blocklist enforced). The host drops a
 * snapshot at /data/local/tmp/odji/sdr-snapshot.json (via adb); this mod
 * tails it and appends it to the device-side log every 5 s.
 *
 * TODO(on-device root): replace the snapshot file with an in-process read of
 * the same register (the uav_ofdm_get_sssfn equivalent) once we have REA'd
 * the owning library. Placeholder: sdr_read_tick_local() below.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>

#include "../../api.h"

#define STATE_DIR   "/data/local/tmp/odji"
#define SNAPSHOT    STATE_DIR "/sdr-snapshot.json"
#define LOGFILE     STATE_DIR "/sdr-status.log"

static volatile int g_run = 0;
static pthread_t g_th;

/* Placeholder for the future in-process read of the SDR tick register.
 * Returns -1 = not available yet (host-side snapshot is used instead). */
static long sdr_read_tick_local(void)
{
    return -1;
}

static void append_log(const char *line)
{
    FILE *f = fopen(LOGFILE, "a");
    if (!f) return;
    fprintf(f, "%s\n", line);
    fclose(f);
}

static void *worker(void *arg)
{
    (void)arg;
    char line[1024];
    while (g_run) {
        long tick = sdr_read_tick_local();
        FILE *s = fopen(SNAPSHOT, "r");
        if (s) {
            char buf[768] = {0};
            size_t n = fread(buf, 1, sizeof buf - 1, s);
            fclose(s);
            /* snapshot is one-line JSON written by the host poller */
            snprintf(line, sizeof line, "tick_local=%ld snapshot=%.*s",
                     tick, (int)n, buf);
        } else {
            snprintf(line, sizeof line, "tick_local=%ld snapshot=<none>", tick);
        }
        append_log(line);
        sleep(5);
    }
    return NULL;
}

static int mod_init(void)
{
    append_log("sdr-status: init");
    g_run = 1;
    if (pthread_create(&g_th, NULL, worker, NULL) != 0) {
        append_log("sdr-status: pthread_create failed, running without worker");
    }
    return 0;
}

static void mod_exit(void)
{
    g_run = 0;
    pthread_join(g_th, NULL);
    append_log("sdr-status: exit");
}

static int mod_menu(const char *label, odji_menu_cb cb, void *user)
{
    (void)label; (void)cb; (void)user;
    /* menu bridge is a placeholder in the loader — just log the request */
    append_log("sdr-status: menu register requested (bridge not implemented yet)");
    return 0;
}

static const odji_mod_t MOD = {
    .name = "sdr-status",
    .version = "0.1.0",
    .api_version = ODJI_MOD_API_VERSION,
    .init = mod_init,
    .exit = mod_exit,
    .register_menu = mod_menu,
};

ODJI_MOD_API_EXPORT const odji_mod_t *odji_mod_entry(void)
{
    return &MOD;
}
