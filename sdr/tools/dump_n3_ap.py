#!/usr/bin/env python3
"""Dump the decrypted N3 Sparrow2 AP image -> sdr/dumps/ap_n3.bin.

Why: porting the USB-TX big-request pool upgrade to the N3 (the proper fix for the
analog-stream POLLHUP) needs the N3 firmware's pool_get/pool_put/dev-offset values,
which are only in the N3 AP image. The repo's ap.bin is the G3 image (RE-confirmed),
so a decrypted N3 AP image must be pulled off an N3 goggle. See
findings/sdr/n3-usb-pool-addrs.md and findings/sdr/n3-stream-pollhup-diagnosis.md.

How: thin wrapper over the battle-tested sdr/sparrow2_lk_dump.py. It:
  brload bootarea -> Sparrow2 LK fastboot -> `mb 0x6110bcc9 0x57` (leaves the AP image
  DECRYPTED in RAM and does NOT jump) -> stage the 12 stock images (ap last) ->
  hexdump AP RAM 0x0..0x4e000 over the LK UART -> sdr/dumps/ap_n3.bin.

Safety: 100% READ-ONLY + volatile. It stages images into LK RAM only; it writes NO
partition, does NOT touch the goggles /system or /vendor or the AnalG3N install, and
does NOT `adb reboot` the goggles (it only pulses the Sparrow2 radio-die reset, exactly
as normal analog arming does). On exit it restores the stock Sparrow2 service
(2ca3:1020). A power-cycle restores 100% stock regardless.

Run from the repo root on the N3 tester's PC (needs: the root-adb session you already
use, `adb` + Python 3 on PATH, this repo checked out):
    python sdr/tools/dump_n3_ap.py
Then verify + grep per findings/sdr/n3-usb-pool-addrs.md.
"""
from __future__ import annotations

import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]          # the sdr/ directory
sys.path.insert(0, str(ROOT))
import sparrow2_lk_dump as s2                        # noqa: E402  (lives in sdr/)

AP_BASE = 0x0
AP_SIZE = 0x4e000          # 319488 B; same 0x0-based layout as the G3 ap.bin (vectors @ 0x400)
MD = "/vendor/modem_firmware/sparrow2"


def _first_path(out: str) -> str | None:
    for ln in out.splitlines():
        ln = ln.strip()
        if ln.startswith("/"):
            return ln
    return None


def main() -> int:
    transport, product = s2.detect_goggles_transport("e3t_zv300")
    if product != "e3t_zv300":
        print(f"ERROR: expected N3 (e3t_zv300), got {product!r}", file=sys.stderr)
        return 1
    print(f"[*] N3 ({product}) at adb transport {transport}", flush=True)

    # Locate die_probe (the tester's flat /vendor install, or the usual /data path).
    die_probe = _first_path(
        s2.run_adb(transport,
                   "for c in /data/local/tmp/die_probe /vendor/die_probe; do "
                   "[ -x \"$c\" ] && { echo \"$c\"; break; }; done")
    )
    if not die_probe:
        local = ROOT / "die-usb" / "die_probe"
        if not local.exists():
            local = ROOT.parent / "installer" / "payload" / "die_probe"
        if not local.exists():
            print("ERROR: die_probe not on device and not found in repo "
                  "(sdr/die-usb/die_probe or installer/payload/die_probe).", file=sys.stderr)
            return 1
        subprocess.check_call(["adb", "-t", transport, "push", str(local), "/data/local/tmp/die_probe"])
        s2.run_adb(transport, "chmod 755 /data/local/tmp/die_probe")
        die_probe = "/data/local/tmp/die_probe"
    print(f"[*] die_probe = {die_probe}", flush=True)

    # N3 ships the active images under the za530_lite set; fall back to the base dir.
    mset = _first_path(
        s2.run_adb(transport,
                   f"if [ -f {MD}/za530_lite/ap.img ]; then echo {MD}/za530_lite; else echo {MD}; fi")
    ) or MD
    print(f"[*] modem set = {mset}", flush=True)

    stages = [
        ("modem-pub_key",         f"{MD}/bootarea.img"),
        ("modem-sparrow-scp",     f"{mset}/scp.img"),
        ("modem-sparrow-info",    "/cali/sdr/nvram/share_info.bin"),
        ("modem-sparrow-amt",     "/cali/sdr/nvram/amt.bin"),
        ("modem-sparrow-pwr",     f"{mset}/pwr.bin"),
        ("modem-sparrow-cpnvram", "/cali/sdr/nvram/cp_nvram.bin"),
        ("modem-sparrow-rfnvram", "/cali/sdr/nvram/rf_nvram.bin"),
        ("modem-sparrow-ipc",     f"{mset}/ipc.bin"),
        ("modem-sparrow-dsp",     f"{mset}/dsp.img"),
        ("modem-sparrow-l1c",     f"{mset}/l1c.img"),
        ("modem-sparrow-cp",      f"{mset}/cp.img"),
        ("modem-sparrow-ap",      f"{mset}/ap.img"),
    ]

    outdir = ROOT / "dumps"
    argv = [
        sys.executable, str(ROOT / "sparrow2_lk_dump.py"),
        "--product", "e3t_zv300",
        "--die-probe", die_probe,
        "--bootarea", f"{MD}/bootarea.img",
        "--pre-cmd", "mb 0x6110bcc9 0x57",            # leave ap.img decrypted, don't jump
        "--outdir", str(outdir),
        "--region", f"ap_n3:0x{AP_BASE:x}:0x{AP_SIZE:x}",
    ]
    for part, path in stages:
        argv += ["--stage", f"{part}:{path}"]

    print("[*] running sparrow2_lk_dump.py (brload -> LK -> stage -> hexdump 0x0..0x4e000)...", flush=True)
    rc = subprocess.call(argv)

    out = outdir / "ap_n3.bin"
    if rc == 0 and out.exists() and out.stat().st_size == AP_SIZE:
        print(f"\n[+] Wrote {out} ({out.stat().st_size} B).", flush=True)
        print("[*] Next: verify it is really the N3 AP image, then grep the pool fns:", flush=True)
        print(f"    python3 -I {ROOT/'tools'/'s2img.py'} dis --base 0x0 --start 0xe5e0 --len 0x30 {out}", flush=True)
        print("      ^ MUST be a dev_write shim (cbz r0; cbz r2; ldr [r0,#4]->[r4,#0xc]; bx ip).", flush=True)
        print("    Then run the pool_get/pool_put byte-signature grep in "
              "findings/sdr/n3-usb-pool-addrs.md (section 3).", flush=True)
        return 0
    print(f"\n[!] dump failed or wrong size (rc={rc}); see sdr/dumps/lk_uart_stage.log.", file=sys.stderr, flush=True)
    return rc or 1


if __name__ == "__main__":
    raise SystemExit(main())
