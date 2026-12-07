#!/usr/bin/env python3
"""Live bare-metal Sparrow2 SDR agent bringup & hardware probe on DJI Goggles N3.

Boots Sparrow2 to LK, stages stock scp + nvram + dsp + l1c (receive-only, no cp/ap),
loads s2_sdr_agent.bin into volatile AP ITCM (0x00010000), chains into it,
verifies USB bulk `odji:` commands + high-speed readback, probes live L1C DTCM
and RXDFE/RFC registers, and ALWAYS restores stock `dji.sdrs_agent_service=1`.
"""
from __future__ import annotations

import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import sparrow2_lk_dump as s2  # noqa: E402


def fb_raw(transport: str, die_probe: str, lk_node: str, cmd: str) -> str:
    out = s2.run_adb(
        transport,
        f"DIE_PROBE_ALLOW_SEND=1 {die_probe} {lk_node} fbraw '{cmd}'",
        timeout=15.0,
    )
    return out.strip()


def fb_upload(transport: str, die_probe: str, lk_node: str, cmd: str, dev_out: str) -> tuple[str, float]:
    t0 = time.monotonic()
    out = s2.run_adb(
        transport,
        f"DIE_PROBE_ALLOW_SEND=1 {die_probe} {lk_node} fbupload '{cmd}' {dev_out}",
        timeout=30.0,
    )
    return out.strip(), time.monotonic() - t0


def main() -> int:
    transport = s2.detect_n3_transport()
    die_probe = "/data/local/tmp/die_probe"
    agent_dev = "/data/local/tmp/s2_sdr_agent.bin"
    outdir = Path("artifacts/sparrow2-sdr-live")
    outdir.mkdir(parents=True, exist_ok=True)
    print(f"[*] N3 detected at adb transport {transport}", flush=True)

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

        # Stage stock scp + nvram + dsp + l1c (strictly receive-only: no cp, no ap)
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
            out = s2.run_adb(
                transport,
                f"DIE_PROBE_ALLOW_SEND=1 {die_probe} {lk_node} fbflash {part} {path}",
                timeout=30.0,
            )
            if "OKAY" not in out:
                raise RuntimeError(f"fbflash {part} failed: {out}")
            console.drain(0.2)
        print("[+] Stock scp + nvram + dsp + l1c staged (receive-only)", flush=True)
        time.sleep(0.5)  # Give SCP + L1C time to finish init

        # Download bare-metal Cortex-M7 SDR agent into fastboot buffer (0x61128050)
        out = s2.run_adb(
            transport,
            f"DIE_PROBE_ALLOW_SEND=1 {die_probe} {lk_node} fbdownload {agent_dev}",
            timeout=15.0,
        )
        print(out.strip(), flush=True)
        if "OKAY" not in out:
            raise RuntimeError(f"fbdownload agent failed: {out}")
        console.drain(0.2)
        console.sync_prompt()

        # Copy to AP ITCM 0x00010000 and chain-load!
        # Note: LK fastboot download buffer base is 0x61128000 (confirmed in lk_bllk @ 0x61101200)
        print("[*] Copying agent 0x61128000 -> 0x10000 and verifying vectors ...", flush=True)
        console.send_cmd("mc 0x61128000 0x10000 0x1000")
        time.sleep(0.15)
        console.drain(0.2)
        console.send_cmd("dw 0x10000 16")
        time.sleep(0.15)
        vec_chk = console.drain(0.25).decode("latin1", errors="replace").strip()
        print("  [uart dw 0x10000]\n" + vec_chk, flush=True)
        if "00020000" not in vec_chk.lower():
            raise RuntimeError(f"Vector header mismatch at 0x10000:\n{vec_chk}")

        console.send_cmd("chain 0x10000")
        time.sleep(0.4)
        banner = console.drain(0.5).decode("latin1", errors="replace").strip()
        print("  [uart chain]\n" + banner, flush=True)

        # Test USB fastboot `odji:` commands!
        print("\n[*] Testing USB `odji:ping` ...", flush=True)
        print(" ", fb_raw(transport, die_probe, lk_node, "odji:ping"), flush=True)

        # Probe live L1C DTCM pointers & hardware registers!
        probes = [
            ("L1C_DFE_DUMP_BASE_PTR (0x71201ddc)", "71201ddc"),
            ("L1C_DUMP_CFG_0 (0x712078b4)", "712078b4"),
            ("L1C_DUMP_CFG_1 (0x712078b8)", "712078b8"),
            ("L1C_DUMP_CFG_2 (0x712078bc)", "712078bc"),
            ("L1C_DUMP_CFG_3 (0x712078c0)", "712078c0"),
            ("CRG_DSP_PLL (0x40004020)", "40004020"),
            ("RFC_GLOBAL_0 (0x5200c000)", "5200c000"),
            ("RXDFE_GLB_0 (0x52080000)", "52080000"),
            ("RXDFE_CH0_50 (0x52081050)", "52081050"),
            ("RF_AFE_A010 (0x5211a010)", "5211a010"),
        ]
        dfe_base = None
        print("\n[*] Probing live Sparrow2 L1C DTCM & RF/DFE registers over USB:", flush=True)
        for label, addr in probes:
            res = fb_raw(transport, die_probe, lk_node, f"odji:r32 {addr}")
            print(f"  {label:38s} -> {res.splitlines()[-1] if res else 'ERR'}", flush=True)
            if addr == "71201ddc" and "OKAY" in res:
                dfe_base = res.split("OKAY")[-1].strip()[:8]

        if dfe_base and dfe_base != "00000000":
            print(f"\n[+] DISCOVERED LIVE RXDFE I/Q DUMP ENGINE BASE = 0x{dfe_base}!", flush=True)
            base_int = int(dfe_base, 16)
            for off in (0x00, 0x0c, 0x10, 0x24, 0x28, 0x2c, 0x30, 0x5c):
                res = fb_raw(transport, die_probe, lk_node, f"odji:r32 {base_int+off:08x}")
                print(f"  DFE[+0x{off:02x}] (0x{base_int+off:08x}) -> {res.splitlines()[-1] if res else 'ERR'}", flush=True)

        # Benchmark high-speed USB bulk readback: dump 64 KB of L1C DTCM + 87 KB of LK!
        print("\n[*] Benchmarking high-speed USB bulk readback (odji:rd) ...", flush=True)
        out_lk, dt_lk = fb_upload(transport, die_probe, lk_node, "odji:rd 61100000 15430", "/data/local/tmp/lk_usb.bin")
        print(f"  LK 87088 B in {dt_lk*1000:.1f} ms ({87088/dt_lk/1024:.1f} KB/s): {out_lk.splitlines()[-1]}", flush=True)

        out_dtcm, dt_dtcm = fb_upload(transport, die_probe, lk_node, "odji:rd 71200000 10000", "/data/local/tmp/l1c_dtcm.bin")
        print(f"  L1C DTCM 65536 B in {dt_dtcm*1000:.1f} ms ({65536/dt_dtcm/1024:.1f} KB/s): {out_dtcm.splitlines()[-1]}", flush=True)

        # Pull L1C DTCM to host for offline inspection
        import subprocess
        subprocess.run(s2.adb_cmd(transport, "pull", "/data/local/tmp/l1c_dtcm.bin", str(outdir / "l1c_dtcm.bin")), check=True)
        subprocess.run(s2.adb_cmd(transport, "pull", "/data/local/tmp/lk_usb.bin", str(outdir / "lk_usb.bin")), check=True)

    finally:
        if console is not None:
            console.close()
        s2.restore_stock(transport)

    return 0


if __name__ == "__main__":
    sys.exit(main())
