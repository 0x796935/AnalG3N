#!/usr/bin/env python3
"""Read-only Sparrow2 RAM dumper via Little Kernel UART console (/dev/ttyS1).

Targets DJI Goggles N3 (e3t_zv300) and Goggles 3 (e3t_zv902). Always restores
`setprop dji.sdrs_agent_service 1` on exit (try/finally) so Sparrow2 returns
to stock 2ca3:1020 ("C5").

Usage:
  python3 tools/sparrow2_lk_dump.py --outdir artifacts/sparrow2-plaintext \\
      --region lk_bllk:0x61100000:0x15430 \\
      --region lk_blfa:0x00057000:0x80

Optional fastboot staging (stock images from /vendor/modem_firmware/sparrow2
or /cali/sdr/nvram) before dumping:
  --stage modem-pub_key:/vendor/modem_firmware/sparrow2/bootarea.img \\
  --stage modem-sparrow-scp:/vendor/modem_firmware/sparrow2/scp.img
"""
from __future__ import annotations

import argparse
import os
import queue
import re
import struct
import subprocess
import sys
import threading
import time
from pathlib import Path

LINE_RE = re.compile(
    r"^0x([0-9a-fA-F]{8}):\s+([0-9a-fA-F]{8})(?:\s+([0-9a-fA-F]{8}))?"
    r"(?:\s+([0-9a-fA-F]{8}))?(?:\s+([0-9a-fA-F]{8}))?\s+\|"
)


def adb_cmd(transport: str | None, *args: str) -> list[str]:
    cmd = ["adb"]
    if transport:
        cmd += ["-t", transport]
    cmd += list(args)
    return cmd


def run_adb(transport: str | None, shell_cmd: str, timeout: float = 15.0) -> str:
    p = subprocess.run(
        adb_cmd(transport, "shell", shell_cmd),
        capture_output=True,
        text=True,
        timeout=timeout,
    )
    return (p.stdout or "") + (p.stderr or "")


SUPPORTED_PRODUCTS = ("e3t_zv300", "e3t_zv902")


def detect_goggles_transport(product_filter: str | None = None) -> tuple[str, str]:
    out = subprocess.check_output(["adb", "devices", "-l"], text=True)
    targets = (product_filter,) if product_filter else SUPPORTED_PRODUCTS
    for line in out.splitlines():
        if "device " not in line:
            continue
        for prod in targets:
            if f"product:{prod}" in line:
                m = re.search(r"transport_id:(\d+)", line)
                if m:
                    return m.group(1), prod
    wanted = product_filter or " / ".join(SUPPORTED_PRODUCTS)
    raise RuntimeError(f"No DJI Goggles ({wanted}) found via adb devices -l")


def detect_n3_transport() -> str:
    """Backward-compatible wrapper returning transport_id for N3 or Goggles 3."""
    return detect_goggles_transport()[0]


def find_usb_devnode(transport: str, vid: str, pid: str, timeout: float = 8.0) -> str:
    deadline = time.monotonic() + timeout
    script = (
        f"for d in /sys/bus/usb/devices/*; do "
        f"[ -f \"$d/idVendor\" ] || continue; "
        f"v=$(cat \"$d/idVendor\" 2>/dev/null); "
        f"p=$(cat \"$d/idProduct\" 2>/dev/null); "
        f"if [ \"$v\" = \"{vid}\" ] && [ \"$p\" = \"{pid}\" ]; then "
        f"b=$(cat \"$d/busnum\"); a=$(cat \"$d/devnum\"); "
        f"printf '/dev/bus/usb/%03d/%03d\\n' \"$b\" \"$a\"; exit 0; "
        f"fi; done"
    )
    while time.monotonic() < deadline:
        res = run_adb(transport, script).strip()
        if res.startswith("/dev/bus/usb/"):
            return res.splitlines()[0].strip()
        time.sleep(0.25)
    raise RuntimeError(f"USB device {vid}:{pid} did not enumerate within {timeout}s")


