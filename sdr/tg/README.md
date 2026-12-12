# sdr/tg: FAST preset radio front end (from tinkerglass)

These files come from [tinkerglass](https://github.com/tinkerglass-org/tinkerglass) at commit 6e9e780,
`mods/analog/hook` and `mods/analog/view`. They are licensed AGPL-3.0-or-later, apart from the MIT-licensed
files that tinkerglass took from LAP87/OpenDJI (see `LICENSE.OpenDJI`). `NOTICE` and `LICENSE` are tinkerglass's
own files. They must stay with these files: they carry the attribution of toolya and natartos.

Which files:

- `hook/`: the Sparrow2 receive hook. It is built as `tg_radio_hook.bin` and loaded at 0x51000.
- `load.c` and `radio.c`: these restart the radio with the hook, then read its USB stream.
- `mrc4.c`, `iqlp.c`, `pair.c`, `offset.c`, `antenna.h` and `gain.h`: tinkerglass's cleaner. It combines the
  antennas (MRC), applies the channel low-pass, removes DC and follows the gain.

AnalG3N's own changes:

- `hook.c`: the include paths. The flat layout replaces `../view/`.
- `tg_contract.h`: the device paths, copied from tinkerglass's `contract/device.json`.
- `tg_radio_main.c` (`s2_tg_radio`): it streams, runs the cleaner, and then the FM discriminator with
  tinkerglass's phase-impulse click filter. The output goes into `tg_shm.h`'s ring.

`s2_sdr_daemon` copies that ring into its own decoder in the FAST preset. Both are separate processes and share
only that ring.

`test_tg_clean.c` is the host check: it feeds a synthetic 4-antenna FM signal and checks the sign, the scale and
the holes. `sdr/build.sh` runs it.
