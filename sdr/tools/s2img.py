#!/usr/bin/env python3
"""s2img.py - Sparrow2 radio-die firmware image analyzer.

Re-analyze dumped Sparrow2 images without re-deriving the memory map each time.
Bases and known-address labels come from sdr/dumps/manifest.json, so a new dump is
analyzable the moment it is added there (or with an explicit --base).

Subcommands:
  report  <file> [--base HEX]              structured overview (vectors, map xrefs,
                                           range histogram, name tables, jump tables)
  xref    <file> <addr> [--window N]       every word == addr, with a descriptor dump
  strings <file> [--grep RE] [--min N]     printable strings w/ file-off + runtime addr
  dis     <file> --start HEX --len N        disassemble a range (Thumb by default)
  map     [--grep RE]                       print the known memory map
  list                                      list manifest images

Base resolution: --base, else the manifest row whose "file" matches, else 0.
Examples:
  sdr/tools/s2img.py report  sdr/dumps/cp.bin
  sdr/tools/s2img.py xref    sdr/dumps/l1c_bllk.bin 0x61000000
  sdr/tools/s2img.py dis     sdr/dumps/l1c_bllk.bin --start 0x44f00 --len 0x120
"""
import argparse, json, re, shutil, struct, subprocess, sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
DEFAULT_MANIFEST = HERE.parent / "dumps" / "manifest.json"


def load_manifest(path):
    p = Path(path) if path else DEFAULT_MANIFEST
    if not p.exists():
        return {"images": [], "map": {}, "notes": {}}
    return json.loads(p.read_text())


def img_row(man, fname):
    name = Path(fname).name
    for r in man.get("images", []):
        if r["file"] == name:
            return r
    return None


def resolve_base(man, fname, override):
    if override is not None:
        return int(override, 16) if isinstance(override, str) else override
    r = img_row(man, fname)
    return int(r["base"], 16) if r else 0


def labels(man):
    return {int(k, 16): v for k, v in man.get("map", {}).items()}


def u32(b, o):
    return struct.unpack_from("<I", b, o)[0] if 0 <= o <= len(b) - 4 else None


def is_printable_at(b, off, minlen=4):
    e = off
    while e < len(b) and 0x20 <= b[e] < 0x7f:
        e += 1
    return b[off:e].decode("latin1") if e - off >= minlen else None


def cmd_strings(b, base, args):
    pat = re.compile(args.grep, re.I) if args.grep else None
    rx = re.compile((r"[ -~]{%d,}" % args.min).encode())
    n = 0
    for m in rx.finditer(b):
        s = m.group().decode("latin1")
        if pat and not pat.search(s):
            continue
        off = m.start()
        print(f"  0x{off:06x}  (run 0x{base + off:08x})  {s[:80]}")
        n += 1
        if n >= args.limit:
            print(f"  ... (stopped at --limit {args.limit})")
            break
    if not n:
        print("  (no matching strings)")


def find_map_xrefs(b, base, lab):
    """Exact-match every known map address; return {addr: [file_offsets]}."""
    want = set(lab)
    hits = {}
    for o in range(0, len(b) - 3, 4):
        w = u32(b, o)
        if w in want:
            hits.setdefault(w, []).append(o)
    return hits


def find_name_tables(b, base, minrun=4):
    """Contiguous runs of >=minrun pointers into this image that point at printable
    strings -> likely a name/string-pointer table. Returns [(start_off, [strings])]."""
    lo, hi = base, base + len(b)
    out, i = [], 0
    while i < len(b) - 4:
        run = []
        j = i
        while j < len(b) - 4:
            w = u32(b, j)
            if w is None or not (lo <= w < hi):
                break
            s = is_printable_at(b, w - base, 3)
            if s is None:
                break
            run.append(s)
            j += 4
        if len(run) >= minrun:
            out.append((i, run))
            i = j
        else:
            i += 4
    return out


