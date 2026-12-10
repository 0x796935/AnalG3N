# Ready fix for the 6 ms receiver stalls (SUPERVISED session only)

Status 2026-12-10: fully characterized, **not applied**. It modifies live L1C code at
`0x71xxxxxx`, which destabilises the radio if done wrong, so it must be run with eyes on the
goggles and the ability to power-cycle. Held out of every unattended session on purpose.

## Root cause (recap)

Strong in-band signal makes the stock O4 frame detector false-trigger and **seize** the RX
front-end for ~6 ms (bars, latency jumps, 27–34 % of DUAL epochs lose 6 ms). The seize is gated
per slot inside L1C's slot handler at file offset `0x419c0` in `l1c_bllk` (runtime base
`0x71000000`, so ~`0x710419c0`):

```
419e0: f89b 0000  ldrb.w r0,[fp]     ; per-slot ENABLE byte
419e4: 40f0       lsrs   r0,r6        ; >> slot index
419e6: 07c0       lsls   r0,r0,#31    ; test bit0
419e8: d07d       beq.n  0x41ae6      ; bit clear -> SKIP slot (no seize)
419ea: ...                            ; bit set -> process/seize  <-- the 6 ms path
```

## The fix — one halfword

Force the branch always-taken so the seize path is never entered:

| L1C file offset | runtime addr (confirm base!) | from   | to     | effect |
|-----------------|------------------------------|--------|--------|--------|
| `0x419e8`       | `~0x710419e8`                | `d07d` | `e07d` | `beq.n 0x41ae6` → `b.n 0x41ae6` (unconditional) |

`e07d` is the T2 unconditional-branch encoding to the **same** target `0x41ae6` (verified:
`PC+4 + 2*0x7d = 0x41ae6`), so it only removes the condition. One 16-bit write.

Apply via the daemon debug channel (CPU writes, while streaming):
```
w32 0x710419e8 <word>   # word = (orig_hi16 << 16) | 0xe07d  — read first, patch low halfword only
```
**Read the 32-bit word at `0x710419e8` first** (`readmem 0x710419e8 4`) and keep it: the high
halfword is the next instruction (`0x41ae ...`) and must be preserved; only the low halfword
`d07d`→`e07d` changes. Revert = write the original word back, or `set-mode digital` then
`set-mode analog` (full cold re-arm, proven recovery).

## Why supervised only

- `0x71000000` is L1C ITCM/code; **reading it live already destabilises the radio** (memory note),
  so even confirming the address live is risky. Writing live code is worse if the address/word is
  off by anything.
- Confirm the runtime base before writing: `l1c_bllk` offset `0x419e8` is certain; that it loads
  at exactly `0x71000000` is inferred, not yet verified byte-for-byte on G3.
- Blast radius if wrong: RX breaks → recover with `set-mode digital`→`analog` (done 5× on
  2026-12-10, always clean). Keep a power-cycle option anyway.

## Careful apply procedure (when watching)

1. `readmem 0x710419e8 4` → record the word W0. Check its low halfword is `d07d`; if not, the base
   is wrong — STOP and re-derive, do not write.
2. `w32 0x710419e8 ((W0 & 0xffff0000) | 0xe07d)`.
3. Watch `stalllog` and the stream for ~60 s: stalls/min should drop toward 0; fps/latency steady.
4. If RX degrades or no improvement: `w32 0x710419e8 W0` (revert), or `set-mode digital`→`analog`.

## Safer-but-harder alternative (no code write)

Continuously clear the per-slot ENABLE byte at `[fp]` (DATA, not code) so `beq` is taken
naturally. `fp` comes from `bl 0x2d490` at `0x419ce` (a per-slot-group lookup) — its runtime
address must be traced or read live first, which is itself a `0x71`-area touch. Lower code-risk,
higher setup cost; not yet pinned down.
