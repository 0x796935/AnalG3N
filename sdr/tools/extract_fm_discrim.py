#!/usr/bin/env python3
"""
extract_fm_discrim.py — factor the FM discriminator out of s2_ap_hook.c into a
shared header s2_fm_discrim.h, so both the AP hook and the CP hook build from one
copy. Run on the dev box (where arm-none-eabi-gcc can then build-verify).

The discriminator block is the contiguous run from the `M7_DUP2_6SAMP_LOOP` macro
through the end of `burst_pack_fm_dual` — it stops BEFORE `burst_pack_fm_i8_dc`
(the raw-I/Q packers are not part of the discriminator).

SAFE BY DEFAULT: with no flags it only ANALYSES and prints what it would do
(dry-run). Pass --apply to actually write files; originals are backed up to *.bak.

  python3 extract_fm_discrim.py            # dry-run: report boundaries + sanity
  python3 extract_fm_discrim.py --apply    # do it (backs up, then build to verify)

Exit non-zero if boundaries can't be found or a sanity check fails.
"""
import sys, os, re, argparse

HERE   = os.path.dirname(os.path.abspath(__file__))
SDR    = os.path.dirname(HERE)                      # .../sdr
AP     = os.path.join(SDR, "s2_ap_hook.c")
HDR    = os.path.join(SDR, "s2_fm_discrim.h")
ATAN2  = os.path.join(SDR, "atan2_6x6_itcm.h")

START_RE   = re.compile(r'^\s*#define\s+M7_ATAN2_PAIR\b')       # first of the 4 M7 asm macros
STOP_RE    = re.compile(r'\bburst_pack_fm_i8_dc\s*\(')          # first fn AFTER the block
MUST_HAVE  = ["M7_ATAN2_PAIR", "M7_ATAN2_ONE", "M7_DUP0_12SAMP_LOOP", "M7_DUP2_6SAMP_LOOP",
              "m7_fm_32_asm", "mrc_combine_word", "m7_fm_dual_coh_decim2_asm",
              "fm_update_dc_pack", "burst_pack_fm_dual"]
MUST_NOT   = ["burst_pack_fm_i8_dc", "burst_pack_iq_i8"]        # raw-I/Q packers: keep in AP hook

def die(msg):
    print("ERROR:", msg); sys.exit(2)

def find_block(lines):
    starts = [i for i, l in enumerate(lines) if START_RE.match(l)]
    if len(starts) != 1:
        die(f"expected exactly 1 `#define M7_DUP2_6SAMP_LOOP`, found {len(starts)}")
    start = starts[0]
    stops = [i for i, l in enumerate(lines) if STOP_RE.search(l)]
    if not stops:
        die("could not find `burst_pack_fm_i8_dc(` (the function after the block)")
    stop_fn = min(i for i in stops if i > start)
    # walk upward over burst_pack_fm_i8_dc's leading comment + blank lines
    end = stop_fn - 1
    while end > start and (lines[end].strip() == "" or
                           lines[end].lstrip().startswith(("/*", "*", "*/")) or
                           lines[end].rstrip().endswith("*/")):
        # stop if this line is the close of the discriminator (a lone `}`)
        if lines[end].strip() == "}":
            break
        end -= 1
    return start, end  # inclusive line indices

def balanced(text):
    """brace balance ignoring //, /* */, and "..."/'...' literals."""
    depth = 0; i = 0; n = len(text); st = None
    while i < n:
        c = text[i]; d = text[i+1] if i+1 < n else ""
        if st == "line":
            if c == "\n": st = None
        elif st == "block":
            if c == "*" and d == "/": st = None; i += 1
        elif st == "str":
            if c == "\\": i += 1
            elif c == '"': st = None
        elif st == "chr":
            if c == "\\": i += 1
            elif c == "'": st = None
        else:
            if c == "/" and d == "/": st = "line"; i += 1
            elif c == "/" and d == "*": st = "block"; i += 1
            elif c == '"': st = "str"
            elif c == "'": st = "chr"
            elif c == "{": depth += 1
            elif c == "}": depth -= 1
        i += 1
    return depth