def find_tbb(b, base):
    """TBB jump tables: halfwords 0xE8DF 0xF0xx (tbb [pc, rN]). Return [(addr, nbytes)]."""
    out = []
    for o in range(0, len(b) - 4, 2):
        if u32(b, o) is None:
            continue
        h0 = struct.unpack_from("<H", b, o)[0]
        h1 = struct.unpack_from("<H", b, o + 2)[0]
        if h0 == 0xE8DF and (h1 & 0xFF00) == 0xF000:
            # crude table-length guess: bytes after the instr until a value that would
            # branch backwards past the table start
            tbl = o + 4
            k = 0
            while tbl + k < len(b) and k < 64:
                if b[tbl + k] == 0:
                    break
                k += 1
            out.append((base + o, k))
    return out


def range_histogram(b, lab):
    """Count words landing in each known /24-ish region, to spot which peripherals a
    blob talks to even when the exact address isn't a literal."""
    buckets = {}
    known = sorted(lab)
    for o in range(0, len(b) - 3, 4):
        w = u32(b, o)
        if w is None or w < 0x20000000 or w >= 0x80000000:
            continue
        key = w & 0xFFFF0000
        buckets[key] = buckets.get(key, 0) + 1
    return buckets


def cmd_report(b, base, man, args):
    lab = labels(man)
    row = img_row(man, args.file)
    print(f"# s2img report: {Path(args.file).name}")
    print(f"size={len(b)} B  base=0x{base:08x}" + (f"  — {row['desc']}" if row else ""))
    sp, reset, nmi, hf = (u32(b, 0), u32(b, 4), u32(b, 8), u32(b, 12))
    print("\n## Vector table (offset 0)")
    print(f"  SP=0x{sp:08x}  Reset=0x{reset:08x}  NMI=0x{nmi:08x}  HardFault=0x{hf:08x}")
    looks_vt = sp and 0x20000000 <= sp < 0x80000000 and reset and (reset & 1)
    print(f"  -> {'looks like a live vector table' if looks_vt else 'not an absolute vector table (image is offset/relative-linked or packaged)'}")

    print("\n## Known-address xrefs (exact literals)")
    hits = find_map_xrefs(b, base, lab)
    if hits:
        for a in sorted(hits):
            offs = ",".join(f"0x{base + o:08x}" for o in hits[a][:6])
            more = "" if len(hits[a]) <= 6 else f" (+{len(hits[a]) - 6})"
            print(f"  0x{a:08x} x{len(hits[a]):<3} {lab[a][:60]}\n      @ {offs}{more}")
    else:
        print("  (none of the mapped addresses appear as literals)")

    print("\n## Region histogram (word lands in 0x....0000 page; top 12)")
    bh = range_histogram(b, lab)
    for key in sorted(bh, key=lambda k: -bh[k])[:12]:
        lbl = lab.get(key, "")
        print(f"  0x{key:08x}  x{bh[key]:<5} {lbl[:55]}")

    print("\n## Name / string-pointer tables (runs >=4)")
    nt = find_name_tables(b, base)
    if nt:
        for off, run in nt[:6]:
            print(f"  @0x{base + off:08x}  {len(run)} entries: {', '.join(run[:8])}" + (" ..." if len(run) > 8 else ""))
    else:
        print("  (none)")

    print("\n## TBB jump tables (dispatch switches)")
    tb = find_tbb(b, base)
    if tb:
        for a, n in tb[:12]:
            print(f"  tbb @0x{a:08x}  ~{n} entries")
    else:
        print("  (none)")

    print("\n## Keyword strings (dsp/ipc/scp/pll/kick/verify/seize/rrm)")
    rx = re.compile(rb"[ -~]{4,}")
    kw = re.compile(rb"(?i)dsp|eagle|ipc|dtcm|mbox|doorbell|scp|pll|clk|kick|verify|seize|rrm|sparrow|frame")
    seen = 0
    for m in rx.finditer(b):
        if kw.search(m.group()):
            print(f"  0x{m.start():06x}  {m.group()[:70].decode('latin1')}")
            seen += 1
            if seen >= 30:
                print("  ... (stopped at 30)")
                break
    if not seen:
        print("  (none)")


