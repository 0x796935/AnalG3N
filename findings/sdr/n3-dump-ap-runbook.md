# Dump the decrypted N3 Sparrow2 AP image (for the TX-pool port)

**For the N3 tester.** This pulls `ap_n3.bin` — the decrypted N3 AP firmware — so the
N3 USB-TX pool addresses can be found and the pool upgrade ported (the proper fix for
the analog-stream drop). Repo `ap.bin` is the **G3** image, so we need the N3 one.

## Is this safe? Yes — read-only + volatile
- It only **reads** AP RAM (`hexdump`). It writes **no** partition, does **not** touch the
  goggles `/system`, `/vendor`, or the AnalG3N install, and does **not** `adb reboot` the
  goggles — it just pulses the **Sparrow2 radio-die** reset, exactly as normal analog
  arming (`s2_rf_switch.sh setup`) already does.
- Images are staged into **LK RAM only** (`mb`/`fbflash` are volatile here). On exit it
  restores the stock Sparrow2 service (`2ca3:1020`). A power-cycle restores 100% stock.

## Prereqs (you already have these)
- The **root-adb** session you normally use for AnalG3N (DUML-RCE → root adb).
- `adb` and **Python 3** on PATH (your Python 3.12 is fine).
- This AnalG3N repo checked out. `die_probe` on the device (your flat `/vendor/die_probe`
  is auto-detected; otherwise it's pushed from the repo).
- Only the N3 attached (the script filters to `e3t_zv300`).

## Run it (one command, from the repo root)
```bash
python sdr/tools/dump_n3_ap.py
```
It prints progress and writes **`sdr/dumps/ap_n3.bin`** (expected exactly `0x4e000` =
319488 bytes). The LK UART log is saved to `sdr/dumps/lk_uart_stage.log` if you need it.

Then **send `sdr/dumps/ap_n3.bin` back** (that's all I need to finish the port).

## Verify it is really the N3 AP image
```bash
python3 -I sdr/tools/s2img.py dis --base 0x0 --start 0xe5e0 --len 0x30 sdr/dumps/ap_n3.bin
```
- Pass the **even** address `0xe5e0` (not `0xe5e1`) — `dis` doesn't strip the thumb bit.
- It MUST decode as a `dev_write` shim: `cbz r0` (dev null), `cbz r2` (len 0),
  `ldr [r0,#4] -> ldr [r4,#0xc] -> bx ip`. If instead it's a djb2 string hash, the image
  is the G3 one (wrong) — recheck you dumped the N3.

## Find the pool functions (optional — I can do this once you send the bin)
Full procedure + the `dev+0x98` / `0x800` confirmation is in
[`findings/sdr/n3-usb-pool-addrs.md`](n3-usb-pool-addrs.md). The quick grep:
```bash
python3 -I - sdr/dumps/ap_n3.bin <<'PY'
import sys; d=open(sys.argv[1],'rb').read()
def find(sig):
    toks=sig.split()
    return [hex(i) for i in range(len(d)-len(toks))
            if all(t=='??' or d[i+j]==int(t,16) for j,t in enumerate(toks))]
print("pool_get:", find("10 B5 10 F0 ?? ?? 00 28 00 D0 08 30 10 BD"))
print("pool_put:", find("70 B5 A0 F1 08 04 05 46 C0 6A 00 21 61 63"))
PY
```

## If the wrapper errors (older checkout)
The wrapper just drives `sdr/sparrow2_lk_dump.py`. If your checkout's copy predates
`--pre-cmd`, `git pull`, or run the equivalent by hand (substitute `MSET` =
`/vendor/modem_firmware/sparrow2/za530_lite` if that dir has `ap.img`, else
`/vendor/modem_firmware/sparrow2`):
```bash
python sdr/sparrow2_lk_dump.py --product e3t_zv300 \
  --die-probe /vendor/die_probe \
  --bootarea /vendor/modem_firmware/sparrow2/bootarea.img \
  --pre-cmd "mb 0x6110bcc9 0x57" \
  --outdir sdr/dumps --region ap_n3:0x0:0x4e000 \
  --stage modem-pub_key:/vendor/modem_firmware/sparrow2/bootarea.img \
  --stage modem-sparrow-scp:MSET/scp.img \
  --stage modem-sparrow-info:/cali/sdr/nvram/share_info.bin \
  --stage modem-sparrow-amt:/cali/sdr/nvram/amt.bin \
  --stage modem-sparrow-pwr:MSET/pwr.bin \
  --stage modem-sparrow-cpnvram:/cali/sdr/nvram/cp_nvram.bin \
  --stage modem-sparrow-rfnvram:/cali/sdr/nvram/rf_nvram.bin \
  --stage modem-sparrow-ipc:MSET/ipc.bin \
  --stage modem-sparrow-dsp:MSET/dsp.img \
  --stage modem-sparrow-l1c:MSET/l1c.img \
  --stage modem-sparrow-cp:MSET/cp.img \
  --stage modem-sparrow-ap:MSET/ap.img
```
(`mb 0x6110bcc9 0x57` leaves `ap.img` decrypted in RAM without jumping; staging all 12
in order matches the proven arming flow so the AP image decrypts cleanly.)