def external_syms(block):
    """discriminator-ish symbols used but not defined in the block (should be empty
    except the atan2 LUT)."""
    used = set(re.findall(r'\b(M7_[A-Z0-9_]+|fm_[a-z0-9_]+|burst_pack_[a-z0-9_]+|m7_fm_[a-z0-9_]+)\b', block))
    defined = set(re.findall(r'(?:#define\s+|\b(?:void|uint32_t|int32_t|int|uint16_t)\s+(?:\*\s*)?)'
                             r'(M7_[A-Z0-9_]+|fm_[a-z0-9_]+|burst_pack_[a-z0-9_]+|m7_fm_[a-z0-9_]+)\s*\(?', block))
    # also treat macro params / obvious locals loosely: only report plausible fn/macro deps
    ext = {s for s in used - defined}
    ext.discard("g_atan2_6x6")
    return sorted(ext)

def ensure_atan2_guard(apply):
    if not os.path.exists(ATAN2):
        print(f"  note: {ATAN2} not found — skip guard check"); return
    txt = open(ATAN2).read()
    if re.search(r'#ifndef\s+\w+', txt.split("\n", 3)[0] if txt else ""):
        print("  atan2 header already guarded — ok"); return
    if "#ifndef" in txt[:200]:
        print("  atan2 header already guarded — ok"); return
    print("  atan2 header has NO include guard -> will add one (needed: header is included twice)")
    if apply:
        open(ATAN2 + ".bak", "w").write(txt)
        guarded = ("#ifndef ATAN2_6X6_ITCM_H\n#define ATAN2_6X6_ITCM_H\n"
                   + txt.rstrip() + "\n\n#endif /* ATAN2_6X6_ITCM_H */\n")
        open(ATAN2, "w").write(guarded)
        print(f"  wrote guard + backup {ATAN2}.bak")

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--apply", action="store_true", help="write files (default: dry-run)")
    args = ap.parse_args()

    if not os.path.exists(AP):
        die(f"{AP} not found")
    if os.path.exists(HDR):
        die(f"{HDR} already exists — remove it (or you've already extracted). Refusing to clobber.")

    lines = open(AP).read().split("\n")
    s, e = find_block(lines)
    block = "\n".join(lines[s:e+1])

    print(f"discriminator block: lines {s+1}..{e+1}  ({e-s+1} lines)")
    print(f"  first: {lines[s].strip()[:72]}")
    print(f"  last : {lines[e].strip()[:72]}")

    ok = True
    for name in MUST_HAVE:
        if name not in block: print(f"  MISSING required symbol: {name}"); ok = False
    for name in MUST_NOT:
        if name in block: print(f"  LEAKED symbol that must stay in AP hook: {name}"); ok = False
    bal = balanced(block)
    if bal != 0: print(f"  BRACE IMBALANCE in block: {bal:+d}"); ok = False
    ext = external_syms(block)
    if ext: print(f"  WARN external discriminator deps (verify these are fine): {ext}")
    if not lines[e].strip().endswith("}"):
        print(f"  WARN block does not end on a closing brace (last: {lines[e].strip()[:40]!r})")

    ensure_atan2_guard(args.apply)

    if not ok:
        die("sanity checks failed — not writing. Fix the anchors/boundaries and re-run.")

    header = (
        "/* s2_fm_discrim.h — AUTO-EXTRACTED from s2_ap_hook.c by tools/extract_fm_discrim.py.\n"
        " * Shared FM discriminator (AP + CP hooks build from this one copy). Do not edit by hand;\n"
        " * edit the source in-place and re-run the extractor, or fold edits back here + s2_ap_hook.c. */\n"
        "#ifndef S2_FM_DISCRIM_H\n#define S2_FM_DISCRIM_H\n\n"
        "#include <stdint.h>\n#include <stddef.h>\n#include \"atan2_6x6_itcm.h\"\n\n"
        + block + "\n\n#endif /* S2_FM_DISCRIM_H */\n"
    )
    new_ap = "\n".join(lines[:s] +
                       ['#include "s2_fm_discrim.h"  /* discriminator extracted by tools/extract_fm_discrim.py */'] +
                       lines[e+1:])

    if not args.apply:
        print("\nDRY-RUN ok. Re-run with --apply to write:")
        print(f"  + create {HDR}")
        print(f"  ~ replace lines {s+1}..{e+1} of s2_ap_hook.c with one #include")
        print("  then: build the AP hook (must be byte-identical) and the CP blob.")
        return

    open(AP + ".bak", "w").write("\n".join(lines))
    open(HDR, "w").write(header)
    open(AP, "w").write(new_ap)
    print(f"\nAPPLIED. Backups: {AP}.bak"
          + (f", {ATAN2}.bak" if os.path.exists(ATAN2 + '.bak') else ""))
    print("Now build BOTH and verify the AP hook is byte-identical to the .bak build.")

if __name__ == "__main__":
    main()
