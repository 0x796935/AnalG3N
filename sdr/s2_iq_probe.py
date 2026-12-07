#!/usr/bin/env python3
"""Live Sparrow2 5.8 GHz RX I/Q capture test on DJI Goggles N3.

Uses exact hardware dump-mux register values decoded from l1c_seg1.bin (0x73052ee0):
  mode 1: 0x5002000c = 0x00000cff, 0x50020010 = 0x03f30c00
  mode 2: 0x5002000c = 0x000000ff, 0x50020010 = 0x00300000

Tests capture first with L1C-only, then (if RXDFE strobe requires active RX scan)
with stock CP in idle goggles passive DL scan (no paired aircraft, receive-only).
Always restores stock `dji.sdrs_agent_service=1` on exit.
"""
from __future__ import annotations

import struct
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import sparrow2_lk_dump as s2  # noqa: E402


def fb_raw(t: str, dp: str, node: str, cmd: str) -> str:
    return s2.run_adb(t, f"DIE_PROBE_ALLOW_SEND=1 {dp} {node} fbraw '{cmd}'", timeout=15.0).strip()


def fb_upload(t: str, dp: str, node: str, cmd: str, dev_out: str) -> tuple[str, float]:
    t0 = time.monotonic()
    out = s2.run_adb(t, f"DIE_PROBE_ALLOW_SEND=1 {dp} {node} fbupload '{cmd}' {dev_out}", timeout=30.0).strip()
    return out, time.monotonic() - t0


def try_captures(t: str, dp: str, node: str, outdir: Path, tag: str) -> bool:
    got_any = False
    # Exact values from l1c_seg1 0x73052ee0 / 0x73052f02 + 0x7301e432 (cfg=0x00130101 / 0x00103100)
    combos = [
        ("m1_130101", 0x00000cff, 0x03f30c00, 0x00130101),
        ("m2_130101", 0x000000ff, 0x00300000, 0x00130101),
        ("m1_103100", 0x00000cff, 0x03f30c00, 0x00103100),
        ("m1_100101", 0x00000cff, 0x03f30c00, 0x00100101),
        ("m1_110101", 0x00000cff, 0x03f30c00, 0x00110101),
        ("m1_120101", 0x00000cff, 0x03f30c00, 0x00120101),
        ("m1_133101", 0x00000cff, 0x03f30c00, 0x00133101),
        ("m1_100001", 0x00000cff, 0x03f30c00, 0x00100001),
    ]
    for label, m0, m1, cfg in combos:
        fb_raw(t, dp, node, "odji:w32 731d8000 deadbeef")
        fb_raw(t, dp, node, "odji:w32 731d8004 cafebabe")
        fb_raw(t, dp, node, f"odji:w32 5002000c {m0:08x}")
        fb_raw(t, dp, node, f"odji:w32 50020010 {m1:08x}")
        st = fb_raw(t, dp, node, f"odji:iq 50020000 731d8000 00040000 {cfg:08x}").splitlines()[-1]
        w0 = fb_raw(t, dp, node, "odji:r32 731d8000").splitlines()[-1]
        w1 = fb_raw(t, dp, node, "odji:r32 731d8004").splitlines()[-1]
        w2 = fb_raw(t, dp, node, "odji:r32 731d8008").splitlines()[-1]
        w3 = fb_raw(t, dp, node, "odji:r32 731d800c").splitlines()[-1]
        print(f"  [{tag}/{label:10s}] st={st} -> [0..3]={w0} {w1} {w2} {w3}", flush=True)
        if "deadbeef" not in w0.lower():
            got_any = True
            dev_f = f"/data/local/tmp/iq_{tag}_{label}.bin"
            out_u, dt = fb_upload(t, dp, node, "odji:rd 731d8000 00040000", dev_f)
            dst = outdir / f"iq_{tag}_{label}.bin"
            subprocess.run(s2.adb_cmd(t, "pull", dev_f, str(dst)), check=True, stdout=subprocess.DEVNULL)
            print(f"    [+] LIVE I/Q CAPTURED! 262144 B in {dt*1000:.1f} ms ({262144/dt/1024:.0f} KB/s) -> {dst}", flush=True)
            # Also capture a 1 MiB chunk on the first hit to benchmark sustained streaming!
            if label == combos[0][0] or True:
                fb_raw(t, dp, node, f"odji:iq 50020000 731d8000 00100000 {cfg:08x}")
                dev_1m = f"/data/local/tmp/iq_{tag}_{label}_1m.bin"
                out_1m, dt1m = fb_upload(t, dp, node, "odji:rd 731d8000 00100000", dev_1m)
                dst1m = outdir / f"iq_{tag}_{label}_1m.bin"
                subprocess.run(s2.adb_cmd(t, "pull", dev_1m, str(dst1m)), check=True, stdout=subprocess.DEVNULL)
                print(f"    [+] 1 MiB CAPTURE! 1048576 B in {dt1m*1000:.1f} ms ({1048576/dt1m/1024/1024:.2f} MB/s) -> {dst1m}", flush=True)
            break
    return got_any


