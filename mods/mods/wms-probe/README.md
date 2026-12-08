# wms-probe — read-only dump of the WMS software link table

`get_sw_link_table(void *out)` is a **local** symbol in the stripped PIE
`/system/bin/dji_network` (offset `0x18fa0`); it `memcpy`s `0x148` bytes of
`DAT_00175258`. The probe finds the PIE base via `/proc/self/maps` and calls
`base + 0x18fa0` (falling back to `dlsym`). Layout (from `set_sw_bitrate`):

- byte 1 = slot count
- slot `i` at `i*0x28`: port (u16) at `+8`, bitrate (u16) at `+0x20`

The probe calls `get_sw_link_table` and writes a text dump to
`/data/local/tmp/odji/wms-link-table.txt`. It is **read-only**.

## Runbook (when the air link/WMS is active)

`dji_network` is normally started by the link/service path. Stop it, start it
manually with the probe, then restore:

```sh
# find the service/prop on your build:
ps -A | grep dji_network
getprop | grep -i network

setprop ctl.stop <dji_network service>
LD_PRELOAD=/vendor/wms_probe.so ODJI_WMS_AUTOSTART=1 \
  setsid /system/bin/dji_network >/data/local/tmp/dji_network.log 2>&1 </dev/null &
sleep 4
cat /data/local/tmp/odji/wms-link-table.txt
# restore:
killall dji_network
setprop ctl.start <dji_network service>
```

If the table is not populated (`get_sw_link_table failed`), the WMS/air link is
not active; the port/bitrate slots are only valid with a linked air unit.

## Direct /proc/<pid>/mem read (no preload)

The running init-managed `dji_network` maps are readable from `dji_services`:

```sh
p=$(ps -A | grep dji_network | awk '{print $2}')
base=$(grep ' /system/bin/dji_network' /proc/$p/maps | head -1 | cut -d- -f1)
# table DAT_00175258 -> file VA 0x75258
dd if=/proc/$p/mem of=/data/local/tmp/wms-table.bin bs=1 \
   skip=$((0x$base + 0x75258)) count=328
od -An -tx1 /data/local/tmp/wms-table.bin
```

This bypasses both `dlsym` and the M1 preload. The table is only valid while
the air link is active.

## Status

Host parser test: `test_wms_probe: OK` (synthetic table, two slots). O4-linked
device attempt 2026-12-04: the init-managed `dji_network` runs, but the M1
manual start from `dji_services` never maps `/system/bin/dji_network` in the
probe process (`base=0` in all 72 `init` lines); the fork-server does not
initialise the WMS table that way. The probe is ready for a working preload or
WMS-IPC query path. See `analysis/air-link-bitrate-2026-12-04.md` §2c.
