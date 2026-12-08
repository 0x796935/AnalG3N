# wms-bitrate — air-link port/bitrate control (WMS)

`set_sw_bitrate(short port, u16 bitrate)` is a **local** symbol in the
stripped PIE `/system/bin/dji_network` (offset `0x18ec8`); the mod finds the
PIE base via `/proc/self/maps` and calls `base + 0x18ec8` (fallback `dlsym`).
It writes the WMS link table (`DAT_00175258`; slot `i` at `i*0x28`, port `+8`, bitrate
`+0x20`). This mod polls a control file and applies the pairs when it changes:

```
# /data/local/tmp/odji/wms-bitrate.conf
0x1234 8000
0x5678 12000
```

Decimal or `0x` hex is accepted; `#`/`;` comments are ignored.

## Runbook (M1, when the air link is active)

```sh
ps -A | grep dji_network
setprop ctl.stop <dji_network service>
LD_PRELOAD=/vendor/wms_bitrate.so ODJI_WMS_BITRATE_AUTOSTART=1 \
  setsid /system/bin/dji_network >/data/local/tmp/dji_network.log 2>&1 </dev/null &
sleep 4
# write the pairs, then read back with wms-probe:
cat > /data/local/tmp/odji/wms-bitrate.conf <<CONF
0x1234 8000
CONF
cat /data/local/tmp/odji/wms-bitrate.state
# restore:
killall dji_network
setprop ctl.start <dji_network service>
```

`set_sw_bitrate` returns non-zero for an unknown port; the state file records
`applied/total/failed`. Read-back is available with `mod_wms_probe.so`
(`get_sw_link_table`).

## Safety

This **writes** the WMS link table. Use it only with the air link active and
values you intend; no `/system`, partition, OTP/RPMB or firmware writes. The
service restore returns the stock table on the next start.

## Status

Host test: `test_wms_bitrate: OK` (parser + apply, one good/one failed port).
Device verification needs a working preload into the init-managed
`dji_network` (M1 manual start did not initialise WMS on 2026-12-04) or a
WMS-IPC path.
