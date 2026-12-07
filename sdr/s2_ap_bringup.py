#!/usr/bin/env python3
"""
s2_ap_bringup.py — Volatile Sparrow2 AP SDR Hook Bringup on DJI Goggles N3 (fw 01.00.0900).

Uses battle-tested sparrow2_lk_dump helpers to:
1. Boot Sparrow2 into LK (2ca3:101e) and sync UART console ']'.
2. Patch volatile LK tbb[ap] byte (0x6110bcc9 = 0x57) so flash:modem-sparrow-ap
   decrypts ap.img to 0x00000400 and returns OKAY without jumping yet.
3. Stage ALL stock N3 images (pub_key, scp, info, amt, pwr, cpnvram, rfnvram,
   ipc, dsp, l1c, cp, ap).
4. Load s2_ap_hook.bin (1.4 KB) into free AP ITCM 0x00051000 and patch 1 word in
   AP's do_system_init table (0x00000890: omc_init -> 0x00051001).
5. Jump to AP via LK console (`chain 0x400`), re-enable sdrs_agent_service so stock
   USB 3.0 2ca3:1020 + 5.8 GHz RFIC + RXDFE0..3 come online cleanly.
6. Verify USB 3.0 SuperSpeed bulk10 SDR channel via `/data/local/tmp/s2_usb3_ctl ping`!

100% volatile RAM only — power-cycle restores 100% stock firmware.
"""
from __future__ import annotations

import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent
sys.path.insert(0, str(ROOT))
import sparrow2_lk_dump as s2  # noqa: E402

HOOK_BIN = ROOT / "s2_ap_hook.bin"
USB3_CTL = ROOT / "s2_usb3_ctl"

STAGES = [
    ("modem-pub_key",         "/vendor/modem_firmware/sparrow2/bootarea.img"),
    ("modem-sparrow-scp",     "/vendor/modem_firmware/sparrow2/scp.img"),
    ("modem-sparrow-info",    "/cali/sdr/nvram/share_info.bin"),
    ("modem-sparrow-amt",     "/cali/sdr/nvram/amt.bin"),
    ("modem-sparrow-pwr",     "/vendor/modem_firmware/sparrow2/pwr.bin"),
    ("modem-sparrow-cpnvram", "/cali/sdr/nvram/cp_nvram.bin"),
    ("modem-sparrow-rfnvram", "/cali/sdr/nvram/rf_nvram.bin"),
    ("modem-sparrow-ipc",     "/vendor/modem_firmware/sparrow2/ipc.bin"),
    ("modem-sparrow-dsp",     "/vendor/modem_firmware/sparrow2/dsp.img"),
    ("modem-sparrow-l1c",     "/vendor/modem_firmware/sparrow2/l1c.img"),
    ("modem-sparrow-cp",      "/vendor/modem_firmware/sparrow2/cp.img"),
    ("modem-sparrow-ap",      "/vendor/modem_firmware/sparrow2/ap.img"),
]


def wait_usb_pid(transport: str, pid: str, timeout: float = 12.0) -> str | None:
    t0 = time.monotonic()
    while time.monotonic() - t0 < timeout:
        out = s2.run_adb(
            transport,
            f"grep -l {pid} /sys/bus/usb/devices/*/idProduct 2>/dev/null || true",
            timeout=5.0,
        )
        if out.strip():
            return out.strip().splitlines()[0]
        time.sleep(0.25)
    return None