def cmd_xref(b, base, man, args):
    lab = labels(man)
    tgt = int(args.addr, 16)
    w = args.window
    hits = [o for o in range(0, len(b) - 3, 4) if u32(b, o) == tgt]
    print(f"# xref 0x{tgt:08x} in {Path(args.file).name}: {len(hits)} match(es)"
          + (f"  [{lab[tgt]}]" if tgt in lab else ""))
    for o in hits:
        lo = max(0, o - w * 4)
        words = [u32(b, lo + i * 4) for i in range((min(len(b), o + (w + 1) * 4) - lo) // 4)]
        print(f"\n  descriptor around 0x{base + o:08x} (target at ^):")
        for i, ww in enumerate(words):
            a = base + lo + i * 4
            mark = " <--" if lo + i * 4 == o else ""
            note = f"  {lab[ww]}" if ww in lab else ""
            print(f"    0x{a:08x}: 0x{ww:08x}{mark}{note}")


def cmd_dis(b, base, man, args):
    tool = next((t for t in ("arm-none-eabi-objdump", "llvm-objdump", "objdump")
                 if shutil.which(t)), None)
    if not tool:
        print("no objdump found (install arm-none-eabi-objdump or llvm-objdump)", file=sys.stderr)
        return 2
    start = int(args.start, 16)
    mode = "force-thumb" if not args.arm else "arm"
    if "llvm" in tool:
        cmd = [tool, "-D", "--triple=armv7m-none-eabi" if not args.arm else "--triple=arm-none-eabi",
               f"--adjust-vma={base}", "-b", "binary", "-m", "arm", str(args.file)]
    else:
        cmd = [tool, "-D", "-b", "binary", "-m", "arm", f"-M{mode}",
               f"--adjust-vma={base}",
               f"--start-address={base + start}", f"--stop-address={base + start + args.len}",
               str(args.file)]
    out = subprocess.run(cmd, capture_output=True, text=True).stdout
    for line in out.splitlines():
        if re.search(r":\t", line):
            print(line)


IPC_CORES = {0x00: "AP", 0x20: "CP", 0x40: "L1C", 0x60: "DSP"}  # VERIFIED: cp_2_l1c task opens q19/20 (CP=0x20), dsp_2_l1c opens q21/22 (DSP=0x60); L1C=0x40 runs the code; AP=0x00 by elimination


def cmd_ipc(b, base, man, args):
    """Parse an ipc.bin SDRH queue table: magic 0xdeadbeef then 20-byte records
    {hi(banks), idx, kind, count, size, src_ep, dst_ep}. Prints the queue table and a
    per-core-link summary. Core labels from IPC_CORES (bank byte -> core)."""
    mg = b.find(b"\xef\xbe\xad\xde")
    if mg < 0:
        print("no 0xdeadbeef IPC magic found", file=sys.stderr)
        return 2
    # locate record start: first offset where idx bytes run 1,2,3,...
    start = next((s for s in range(mg, mg + 0x40)
                  if [b[s + 2 + n * 0x14] for n in range(4) if s + 2 + n * 0x14 < len(b)] == [1, 2, 3, 4]), mg + 0x1c)
    print(f"# ipc.bin queue table ({Path(args.file).name}): magic @0x{mg:x}, records @0x{start:x} stride 0x14")
    print(f"{'q':>3} {'kind':>4} {'count':>5} {'size':>6}  {'src':>10} -> {'dst':<10}")
    links = {}
    n = 0
    while True:
        o = start + n * 0x14
        if o + 0x14 > len(b):
            break
        wbank, rbank = b[o], b[o + 1]
        idx, kind = b[o + 2], b[o + 3]
        if idx != n + 1:   # table ends when the index sequence breaks
            break
        cnt, size = u32(b, o + 4), u32(b, o + 8)
        sep, dep = b[o + 0xc], b[o + 0xe]
        src = f"{IPC_CORES.get(wbank, '?')}:{sep:02x}"
        dst = f"{IPC_CORES.get(rbank, '?')}:{dep:02x}"
        print(f"{idx:3d} {kind:4d} {cnt:5d} {size:6d}  {src:>10} -> {dst:<10}")
        key = tuple(sorted((IPC_CORES.get(wbank, hex(wbank)), IPC_CORES.get(rbank, hex(rbank)))))
        links.setdefault(key, []).append((idx, size))
        n += 1
    print(f"\n# per-link summary ({n} queues):")
    for k in sorted(links, key=lambda k: -max(s for _, s in links[k])):
        qs = links[k]
        print(f"  {k[0]:>5} <-> {k[1]:<5}  {len(qs)} queue(s), sizes {sorted(set(s for _, s in qs), reverse=True)} B  (q{','.join(str(i) for i, _ in qs)})")
    print("\n  (core labels VERIFIED: cp_2_l1c opens q19/20 -> CP=0x20; dsp_2_l1c opens q21/22 -> DSP=0x60; L1C=0x40 runs the code; AP=0x00 by elimination)")


def cmd_map(man, args):
    pat = re.compile(args.grep, re.I) if args.grep else None
    for k, v in sorted(man.get("map", {}).items(), key=lambda kv: int(kv[0], 16)):
        if pat and not (pat.search(k) or pat.search(v)):
            continue
        print(f"  {k}  {v}")
    if man.get("notes"):
        print("\n  notes:")
        for k, v in man["notes"].items():
            print(f"    {k}: {v}")


def cmd_list(man):
    for r in man.get("images", []):
        p = DEFAULT_MANIFEST.parent / r["file"]
        here = "on-disk" if p.exists() else "MISSING"
        print(f"  {r['file']:<16} base {r['base']}  {r['size']:>8} B  [{here}]  {r['desc'][:70]}")


def main():
    ap = argparse.ArgumentParser(description="Sparrow2 image analyzer")
    ap.add_argument("--manifest", default=None)
    sub = ap.add_subparsers(dest="cmd", required=True)

    def add_file(p):
        p.add_argument("file")
        p.add_argument("--base", default=None, help="load base hex (else from manifest)")

    pr = sub.add_parser("report"); add_file(pr)
    px = sub.add_parser("xref"); add_file(px); px.add_argument("addr"); px.add_argument("--window", type=int, default=4)
    ps = sub.add_parser("strings"); add_file(ps); ps.add_argument("--grep"); ps.add_argument("--min", type=int, default=4); ps.add_argument("--limit", type=int, default=200)
    pd = sub.add_parser("dis"); add_file(pd); pd.add_argument("--start", required=True); pd.add_argument("--len", type=lambda x: int(x, 0), required=True); pd.add_argument("--arm", action="store_true")
    pi = sub.add_parser("ipc"); add_file(pi)
    pm = sub.add_parser("map"); pm.add_argument("--grep")
    sub.add_parser("list")
    args = ap.parse_args()

    man = load_manifest(args.manifest)
    if args.cmd == "map":
        return cmd_map(man, args)
    if args.cmd == "list":
        return cmd_list(man)

    b = Path(args.file).read_bytes()
    base = resolve_base(man, args.file, args.base)
    return {"report": cmd_report, "xref": cmd_xref, "strings": lambda b, base, man, a: cmd_strings(b, base, a),
            "dis": cmd_dis, "ipc": cmd_ipc}[args.cmd](b, base, man, args)


if __name__ == "__main__":
    sys.exit(main() or 0)
