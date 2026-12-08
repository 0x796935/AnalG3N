/*
 * mod_ftp_creds_watch — example odji-mod (original code, MIT).
 *
 * Context (repo findings): on the N3, dji_ftpd runs as root and the Windows
 * Assistant receives per-session ftp_user/ftp_pwd inside a DUML log-info
 * reply (see analysis/n3-ftpd-static-2026-11-08.md and
 * FINDINGS_2026-11-28_entrypoints.md §6). Watching for those strings is a
 * HOST-side passive-listen job (mods/host/ftp_creds_watch.py) — the goggles
 * cannot sniff their own USB traffic from inside.
 *
 * This on-device mod is a marker: it logs presence and never touches
 * /etc/ftp.conf itself. Credential material is NEVER written by this mod;
 * the host tool stores findings locally with 0600 and never commits them.
 */
#define _GNU_SOURCE
#include <stdio.h>

#include "../../api.h"

#define LOGFILE "/data/local/tmp/odji/ftp-creds-watch.log"

static void logline(const char *msg)
{
    FILE *f = fopen(LOGFILE, "a");
    if (!f) return;
    fprintf(f, "%s\n", msg);
    fclose(f);
}

static int mod_init(void)
{
    logline("ftp-creds-watch: marker present; watching is host-side "
            "(mods/host/ftp_creds_watch.py); no creds are stored on-device");
    return 0;
}

static void mod_exit(void)
{
    logline("ftp-creds-watch: exit");
}

static int mod_menu(const char *label, odji_menu_cb cb, void *user)
{
    (void)label; (void)cb; (void)user;
    logline("ftp-creds-watch: menu register requested (bridge not implemented yet)");
    return 0;
}

static const odji_mod_t MOD = {
    .name = "ftp-creds-watch",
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