def main() -> int:
    if not HOOK_BIN.exists() or not USB3_CTL.exists():
        print("ERROR: Run sdr/build.sh first!", file=sys.stderr)
        return 1

    transport = s2.detect_n3_transport()
    die_probe = "/data/local/tmp/die_probe"
    print(f"[*] Target N3 detected at adb transport {transport}", flush=True)

    subprocess.check_call(["adb", "-t", transport, "push", str(HOOK_BIN), "/data/local/tmp/s2_ap_hook.bin"])
    subprocess.check_call(["adb", "-t", transport, "push", str(USB3_CTL), "/data/local/tmp/s2_usb3_ctl"])
    s2.run_adb(transport, "chmod 755 /data/local/tmp/s2_usb3_ctl", timeout=5.0)

    hook_sz = HOOK_BIN.stat().st_size
    copy_sz = (hook_sz + 0xfff) & ~0xfff
    print(f"[*] s2_ap_hook.bin: {hook_sz} B -> 0x00051000 (copy 0x{copy_sz:x} B)", flush=True)

    console: s2.LkConsole | None = None
    try:
        lk_node = s2.boot_sparrow2_to_lk(
            transport, die_probe, "/vendor/modem_firmware/sparrow2/bootarea.img"
        )
        console = s2.LkConsole(transport)
        time.sleep(0.3)
        console.drain(0.3)
        console.sync_prompt()
        print("[+] LK console ']' synced", flush=True)

        def lk_cmd(cmd: str, wait: float = 0.2) -> str:
            console.send_cmd(cmd)
            time.sleep(wait)
            return console.drain(0.2).decode("latin1", errors="replace").strip()

        # Prevent flash:modem-sparrow-ap from auto-jumping before we install the hook
        lk_cmd("mb 0x6110bcc9 0x57")

        for part, path in STAGES:
            out = s2.run_adb(
                transport,
                f"DIE_PROBE_ALLOW_SEND=1 {die_probe} {lk_node} fbflash {part} {path}",
                timeout=30.0,
            )
            if "OKAY" not in out:
                raise RuntimeError(f"fbflash {part} failed: {out}")
            console.drain(0.15)
        print("[+] All 12 stock Sparrow2 images staged (ap.img decrypted @ 0x400)", flush=True)
        console.sync_prompt()

        # Verify AP do_system_init[omc_init] @ 0x890 is stock 0x00028781
        pre = lk_cmd("dw 0x88c 8")
        print(f"[*] Pre-patch 0x88c: {pre}", flush=True)
        if "00028781" not in pre.lower():
            raise RuntimeError(f"Unexpected word at 0x890 (expected 00028781): {pre}")

        # Download s2_ap_hook.bin into LK fastboot buffer (0x61128000) -> AP ITCM 0x51000
        out = s2.run_adb(
            transport,
            f"DIE_PROBE_ALLOW_SEND=1 {die_probe} {lk_node} fbdownload /data/local/tmp/s2_ap_hook.bin",
            timeout=15.0,
        )
        if "OKAY" not in out:
            raise RuntimeError(f"fbdownload s2_ap_hook.bin failed: {out}")
        console.drain(0.15)
        console.sync_prompt()

        lk_cmd(f"mc 0x61128000 0x51000 0x{copy_sz:x}")
        post_hook = lk_cmd("dw 0x51000 16")
        print(f"[*] Hook @ 0x51000: {post_hook}", flush=True)

        # Patch 1 word in AP do_system_init: omc_init -> odji_omc_hook (0x00051001)
        lk_cmd("mw 0x890 0x00051001")

        # Expand L1C calibrated Band 4 (5.8 GHz) in volatile L1C ITCM from 5725.5..5874.5 MHz
        # to full continuous 5470.5..5969.5 MHz (NF 0x08ec..0x0adf, 500 MHz -> all 48 analog
        # FPV channels incl. Raceband R1-R8 5658..5917 MHz & Boscam E4-E8 5645..5945 MHz).
        pre_l1c = lk_cmd("dw 0x71047e3c 4")
        if "0a8009eb" in pre_l1c.lower():
            lk_cmd("mw 0x71047e30 0x00000000", wait=0.05)  # disable uncal entry[3]
            lk_cmd("mw 0x71047e3c 0x0adf08ec", wait=0.05)  # entry[4]: nf 2284..2783
            lk_cmd("mw 0x71047e40 0x00537924", wait=0.05)  # base_khz = 5470500 (exact match @2539)
            lk_cmd("mw 0x71047e48 0x00000000", wait=0.05)  # disable uncal entry[5]
            lk_cmd("mw 0x7104b054 0x00000888", wait=0.05)  # band[3].start = 0
            lk_cmd("mw 0x7104b058 0x000008ec", wait=0.05)  # band[4].start = 2284, band[5].start = 0
            lk_cmd("mw 0x7104b064 0x00000064", wait=0.05)  # band[3].count = 0
            lk_cmd("mw 0x7104b068 0x000001f4", wait=0.05)  # band[4].count = 500, band[5].count = 0
            print("[+] L1C Band 4 expanded to full 5470.5..5969.5 MHz (NF 0x08ec..0x0adf)", flush=True)
        else:
            print(f"[!] L1C 0x71047e3c mismatch (skipping band expansion): {pre_l1c}", flush=True)

        # Redirect data-partition tbb entries (r5 in {2,3,4,5,6,8,9}) to 0x06 (stock AP boot path
        # at 0x6110bcd4: fastboot_okay + "ghs" + lk_init_level USB teardown + arch_chain_load(0x400))!
        for addr in (0x6110bcca, 0x6110bccb, 0x6110bccc, 0x6110bccd, 0x6110bcce, 0x6110bcd0, 0x6110bcd1):
            lk_cmd(f"mb 0x{addr:08x} 0x06", wait=0.05)

        print("[*] Triggering LK stock AP boot (0x6110bcd4) via fbflash modem-sparrow-dsp...", flush=True)
        out = s2.run_adb(
            transport,
            f"DIE_PROBE_ALLOW_SEND=1 {die_probe} {lk_node} fbflash modem-sparrow-dsp /vendor/modem_firmware/sparrow2/dsp.img",
            timeout=15.0,
        )
        print(f"[*] Trigger fbflash result: {out.strip()}", flush=True)

        # Drain AP boot banner for ~2.5s while USB 3.0 enumerates
        boot_lines = console.drain(2.5).decode("latin1", errors="replace")
        console.close()
        console = None

        print("[*] AP UART boot excerpt:")
        for ln in boot_lines.splitlines():
            if any(k in ln for k in ("ODJI", "usb", "bulk", "omc", "cp", "l1c", "ERR", "FAIL", "init", "boot")):
                print("   ", ln)

        # Check USB 3.0 2ca3:1020 enumeration BEFORE starting sdrs_agent_service
        dev_hit = wait_usb_pid(transport, "1020", 8.0)
        if not dev_hit:
            print("[!] Full AP UART log:\n" + boot_lines)
            raise RuntimeError("Sparrow2 hooked AP did not enumerate 2ca3:1020!")

        dev_dir = str(Path(dev_hit).parent)
        spd = s2.run_adb(transport, f"cat {dev_dir}/speed 2>/dev/null || true", timeout=5.0).strip()
        print(f"[+] Hooked AP enumerated 2ca3:1020 at {dev_dir} (speed={spd} Mbps)!", flush=True)

        # First ping BEFORE sdrs_agent_service (to prove hook works standalone too!)
        time.sleep(0.5)
        p0 = subprocess.run(["adb", "-t", transport, "shell", "/data/local/tmp/s2_usb3_ctl ping"],
                            text=True, capture_output=True)
        print(f"[*] Pre-sdrs_agent ping (rc={p0.returncode}): {(p0.stdout + p0.stderr).strip()}", flush=True)

        # Now start sdrs_agent_service so stock CP/L1C/RFIC/RXDFE handshake runs!
        print("[*] Starting dji.sdrs_agent_service=1 (stock 5.8 GHz RFIC/RXDFE bringup)...", flush=True)
        s2.run_adb(transport, "setprop dji.sdrs_agent_service 1", timeout=5.0)
        time.sleep(3.5)

        # Verify 2ca3:1020 is STILL our hooked AP (if sdrs_agent didn't reset Sparrow2)
        for attempt in range(5):
            p = subprocess.run(["adb", "-t", transport, "shell", "/data/local/tmp/s2_usb3_ctl ping"],
                               text=True, capture_output=True)
            if p.returncode == 0:
                print(f"[+++] POST-SDRS_AGENT USB 3.0 PING OK: {p.stdout.strip()}", flush=True)
                return 0
            print(f"    retry {attempt+1}: {(p.stdout + p.stderr).strip()}", flush=True)
            time.sleep(0.6)
        return 1
    except Exception as e:
        print(f"[!] ERROR: {e}", file=sys.stderr)
        if console is not None:
            console.close()
        s2.run_adb(transport, "setprop dji.sdrs_agent_service 1", timeout=5.0)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
