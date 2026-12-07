# menu-inject — native ODJI row in the N3 stock sidebar

An odji-mod (and E420Z/n3mods-compatible mod) that adds an **ODJI** row to the
stock left sidebar on the DJI Goggles N3, without an overlay, input hooks or
frame compositing.

## How

The N3 stock sidebar is `DuThemedControlsMainMenu`; its list is an
`MxBindableAbstractMenu`. The mod patches the menu object's `Reload` (slot 55)
and `Dismiss` (slot 57), wraps the object's data source (menu object + `73*8`)
with a private vtable (`Size` slot 11, `At` slot 12), and inserts one row at
index 0 built from the first stock row template. `EwNewStringAnsi` creates the
title in the same Reload frame; the stock `Postreload` (slot 60) +
`CoreVerticalList_OnSetNoOfItems` force the list rebuild.

The object vtable pointers are read from the `libew_gls.so` GOT slots
`+0x6316bf0` (main) and `+0x6319460` (more) after the EW library is mapped;
the method slots are filled at EW init, so the patch runs from a late thread.
These are **documented facts** from the E420Z N3 app's UI-SDK/UI-INTERNALS
docs (MIT project; natartos-derived files are AGPL — no code is copied here).

## Safety

- **Opt-in:** `touch /data/local/tmp/odji/menu-inject-on`, then restart the UI.
- **Build-gated:** only fw 0900 (`ro.build.version.incremental=29024`).
- Only the **object** vtable and the target data source are patched; the
  shared class descriptors are never touched.
- No `/system`, no frame suppression, no input hooks, no partitions.
- The row action only writes `/data/local/tmp/odji/menu.cmd`; the host daemon
  `mods/host/menu_actions.py` performs the action.

## Command cycle

Each press of the ODJI row advances a cycle and appends one line to
`/data/local/tmp/odji/menu.cmd`:

```
analog -> open -> capture -> status -> close -> analog -> ...
```

| Command | Action (host daemon) |
|---|---|
| `analog` | show the ODJI Analog settings menu (`analog-on`) |
| `open` / `close` | toggle the overlay panel (`overlay-on`) |
| `capture` | take a screenshot (`capture-on`) |
| `status` | print overlay health + frame count |

`menu_actions.py` also accepts `analog-off` and `analog-toggle` if you want a
dedicated command instead of the cycle.
- Recovery: remove the flag and restart the UI, or `setprop
  dji.glasses_service 0/1` for the stock init service.

## Build

```sh
./build.sh          # NDK if present, else opendji-mods-builder image
./test_host.sh      # x86-64 host test of the data-source wrapper/item
```

Outputs:

| File | Loader |
|---|---|
| `../../build/mod_menu_inject.so` | odji-mods (`odji_mod_entry`) |
| `../../build/menu_inject_n3mods.so` | E420Z `n3mods.so` (`natartos_mod_init`) |

The E420Z variant is useful as a **test path**: `n3mods.so` starts the UI in
`dji_services` (the proven domain), so the menu patch can be exercised without
solving the odji `su:s0` injection problem.

## Device paths used for the E420Z-loader test

```
/vendor/n3mods.so                 E420Z loader (35 KB, from the N3 ROOT app)
/vendor/menu_inject2.so           this mod, E420Z variant (natartos_mod_init)
/data/local/tmp/n3mods.list       /vendor/menu_inject2.so
/data/local/tmp/odji/menu-inject-on   opt-in flag
```

Recovery: remove the flag and the list entry, then `setprop
dji.glasses_service 0/1` (stock init UI). The `/vendor` files are inert while
the stock UI runs; remove them with the E420Z app's vendor write or the RCE
`rm` if desired.

## Timing fix (2026-12-03)

The `n3mods.so` loader preloads mods **before** `dji_glasses` has `dlopen`ed
`libew_gls.so`, so `EwNewStringAnsi` / `MxBindableAbstractMenu_Reload` are not
visible at `natartos_mod_init` time. The mod now defers all EW resolution to
the late thread (250 ms retry loop) and only needs `pthread_create`/`dladdr`
(libc) at init. This matches the E420Z menuinject pattern and fixes the
`set_noi=0x0` / `reload_sym=0x0` "missing EW symbols" seen in the early runs.

## On-device evidence (2026-12-03)

With `/vendor/n3mods.so` + `/vendor/menu_inject2.so` and the opt-in flag:

```
/data/local/tmp/n3mods.log:
  loaded /vendor/menu_inject2.so
  ew handle ok
  main vmt resolved
  more vmt resolved

/data/local/tmp/odji/menu-inject.log:
  set_noi=0x7351ea2680
  reload_sym=0x73520c1600
  late vtable patch done        (3 runs)
```

The UI process was alive (`dji_glasses`, PPid 1, 102 threads) after the patch.
The row's visual confirmation and the Reload-hook item creation are still
open: the sidebar must be opened while the loader UI is running, and the UI
exited after the patch in the last run (no crash log found). See
[`findings/mods-and-ui/mod-framework-and-bionic.md`](../../../findings/mods-and-ui/mod-framework-and-bionic.md).