def boot_sparrow2_to_lk(transport: str, die_probe: str, bootarea: str) -> str:
    print("[*] Stopping dji_sdrs_agent and pulsing gpio0 reset...", flush=True)
    run_adb(transport, "setprop dji.sdrs_agent_service 0")
    time.sleep(0.6)
    # Pulse gpio0 reset (same sequence verified in analysis/n3-sparrow2-lk-uart-console-2026-12-06.md)
    run_adb(
        transport,
        "echo 0 > /sys/class/gpio/gpio0/value 2>/dev/null || "
        "(echo 0 > /sys/class/gpio/export 2>/dev/null; echo out > /sys/class/gpio/gpio0/direction; echo 0 > /sys/class/gpio/gpio0/value); "
        "usleep 20000; echo 1 > /sys/class/gpio/gpio0/value",
    )
    br_node = find_usb_devnode(transport, "2ca3", "0040", timeout=8.0)
    print(f"[*] BootROM 2ca3:0040 at {br_node}; running brload...", flush=True)
    out = run_adb(
        transport,
        f"DIE_PROBE_ALLOW_SEND=1 {die_probe} {br_node} brload {bootarea}",
        timeout=20.0,
    )
    print(out.strip(), flush=True)
    if "brload OK" not in out:
        raise RuntimeError(f"brload failed:\n{out}")
    lk_node = find_usb_devnode(transport, "18d1", "d00d", timeout=8.0)
    print(f"[*] Sparrow2 LK fastboot 18d1:d00d at {lk_node}", flush=True)
    return lk_node


def restore_stock(transport: str) -> None:
    print("[*] Restoring stock dji.sdrs_agent_service=1 ...", flush=True)
    try:
        run_adb(transport, "setprop dji.sdrs_agent_service 1", timeout=10.0)
        node = find_usb_devnode(transport, "2ca3", "1020", timeout=12.0)
        print(f"[+] Stock Sparrow2 2ca3:1020 restored at {node}", flush=True)
    except Exception as e:
        print(f"[!] Warning during restore check: {e}", file=sys.stderr, flush=True)