def main() -> int:
    t = s2.detect_n3_transport()
    dp = "/data/local/tmp/die_probe"
    outdir = Path("artifacts/sparrow2-sdr-live")
    outdir.mkdir(parents=True, exist_ok=True)

    console: s2.LkConsole | None = None
    try:
        node = s2.boot_sparrow2_to_lk(t, dp, "/vendor/modem_firmware/sparrow2/bootarea.img")
        console = s2.LkConsole(t)
        time.sleep(0.3)
        console.drain(0.3)
        console.sync_prompt()

        stages = [
            ("modem-pub_key", "/vendor/modem_firmware/sparrow2/bootarea.img"),
            ("modem-sparrow-scp", "/vendor/modem_firmware/sparrow2/scp.img"),
            ("modem-sparrow-info", "/cali/sdr/nvram/share_info.bin"),
            ("modem-sparrow-amt", "/cali/sdr/nvram/amt.bin"),
            ("modem-sparrow-pwr", "/vendor/modem_firmware/sparrow2/pwr.bin"),
            ("modem-sparrow-cpnvram", "/cali/sdr/nvram/cp_nvram.bin"),
            ("modem-sparrow-rfnvram", "/cali/sdr/nvram/rf_nvram.bin"),
            ("modem-sparrow-ipc", "/vendor/modem_firmware/sparrow2/ipc.bin"),
            ("modem-sparrow-dsp", "/vendor/modem_firmware/sparrow2/dsp.img"),
            ("modem-sparrow-l1c", "/vendor/modem_firmware/sparrow2/l1c.img"),
        ]
        for part, path in stages:
            out = s2.run_adb(t, f"DIE_PROBE_ALLOW_SEND=1 {dp} {node} fbflash {part} {path}", timeout=30.0)
            if "OKAY" not in out:
                raise RuntimeError(f"fbflash {part} failed: {out}")
            console.drain(0.15)
        time.sleep(0.5)

        out = s2.run_adb(t, f"DIE_PROBE_ALLOW_SEND=1 {dp} {node} fbdownload /data/local/tmp/s2_sdr_agent.bin", timeout=15.0)
        if "OKAY" not in out:
            raise RuntimeError(out)
        console.drain(0.15)
        console.sync_prompt()
        console.send_cmd("mc 0x61128000 0x10000 0x1000")
        time.sleep(0.1)
        console.drain(0.2)
        console.send_cmd("chain 0x10000")
        time.sleep(0.3)
        print(console.drain(0.3).decode("latin1", errors="replace").strip(), flush=True)

        print("[*] Phase 1: Testing 0x50020000 I/Q DMA with L1C-only ...", flush=True)
        ok = try_captures(t, dp, node, outdir, "l1c")

        if not ok:
            print("\n[*] Phase 2: Staging stock CP (goggles idle passive DL scan) so RFIC+RXDFE activate ...", flush=True)
            out = s2.run_adb(
                t,
                f"DIE_PROBE_ALLOW_SEND=1 {dp} {node} fbflash modem-sparrow-cp /vendor/modem_firmware/sparrow2/cp.img",
                timeout=30.0,
            )
            print("  fbflash cp:", out.strip(), flush=True)
            time.sleep(0.8)  # Let CP kick off passive DL sync scan on L1C!
            # Check live RXDFE & RF registers now that CP is scanning!
            for lbl, reg in [("RXDFE_CH0_50", "52081050"), ("RF_AFE_A010", "5211a010"), ("DFE_0c", "5002000c"), ("DFE_24", "50020024")]:
                print(f"  {lbl}: {fb_raw(t, dp, node, f'odji:r32 {reg}').splitlines()[-1]}", flush=True)
            try_captures(t, dp, node, outdir, "cp_scan")

    finally:
        if console is not None:
            console.close()
        s2.restore_stock(t)
    return 0


if __name__ == "__main__":
    sys.exit(main())
