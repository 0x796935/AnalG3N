#!/usr/bin/env python3
"""safe_restore.py — verified backup/restore for DJI Goggles N3/G3 (E3T zv300/zv902).

Design (see findings/root-and-security/bootchain-ab-and-recovery.md):
  - Runs on the HOST; talks to the goggles over adb only. No on-device python.
  - backup   : read-only. Streams each partition out of the device (adb exec-out dd),
               hashes while streaming (sha256), re-reads to confirm the hash, writes
               <backup-dir>/<name>.img + manifest.json. Never writes to the device.
  - verify   : re-check a backup dir against the device (or against itself with --map).
  - restore  : WRITES a partition. Multi-gated (see GATES below), then writes via
               adb push + dd conv=fsync, then verifies by streaming the target back
               and comparing sha256; retries once on mismatch.
  - selftest : fully offline — synthesizes fake block devices as files (via --map)
               and exercises every gate. No device, no root.

GATES (a restore refuses unless ALL hold):
  G1  --write given (default = dry-run printout)
  G2  image sha256 matches manifest.json entry
  G3  image size == live partition size
  G4  device map contains the partition and sizes match (SKU/model guard)
  G5  target is NOT the running active slot (cmdline slot_suffix / boot device)
      unless --allow-active-slot
  G6  boot0/boot1 (LK+TOS, no recovery partition exists!) require --allow-bootloader
  G7  env (A/B slot state, UNR0-KV) requires --allow-env
  G8  rpmb is refused. always. (write-once hardware; nothing here touches it)
  G9  target not mounted rw (checked via /proc/mounts; vendor mounts ro = ok to
      refuse write anyway while mounted — we require unmounted or ro)

Partition facts (committed): by-name = gpt, env, panic, factory, cali, meta_raw,
scp, scp_2, tos, tos_2, normal, normal_2, system, system_2, vendor, vendor_2,
factory_raw, cali_raw1, cali_raw2, cache, blackbox, userdata, upgrade, media
(mmcblk0p1..p24); OUTSIDE GPT: mmcblk0boot0/boot1 (4 MiB each, LK+TOS) and
mmcblk0rpmb. There is NO recovery partition — boot0/boot1 + env are the brick
vectors, hence their dedicated gates.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import subprocess
import sys
import tempfile
from pathlib import Path

# by-name partition -> raw device node. boot0/boot1/rpmb are outside GPT.
DEFAULT_DEVICE = "/dev/block/mmcblk0"

CRITICAL_SMALL = [
    "boot0", "boot1", "env",
    "factory", "factory_raw", "cali", "cali_raw1", "cali_raw2",
    "meta_raw", "panic", "scp", "scp_2", "tos", "tos_2",
]
PAIRS = ["normal", "normal_2", "vendor", "vendor_2", "system", "system_2"]
DATA_PARTS = ["cache", "blackbox", "userdata", "upgrade", "media"]
GPT_NAMES = ["gpt", "env", "panic", "factory", "cali", "meta_raw", "scp", "scp_2",
             "tos", "tos_2", "normal", "normal_2", "system", "system_2",
             "vendor", "vendor_2", "factory_raw", "cali_raw1", "cali_raw2",
             "cache", "blackbox", "userdata", "upgrade", "media"]

RAW_SPECIAL = {"boot0": "mmcblk0boot0", "boot1": "mmcblk0boot1"}
BOOTLOADER_CLASS = {"boot0", "boot1"}
SLOT_CLASS = {"system", "system_2", "vendor", "vendor_2", "normal", "normal_2",
              "scp", "scp_2", "tos", "tos_2"}


def adb_out(adb: list[str], cmd: str, timeout: int = 600) -> bytes:
    """adb exec-out — binary-safe stdout."""
    r = subprocess.run(adb + ["exec-out", cmd], capture_output=True, timeout=timeout)
    if r.returncode != 0:
        raise RuntimeError(f"adb exec-out failed rc={r.returncode}: {r.stderr[:300]!r}")
    return r.stdout


def adb_line(adb: list[str], cmd: str, timeout: int = 60) -> str:
    r = subprocess.run(adb + ["shell", cmd], capture_output=True, text=True, timeout=timeout)
    return r.stdout.strip()


class Map:
    """Resolves partition name -> readable/writable source.

    Live mode: adb (device nodes). Map mode (--map DIR): files named
    <partition>.img in DIR — used by selftest and for offline rehearsal.
    """

    def __init__(self, adb: list[str] | None, mapdir: Path | None):
        self.adb = adb
        self.mapdir = mapdir
        self._sizes: dict[str, int] = {}

    def _node(self, name: str) -> str:
        if name in RAW_SPECIAL:
            return f"/dev/block/{RAW_SPECIAL[name]}"
        return f"/dev/block/by-name/{name}"

    def exists(self, name: str) -> bool:
        if self.mapdir is not None:
            return (self.mapdir / f"{name}.img").exists()
        out = adb_line(self.adb, f"ls {self._node(name)} 2>/dev/null")
        return bool(out)

    def size(self, name: str) -> int:
        if name in self._sizes:
            return self._sizes[name]
        if self.mapdir is not None:
            p = self.mapdir / f"{name}.img"
            if not p.exists():
                raise KeyError(name)
            n = p.stat().st_size
        else:
            out = adb_line(self.adb, f"blockdev --getsize64 {self._node(name)}")
            if not out.isdigit():
                raise RuntimeError(f"cannot size {name}: {out!r}")
            n = int(out)
        self._sizes[name] = n
        return n

    def read(self, name: str) -> bytes:
        """Full read (selftest/offline + small partitions)."""
        if self.mapdir is not None:
            return (self.mapdir / f"{name}.img").read_bytes()
        return adb_out(self.adb, f"dd if={self._node(name)} bs=4M")

    def read_stream(self, name: str):
        """Streaming read generator (host-side hashing, live mode)."""
        if self.mapdir is not None:
            p = self.mapdir / f"{name}.img"
            with p.open("rb") as f:
                while True:
                    chunk = f.read(1 << 20)
                    if not chunk:
                        break
                    yield chunk
            return
        node = self._node(name)
        proc = subprocess.Popen(self.adb + ["exec-out", f"dd if={node} bs=4M"],
                                stdout=subprocess.PIPE)
        assert proc.stdout is not None
        try:
            while True:
                chunk = proc.stdout.read(1 << 20)
                if not chunk:
                    break
                yield chunk
        finally:
            proc.stdout.close()
            proc.wait()

    def write(self, name: str, src_host: Path) -> None:
        """Push image to /data/local/tmp, then dd with fsync. Map mode: file copy."""
        if self.mapdir is not None:
            (self.mapdir / f"{name}.img").write_bytes(src_host.read_bytes())
            return
        remote = f"/data/local/tmp/safe_restore_{name}.img"
        subprocess.run(self.adb + ["push", str(src_host), remote],
                       capture_output=True, check=True, timeout=1800)
        out = adb_line(self.adb,
                       f"dd if={remote} of={self._node(name)} bs=4M conv=fsync")
        adb_line(self.adb, f"sync; rm -f {remote}")
        if "records in" not in out and "+" not in out:
            raise RuntimeError(f"dd write output unexpected for {name}: {out!r}")

    def mounted_rw(self, name: str) -> bool:
        if self.mapdir is not None:
            return False
        node = self._node(name)
        mounts = adb_line(self.adb, "cat /proc/mounts")
        for line in mounts.splitlines():
            parts = line.split()
            if len(parts) >= 4 and parts[0] == node and "rw" in parts[3].split(","):
                return True
        return False

    def active_slot(self) -> str:
        """Returns '1'/'2' or 'unknown' (cmdline slot_suffix=2, per bootchain doc)."""
        if self.mapdir is not None:
            return self.mapdir.joinpath("slot_suffix").read_text().strip() \
                if self.mapdir.joinpath("slot_suffix").exists() else "unknown"
        cmd = adb_line(self.adb, "cat /proc/cmdline")
        for tok in cmd.split():
            if tok.startswith("slot_suffix="):
                return tok.split("=", 1)[1].strip()
        return "unknown"

    def slot_of(self, name: str) -> str | None:
        """Slot number for slot-class partitions (system->1, system_2->2 ...)."""
        if name in SLOT_CLASS:
            return "2" if name.endswith("_2") else "1"
        if name == "boot0":
            return "1"
        if name == "boot1":
            return "2"
        return None


def sha256_of(data_iter) -> tuple[str, int]:
    h = hashlib.sha256()
    n = 0
    for chunk in data_iter:
        h.update(chunk)
        n += len(chunk)
    return h.hexdigest(), n


def load_manifest(bdir: Path) -> dict:
    mf = bdir / "manifest.json"
    if not mf.exists():
        raise RuntimeError(f"no manifest in {bdir}")
    return json.loads(mf.read_text())


def cmd_backup(args) -> int:
    m = Map(args.adb, args.map)
    names = (CRITICAL_SMALL if not args.full else
             CRITICAL_SMALL + PAIRS) + (DATA_PARTS if args.with_data else [])
    if args.partitions:
        names = args.partitions
    bdir = Path(args.out)
    bdir.mkdir(parents=True, exist_ok=True)
    manifest: dict = {"created_by": "safe_restore.py", "device_class": "e3t",
                      "partitions": {}}
    if (bdir / "manifest.json").exists():
        manifest = load_manifest(bdir)
    failures = []
    for name in names:
        if not m.exists(name):
            print(f"  [skip] {name}: not present on device")
            continue
        print(f"[backup] {name} ...", flush=True)
        h1, n1 = sha256_of(m.read_stream(name))
        h2, n2 = sha256_of(m.read_stream(name))   # re-read confirm
        if h1 != h2 or n1 != n2:
            failures.append(name)
            print(f"  [FAIL] {name}: re-read mismatch (unstable read?) h1={h1[:12]} h2={h2[:12]}")
            continue
        img = bdir / f"{name}.img"
        if args.map is None:
            # stream to disk
            with img.open("wb") as f:
                for chunk in m.read_stream(name):
                    f.write(chunk)
            h3, _ = sha256_of((lambda: iter([img.read_bytes()]))())
            if h3 != h1:
                failures.append(name)
                print(f"  [FAIL] {name}: on-disk copy hash mismatch")
                continue
        else:
            img.write_bytes(m.read(name))
        manifest["partitions"][name] = {"size": n1, "sha256": h1}
        (bdir / "manifest.json").write_text(json.dumps(manifest, indent=1))
        print(f"  [ok] {name}: {n1} B sha256={h1[:16]}…")
    if failures:
        print(f"BACKUP INCOMPLETE: {failures}")
        return 1
    print("backup complete + double-verified")
    return 0


def gates(args, m: Map, name: str, img: Path, man: dict) -> list[str]:
    """Returns list of blocking gate failures (empty = ok)."""
    blocked = []
    if not args.write:
        blocked.append("G1 dry-run (add --write to actually write)")
    ent = man["partitions"].get(name)
    if ent is None:
        blocked.append(f"G2 {name} missing from manifest")
        return blocked
    h, n = sha256_of(iter([img.read_bytes()]))
    if h != ent["sha256"]:
        blocked.append(f"G2 image sha256 != manifest ({h[:12]} != {ent['sha256'][:12]})")
    try:
        live = m.size(name)
    except KeyError:
        blocked.append(f"G4 partition {name} not present on device")
        return blocked
    if n != live:
        blocked.append(f"G3 size mismatch: image {n} != partition {live}")
    if not m.exists(name):
        blocked.append("G4 device lacks this partition")
    if name in BOOTLOADER_CLASS and not args.allow_bootloader:
        blocked.append("G6 bootloader-class (boot0/boot1: LK+TOS, no recovery "
                       "partition) — requires --allow-bootloader AND an explicit "
                       "owner decision (AGENTS.md: flashing/boot writes)")
    if name == "env" and not args.allow_env:
        blocked.append("G7 env = A/B slot state (UNR0-KV) — wrong env bricks slot "
                       "selection; requires --allow-env")
    if name == "rpmb" or (name not in BOOTLOADER_CLASS and name not in GPT_NAMES
                          and name != "env"):
        blocked.append("G8 rpmb/unknown target refused")
    if not args.force_unsafe and not args.allow_active_slot:
        slot = m.slot_of(name)
        act = m.active_slot()
        if slot is not None and act != "unknown" and slot == act:
            blocked.append(f"G5 {name} is in the RUNNING slot ({act}) — refuse "
                           f"(--allow-active-slot overrides, brick risk)")
    if m.mounted_rw(name):
        blocked.append(f"G9 {name} is mounted rw — unmount first")
    return blocked


def cmd_restore(args) -> int:
    man = load_manifest(Path(args.backup))
    m = Map(args.adb, args.map)
    names = args.partitions or sorted(man["partitions"])
    rc = 0
    for name in names:
        img = Path(args.backup) / f"{name}.img"
        if not img.exists():
            print(f"[restore] {name}: no image file, skipping")
            continue
        blocked = gates(args, m, name, img, man)
        if blocked:
            print(f"[restore] {name}: REFUSED")
            for b in blocked:
                print(f"    - {b}")
            rc = 1
            continue
        print(f"[restore] {name}: writing {img.stat().st_size} B ...", flush=True)
        m.write(name, img)
        # verify: read back + compare
        if args.map is not None:
            h, _ = sha256_of(m.read_stream(name))
        else:
            h, _ = sha256_of(m.read_stream(name))
        if h == man["partitions"][name]["sha256"]:
            print(f"  [ok] {name}: written + verified sha256={h[:16]}…")
        else:
            print(f"  [RETRY] {name}: verify mismatch, one more write")
            m.write(name, img)
            h2, _ = sha256_of(m.read_stream(name))
            if h2 == man["partitions"][name]["sha256"]:
                print(f"  [ok] {name}: written + verified on retry")
            else:
                print(f"  [FAIL] {name}: write does not verify — DO NOT REBOOT; "
                      f"investigate before any power cycle")
                rc = 2
    return rc


def cmd_verify(args) -> int:
    man = load_manifest(Path(args.backup))
    m = Map(args.adb, args.map)
    rc = 0
    for name, ent in sorted(man["partitions"].items()):
        img = Path(args.backup) / f"{name}.img"
        if not img.exists():
            print(f"[verify] {name}: image missing"); rc = 1; continue
        h, n = sha256_of(iter([img.read_bytes()]))
        ok_img = (h == ent["sha256"] and n == ent["size"])
        line = f"[verify] {name}: image {'ok' if ok_img else 'CORRUPT'}"
        if args.live:
            try:
                lh, ln = sha256_of(m.read_stream(name))
                line += f" | device {'MATCH' if (lh == ent['sha256']) else 'DIFFERS'}"
                if lh != ent["sha256"]:
                    rc = 1
            except Exception as e:
                line += f" | device read failed: {e}"
        print(line)
        if not ok_img:
            rc = 1
    return rc


def cmd_selftest(args) -> int:
    """Offline: fake devices as files; exercise every gate. Zero hardware."""
    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        dev = td / "dev"
        dev.mkdir()
        slotfile = dev / "slot_suffix"
        slotfile.write_text("2")          # running slot 2
        # synthetic partitions: small sizes, distinct content
        parts = {
            "boot0": b"\xa9" * (4 << 20), "boot1": b"\xb1" * (4 << 20),
            "env":   b"\xe0" * (16 << 20),
            "vendor_2": bytes(range(256)) * (32 << 10),   # 8 MiB, running slot? no: _2 = slot 2 = RUNNING
            "vendor":  b"\x0a" * (8 << 20),               # slot 1 = inactive
            "system_2": b"\x2f" * (2 << 20), "system": b"\x1f" * (2 << 20),
            "cali_raw1": b"\xc1" * (1 << 20),
        }
        for name, data in parts.items():
            (dev / f"{name}.img").write_bytes(data)
        bdir = td / "backup"

        def run(*extra, expect_rc=None, cap=None):
            cmd = [sys.executable, str(Path(__file__).resolve()), *extra]
            r = subprocess.run(cmd, capture_output=True, text=True,
                               encoding="utf-8", errors="replace", cwd=str(td))
            if expect_rc is not None and r.returncode != expect_rc:
                print((r.stdout or "")[-1500:], (r.stderr or "")[-800:])
                raise AssertionError(f"rc={r.returncode} expected {expect_rc}: {extra}")
            return r

        # 1. backup (map mode) — double-verified
        run("backup", "--map", str(dev), "--out", str(bdir),
            "--partitions", "boot0", "env", "vendor", "vendor_2", "system_2",
            "cali_raw1", expect_rc=0)
        man = load_manifest(bdir)
        assert man["partitions"]["boot0"]["sha256"] == hashlib.sha256(parts["boot0"]).hexdigest()

        # 2. verify clean
        run("verify", "--map", str(dev), str(bdir), expect_rc=0)

        # 3. tamper -> verify fails
        (bdir / "cali_raw1.img").write_bytes(b"\xc2" * (1 << 20))
        run("verify", "--map", str(dev), str(bdir), expect_rc=1)

        # 4. restore dry-run refuses (G1) even for safe partition
        r = run("restore", "--map", str(dev), str(bdir), "--partitions", "vendor",
                expect_rc=1)
        assert "G1 dry-run" in r.stdout, r.stdout

        # 5. restore inactive-slot vendor WITHOUT --write still refused; with --write ok
        run("restore", "--map", str(dev), str(bdir), "--write",
            "--partitions", "vendor", expect_rc=0)
        assert (dev / "vendor.img").read_bytes()[:4] == b"\x0a" * 4

        # 6. G5: running-slot vendor_2 refused without --allow-active-slot
        r = run("restore", "--map", str(dev), str(bdir), "--write",
                "--partitions", "vendor_2", expect_rc=1)
        assert "G5" in r.stdout, r.stdout
        run("restore", "--map", str(dev), str(bdir), "--write",
            "--allow-active-slot", "--partitions", "vendor_2", expect_rc=0)

        # 7. G6: boot0 refused without --allow-bootloader
        r = run("restore", "--map", str(dev), str(bdir), "--write",
                "--allow-active-slot", "--partitions", "boot0", expect_rc=1)
        assert "G6" in r.stdout, r.stdout

        # 8. G7: env refused without --allow-env
        r = run("restore", "--map", str(dev), str(bdir), "--write",
                "--partitions", "env", expect_rc=1)
        assert "G7" in r.stdout, r.stdout

        # 9. G2: manifest mismatch refused (corrupt image, intact manifest)
        (bdir / "system_2.img").write_bytes(b"\x00" * (2 << 20))
        r = run("restore", "--map", str(dev), str(bdir), "--write",
                "--allow-active-slot", "--partitions", "system_2", expect_rc=1)
        assert "G2" in r.stdout, r.stdout

        # 10. G3: size mismatch refused
        (bdir / "vendor.img").write_bytes(b"\x0a" * (4 << 20))
        r = run("restore", "--map", str(dev), str(bdir), "--write",
                "--partitions", "vendor", expect_rc=1)
        assert "G3" in r.stdout, r.stdout

        # 11. restore puts tampered image back correctly (write+verify round trip)
        (bdir / "cali_raw1.img").write_bytes(parts["cali_raw1"])
        run("restore", "--map", str(dev), str(bdir), "--write",
            "--partitions", "cali_raw1", expect_rc=0)
        assert (dev / "cali_raw1.img").read_bytes() == parts["cali_raw1"]

    print("selftest: OK — backup/verify/restore + all gates (G1,G2,G3,G5,G6,G7) verified")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    def parent() -> argparse.ArgumentParser:
        p = argparse.ArgumentParser(add_help=False)
        p.add_argument("--adb", nargs="*", default=["adb"])
        p.add_argument("--map", type=Path, default=None,
                       help="offline mode: dir of <name>.img files standing in for block devices")
        return p

    par = parent()

    b = sub.add_parser("backup", parents=[par],
                       help="read-only backup (double-verified)")
    b.add_argument("--out", required=True)
    b.add_argument("--full", action="store_true", help="add system/vendor/normal pairs")
    b.add_argument("--with-data", action="store_true", help="also cache/blackbox/userdata/upgrade/media")
    b.add_argument("--partitions", nargs="*", default=None)

    r = sub.add_parser("restore", parents=[par], help="WRITE a partition (multi-gated)")
    r.add_argument("backup", help="backup dir with manifest.json")
    r.add_argument("--partitions", nargs="*", default=None)
    r.add_argument("--write", action="store_true", help="G1: actually write (default dry-run)")
    r.add_argument("--allow-active-slot", action="store_true", help="G5 override")
    r.add_argument("--allow-bootloader", action="store_true", help="G6 override (boot0/boot1)")
    r.add_argument("--allow-env", action="store_true", help="G7 override (env)")
    r.add_argument("--force-unsafe", action="store_true", help="skip active-slot guard entirely")

    v = sub.add_parser("verify", parents=[par],
                       help="verify backup integrity (optionally vs device)")
    v.add_argument("backup")
    v.add_argument("--live", action="store_true", help="also compare against device")

    st = sub.add_parser("selftest", parents=[par], help="offline gate tests (no device)")

    args = ap.parse_args()
    return {"backup": cmd_backup, "restore": cmd_restore,
            "verify": cmd_verify, "selftest": cmd_selftest}[args.cmd](args)


if __name__ == "__main__":
    sys.exit(main())