class LkConsole:
    def __init__(self, transport: str):
        self.transport = transport
        bridge = (
            "stty -F /dev/ttyS1 921600 raw -echo -iuclc; "
            "cat /dev/ttyS1 & PID=$!; "
            "trap 'kill $PID 2>/dev/null' EXIT; "
            "while IFS= read -r line; do "
            "  printf '%s\\r' \"$line\" > /dev/ttyS1; "
            "done"
        )
        self.proc = subprocess.Popen(
            adb_cmd(transport, "shell", bridge),
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            bufsize=0,
        )
        self.fd = self.proc.stdout.fileno()
        self.buf = b""
        self._rx_q: queue.Queue[bytes] = queue.Queue()
        self._reader_thread = threading.Thread(
            target=self._reader_loop, name="lk-uart-reader", daemon=True
        )
        self._reader_thread.start()

    def _reader_loop(self) -> None:
        try:
            while True:
                chunk = os.read(self.fd, 32768)
                if not chunk:
                    self._rx_q.put(b"")
                    break
                self._rx_q.put(chunk)
        except OSError:
            self._rx_q.put(b"")

    def close(self) -> None:
        try:
            if self.proc.stdin:
                self.proc.stdin.close()
        except Exception:
            pass
        try:
            self.proc.terminate()
            self.proc.wait(timeout=3)
        except Exception:
            try:
                self.proc.kill()
            except Exception:
                pass

    def drain(self, wait: float = 0.2) -> bytes:
        out = bytearray()
        deadline = time.monotonic() + wait
        while True:
            rem = deadline - time.monotonic()
            if rem <= 0:
                break
            try:
                chunk = self._rx_q.get(timeout=min(0.05, rem))
            except queue.Empty:
                continue
            if not chunk:
                break
            out.extend(chunk)
        return bytes(out)

    def send_cmd(self, cmd: str) -> None:
        assert self.proc.stdin is not None
        self.proc.stdin.write((cmd + "\n").encode("ascii"))
        self.proc.stdin.flush()

    def sync_prompt(self) -> None:
        for _ in range(5):
            self.drain(0.15)
            self.send_cmd("")
            got = self.drain(0.35)
            if b"]" in got:
                return
        raise RuntimeError("Did not receive LK ']' prompt on /dev/ttyS1")

    def dump_chunk(self, addr: int, size: int, timeout: float = 4.0) -> bytes | None:
        # Align read length up to 4 bytes (hexdump outputs 32-bit words, 16B/line)
        read_len = (size + 3) & ~3
        expected_lines = (read_len + 15) // 16
        self.send_cmd(f"hexdump 0x{addr:x} {read_len}")

        raw = bytearray()
        deadline = time.monotonic() + timeout
        idle_deadline = deadline
        while time.monotonic() < deadline:
            rem = min(0.15, max(0.01, idle_deadline - time.monotonic()))
            try:
                chunk = self._rx_q.get(timeout=rem)
            except queue.Empty:
                if b"] " in raw[-32:] or time.monotonic() >= idle_deadline:
                    break
                continue
            if not chunk:
                break
            raw.extend(chunk)
            if b"] " in raw[-32:] and raw.count(b"\n") >= expected_lines:
                break
            idle_deadline = time.monotonic() + 0.15

        text = raw.decode("latin1", errors="replace")
        rows: dict[int, bytes] = {}
        for line in text.splitlines():
            m = LINE_RE.match(line.strip())
            if not m:
                continue
            row_addr = int(m.group(1), 16)
            words = [g for g in m.groups()[1:] if g is not None]
            row_bytes = b"".join(struct.pack("<I", int(w, 16)) for w in words)
            rows[row_addr] = row_bytes

        out = bytearray()
        cur = addr
        end = addr + read_len
        while cur < end:
            want = min(16, end - cur)
            b = rows.get(cur)
            if b is None or len(b) < want:
                return None
            out.extend(b[:want])
            cur += want
        return bytes(out[:size])

    def dump_region(self, addr: int, size: int, chunk_size: int = 4096) -> bytes:
        result = bytearray()
        off = 0
        t0 = time.monotonic()
        while off < size:
            cur_len = min(chunk_size, size - off)
            cur_addr = addr + off
            data = None
            for attempt in range(4):
                try_chunk = cur_len if attempt < 2 else min(512, cur_len)
                if try_chunk == cur_len:
                    data = self.dump_chunk(cur_addr, cur_len)
                else:
                    # Sub-chunk retry
                    sub = bytearray()
                    ok = True
                    for s in range(0, cur_len, try_chunk):
                        piece = self.dump_chunk(cur_addr + s, min(try_chunk, cur_len - s))
                        if piece is None:
                            ok = False
                            break
                        sub.extend(piece)
                    data = bytes(sub) if ok else None
                if data is not None:
                    break
                self.drain(0.25)
                self.send_cmd("")
                self.drain(0.2)
            if data is None:
                raise RuntimeError(f"Failed to dump 0x{cur_addr:08x}+{cur_len} after 4 retries")
            result.extend(data)
            off += cur_len
            pct = (off * 100) // size
            elapsed = time.monotonic() - t0
            rate = off / elapsed if elapsed > 0 else 0
            print(
                f"\r    0x{addr:08x}: {off}/{size} B ({pct:3d}%) [{rate/1024:.1f} KB/s]",
                end="",
                flush=True,
            )
        print("", flush=True)
        return bytes(result)


def parse_region(spec: str) -> tuple[str, int, int]:
    parts = spec.split(":")
    if len(parts) != 3:
        raise argparse.ArgumentTypeError(f"Expected name:addr:size, got {spec}")
    return parts[0], int(parts[1], 0), int(parts[2], 0)


