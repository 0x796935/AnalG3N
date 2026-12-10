/*
 * Single source of truth for the AnalG3N release version.
 *
 * Consumed by:
 *   - mods/mods/analog-menu/analog_menu.c  (top pill, SYSTEM badge, VERSION row)
 *   - mods/mods/sdr-view/sdr_view.c        (init log, module version)
 *   - mods/mods/display-hook/display_hook.c (init log, module version)
 *   - sdr/s2_sdr_daemon.c                  (--version, startup log, analog.status)
 *   - installer/build_payload.sh           (writes installer/payload/VERSION)
 *   - installer/installer.py               (reads payload/VERSION, writes /vendor/odji/VERSION)
 *
 * Adapted from HaloG3N (https://codeberg.org/tchomes/HaloG3N) by tchomes.
 */
#ifndef ANALG3N_VERSION_H
#define ANALG3N_VERSION_H

#define ANALG3N_VERSION "9.2.0"

#endif /* ANALG3N_VERSION_H */
