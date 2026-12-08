/*
 * mod_usb_adb_toggle — example odji-mod (original code, MIT).
 *
 * The USB-mode switch ((6,0x3A)/(7,0xAA) DUML frames, mode pair at
 * payload[1]/[2], target 0x1C first — corrected layout per
 * tools/n3_adb_enable6.py / FINDINGS_2026-11-28_entrypoints.md §5) is a
 * HOST-side action: the goggles are the USB device and cannot send DUML
 * frames to themselves. The real sender is mods/host/usb_adb_toggle.py,
 * gated behind --send --yes --i-own-this-device, per-session (reverts on
 * power cycle).
 *
 * This on-device mod only records in the device log that the toggle surface
 * is present, and exposes a menu placeholder. It never sends anything.
 */
#define _GNU_SOURCE
#include <stdio.h>

#include "../../api.h"

#define LOGFILE "/data/local/tmp/odji/usb-adb-toggle.log"

static void logline(const char *msg)
{
    FILE *f = fopen(LOGFILE, "a");
    if (!f) return;
    fprintf(f, "%s\n", msg);
    fclose(f);
}

static int mod_init(void)
{
    logline("usb-adb-toggle: present; switching is host-side "
            "(mods/host/usb_adb_toggle.py, confirm-gated)");
    return 0;
}

static void mod_exit(void)
{
    logline("usb-adb-toggle: exit");
}

static int mod_menu(const char *label, odji_menu_cb cb, void *user)
{
    (void)label; (void)cb; (void)user;
    logline("usb-adb-toggle: menu register requested (bridge not implemented yet)");
    return 0;
}

static const odji_mod_t MOD = {
    .name = "usb-adb-toggle",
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