def main() -> int:
    ap = argparse.ArgumentParser(description="Read-only Sparrow2 LK UART RAM dumper")
    ap.add_argument("--outdir", required=True, help="Output directory for .bin files")
    ap.add_argument("--region", action="append", default=[], help="name:addr:size (hex/dec)")
    ap.add_argument("--stage", action="append", default=[], help="gpt_partition:device_path via die_probe fbflash")
    ap.add_argument("--pre-cmd", action="append", default=[], help="LK console command(s) sent before staging")
    ap.add_argument("--chunk-size", type=int, default=4096, help="Bytes per hexdump command (default 4096)")
    ap.add_argument("--die-probe", default="/data/local/tmp/die_probe")
    ap.add_argument("--bootarea", default="/vendor/modem_firmware/sparrow2/bootarea.img")
    ap.add_argument("--no-restore", action="store_true", help="Do not restore stock service on exit")
    ap.add_argument("--product", choices=SUPPORTED_PRODUCTS, default=None,
                    help="target a specific goggles product — REQUIRED when both "
                         "an N3 and a Goggles 3 are on adb at the same time "
                         "(default: first supported product found, N3 first)")
    args = ap.parse_args()

    regions = [parse_region(r) for r in args.region]
    if not regions:
        print("No --region specified", file=sys.stderr)
        return 1

    outdir = Path(args.outdir)
    outdir.mkdir(parents=True, exist_ok=True)
    transport, product = detect_goggles_transport(args.product)
    label = "Goggles N3" if product == "e3t_zv300" else "Goggles 3"
    print(f"[*] Detected {label} ({product}) at adb transport {transport}", flush=True)

    console: LkConsole | None = None
    uart_log = bytearray()
    try:
        lk_node = boot_sparrow2_to_lk(transport, args.die_probe, args.bootarea)
        console = LkConsole(transport)
        time.sleep(0.3)
        uart_log.extend(console.drain(0.3))
        console.sync_prompt()
        print("[+] LK console ']' synced!", flush=True)

        for pcmd in args.pre_cmd:
            print(f"[*] LK pre-cmd: {pcmd}", flush=True)
            console.send_cmd(pcmd)
            got = console.drain(0.3)
            if got:
                print("  [uart]", got.decode("latin1", errors="replace").strip(), flush=True)
            console.sync_prompt()

        if args.stage:
            for item in args.stage:
                part, devpath = item.split(":", 1)
                print(f"[*] Fastboot staging {part} <= {devpath} ...", flush=True)
                out = run_adb(
                    transport,
                    f"DIE_PROBE_ALLOW_SEND=1 {args.die_probe} {lk_node} fbflash {part} {devpath}",
                    timeout=30.0,
                )
                print(out.strip(), flush=True)
                time.sleep(0.3)
                log_chunk = console.drain(0.5)
                uart_log.extend(log_chunk)
                if log_chunk:
                    print("  [uart]", log_chunk.decode("latin1", errors="replace").strip(), flush=True)
                if "OKAY" not in out:
                    raise RuntimeError(f"fbflash {part} failed:\n{out}")
                console.sync_prompt()

        for name, addr, size in regions:
            print(f"[*] Dumping {name}: 0x{addr:08x} ({size} bytes) ...", flush=True)
            data = console.dump_region(addr, size, chunk_size=args.chunk_size)
            dst = outdir / f"{name}.bin"
            dst.write_bytes(data)
            print(f"[+] Wrote {dst} ({len(data)} bytes)", flush=True)

        if uart_log:
            (outdir / "lk_uart_stage.log").write_bytes(bytes(uart_log))
    finally:
        if console is not None:
            console.close()
        if not args.no_restore:
            restore_stock(transport)

    return 0


if __name__ == "__main__":
    sys.exit(main())
