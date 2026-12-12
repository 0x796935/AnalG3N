# N3 USB TX request-pool addresses — ap.bin identity + extraction plan

Goal: get the N3 (fw 01.00.0900) equivalents of the G3 USB-TX "big request pool
upgrade" addresses so the `#ifdef TARGET_G3_1400` block in `sdr/s2_ap_hook.c`
(lines 316-382, pool wiring at 320-335) can be built for N3.

Static analysis only, read-only. Artifact: `sdr/dumps/ap.bin` (319488 B / 0x4e000).

---

## VERDICT: `ap.bin` is the **G3 (fw 1400)** AP image, NOT N3.

It cannot supply the N3 pool addresses. A decrypted **N3 ap.img must be pulled
from an N3 goggle** (procedure below). Task 2 (N3 pool_get/pool_put/offset/cap)
is therefore **unproven** from this artifact.

### Evidence

**Layout (so offsets are trustworthy): file offset == linked address (base 0x0).**
- Proven by two independent string-pointer tables resolving exactly with delta 0:
  - ptr `0x0003c264` → string `"ERROR:request %pK belongs…"` at file `0x3c264`.
  - ptr `0x00037109` → string `"acm_dev_init"` at file `0x37109`.
- Real Cortex-M7 vector table is at file **0x400** (VTOR relocated; the first
  0x400 bytes are a header — word@0 is `0xdd471bb7`, not a vector):
  `SP=0x2006e500` (== "AP stack top" in `manifest.json`), `Reset=0x00003889`
  (→ sane prologue at 0x3888: `ldr/ldr/str; bl; bl; bl; b .`).
- This is unambiguously the **AP** image (USB gadget strings `__dwc3_gadget_ep_queue`,
  `acm_dev_init`, `usb%dacm%d`, `cherry-usb/func/f_bulk.c`).

**DEV_WRITE prologue test (authoritative discriminator).** Source defines
DEV_WRITE = `0xe425` for G3 (`s2_ap_hook.c:46`) and `0xe5e1` for N3 (`:57`).
- **`0xe425` (file 0xe424) in ap.bin = a real `dev_write` dispatch shim** →
  matches G3:
  ```
  e424: b430      push {r4,r5}
  e426: f46f 757a mvn.w r5,#1000    ; r5 = -1001 (error ret)
  e42a: b170      cbz  r0,0xe44a     ; dev==NULL -> return -1001
  e42c: 8a44      ldrh r4,[r0,#0x12]
  e42e: b14c      cbz  r4,0xe444
  e430: b15a      cbz  r2,0xe44a     ; len==0 -> return -1001
  e432: 6844      ldr  r4,[r0,#4]
  e434: 68e4      ldr  r4,[r4,#0xc]  ; r4 = (*(dev+4))->write method
  e436: b154      cbz  r4,0xe44e
  e43e: 46a4      mov  ip,r4
  e440: bc30      pop  {r4,r5}
  e442: 4760      bx   ip            ; tail-call dev->ops->write(...)
  ```
- **`0xe5e1` (file 0xe5e0) in ap.bin = a djb2 string hash**, NOT a write fn:
  ```
  e5e0: b5f0  push {r4,r5,r6,r7,lr}
  e5e8: f241 5005 movw r0,#0x1505    ; hash seed
  e5fe: eb1c 0000 adds.w r0,ip,r0    ; r0 = (r0<<5)+r0  == r0*33
  e602: f814 cb01 ldrb.w ip,[r4],#1  ; next char
  ```
  The N3 DEV_WRITE address landing on an unrelated function is exactly the
  expected signature of the G3↔N3 relocation (+0x1bc near DEV_WRITE).

**Pool pair is internally consistent at the G3 addresses** (`USB_POOL_GET
0x21bd9` / `USB_POOL_PUT 0x21ca9`, `s2_ap_hook.c:324-325`):
- `pool_get` @ file 0x21bd8: `push{r4,lr}; bl 0x322ae (dequeue w/ tmo);
  cmp r0,#0; adds r0,#8; pop{r4,pc}` → returns `node+8` or NULL.
- `pool_put` @ file 0x21ca8: `push{r4,r5,r6,lr}; sub.w r4,r0,#8 (recover base);
  str 0,[base+0x34]; … ; bx [base+0x30] (destructor)`.
- The matched **+8 / −8** object header proves both are real and operate on one
  object. Both reproduce via the project tool (`s2img.py dis --base 0x0
  --start 0x21bd8 …`) and `arm-none-eabi-objdump`.

**No static version string.** `"1400"`/`"0900"`/`"01.00"` are absent; the version
is assembled at runtime (`bsp_get_build_info`, fmt `"version: v%d.%d.%d.%d"`
@0x3e2c5). Consistent with the verdict, every image already in `manifest.json`
is tagged "G3 1400"; `ap.bin` is the unlisted-but-matching G3 AP image.

Note: `pool_get`/`pool_put` are **generic** heap/queue helpers (6 and 12 BL call
sites across ap.bin), not USB-only. The USB-specific wiring (`*(dev+0x98)+4`
pool base, stock request capacity `0x800`) lives in the usb0bulk10 **write
method**, reached only through the RAM vtable `[[dev+4]+0xc]`, so it is not
statically reachable from `dev_write` in the dump. The `dev+0x98` / `0x800`
values in the source came from the djAI port against this same G3 firmware and
must be re-confirmed on N3 (below).

---

## What to pull from the N3, and how (Task 3)

### 1. Get a decrypted N3 ap.img
On the N3 goggle (fw 01.00.0900), in the LK/fastboot console (per
`manifest.json` note `lk_dump_enable`, confirmed to work on N3 0900):
```
mb 0x6110bcc9 0x57        # patch LK flash/verify dispatch to leave
                          # decrypted images in LK-readable RAM
```
then start fastboot staging of the AP image and dump the AP region from
LK-readable RAM; pull it to `sdr/dumps/ap_n3.bin`. (The DSP image at
0x20730000 stays DSP-private and will NOT read back even patched — but the AP
image does.) Record the dump base; it is expected to be the same 0x0-based AP
layout as G3 (vector table at file 0x400, `SP=0x2006e500`).

### 2. Confirm it is really the N3 AP image
```
python3 -I sdr/tools/s2img.py report --base 0x0 sdr/dumps/ap_n3.bin   # (add a
#   manifest row {"file":"ap_n3.bin","base":"0x0"} if report needs it)
# vector table @ file 0x400 must show SP=0x2006e500
python3 -I sdr/tools/s2img.py dis --base 0x0 --start 0xe5e0 --len 0x30 sdr/dumps/ap_n3.bin
#   ^ MUST be a dev_write shim: cbz r0 (dev null), cbz r2 (len), ldr [r0,#4] ->
#     ldr [r4,#0xc] -> bx ip. If it is a djb2 hash, the image is G3, not N3.
```
IMPORTANT: `s2img.py dis` treats `--start` as a raw file offset and does NOT
strip the thumb bit. Always pass the **even** address (`addr & ~1`): use
`0xe5e0`, not `0xe5e1`.

### 3. Locate N3 pool_get / pool_put
These are generic helpers, so identify by compiler-prologue byte-signature
(same rtos-sdk + toolchain as G3 → prologues are expected byte-identical), then
confirm the pair by the ±8 header and that the usb0bulk10 TX path calls them.

Signatures harvested from G3 ap.bin (search `ap_n3.bin` for the raw bytes):
- **pool_get** — tail is unique in G3 (1 hit):
  `10 B5 10 F0 ?? ?? 00 28 00 D0 08 30 10 BD`
  (= `push{r4,lr}; bl <dequeue>; cmp r0,#0; beq; adds r0,#8; pop{r4,pc}`;
  the two `?? ??` are the BL offset — mask them.)
- **pool_put** — the 6-byte head `70 B5 A0 F1 08 04` has 4 hits in G3, so match
  the full 14-byte prologue:
  `70 B5 A0 F1 08 04 05 46 C0 6A 00 21 61 63`
  (= `push{r4,r5,r6,lr}; sub.w r4,r0,#8; mov r5,r0; ldr r0,[r0,#0x2c];
  movs r1,#0; str r1,[r4,#0x34]`).

Grep helper (read-only, dump passed as arg, run with `-I`):
```
python3 -I - sdr/dumps/ap_n3.bin <<'PY'
import sys; d=open(sys.argv[1],'rb').read()
def find(sig):  # sig: hex string, '??' = wildcard
    toks=sig.split(); hits=[]
    for i in range(len(d)-len(toks)):
        if all(t=='??' or d[i+j]==int(t,16) for j,t in enumerate(toks)): hits.append(i)
    return hits
print("pool_get:", [hex(x) for x in find("10 B5 10 F0 ?? ?? 00 28 00 D0 08 30 10 BD")])
print("pool_put:", [hex(x) for x in find("70 B5 A0 F1 08 04 05 46 C0 6A 00 21 61 63")])
PY
```
N3 pool_get = `file_off | 1`, N3 pool_put = `file_off | 1` (re-add the thumb bit
for the `#define`). Then verify each:
```
python3 -I sdr/tools/s2img.py dis --base 0x0 --start <pool_get_off> --len 0x18 sdr/dumps/ap_n3.bin
python3 -I sdr/tools/s2img.py dis --base 0x0 --start <pool_put_off> --len 0x30 sdr/dumps/ap_n3.bin
```
Cross-check the pair the same way G3 was proven: pool_get ends `adds r0,#8`,
pool_put starts `sub.w r4,r0,#8`.

### 4. Confirm dev+0x98 pool base and stock capacity 0x800 on N3
Both are USB-write-method internals, not in pool_get/pool_put. Disassemble the
N3 usb0bulk10 write method and read them off:
```
# 1) from N3 dev_write @0xe5e0, the method ptr is [[dev+4]+0xc] (resolved at
#    runtime). Statically, find the method by its pool_get caller instead:
python3 -I - sdr/dumps/ap_n3.bin <<'PY'   # list BL callers of N3 pool_get
import sys,struct; d=open(sys.argv[1],'rb').read(); G=<pool_get_even_off>
def tgt(a):
 h1,h2=struct.unpack('<H',d[a:a+2])[0],struct.unpack('<H',d[a+2:a+4])[0]
 if (h1&0xf800)!=0xf000 or (h2&0xd000)!=0xd000: return None
 S=(h1>>10)&1;J1=(h2>>13)&1;J2=(h2>>11)&1
 o=(S<<24)|((1-(J1^S))<<23)|((1-(J2^S))<<22)|((h1&0x3ff)<<12)|((h2&0x7ff)<<1)
 if S:o-=1<<25
 return (a+4+o)&0xffffffff
print([hex(a) for a in range(0,len(d)-4,2) if tgt(a)==G])
PY
# 2) disassemble each caller fn; the usb0bulk10 writer is the one that does
#    ldr rN,[dev,#0x98] (objdump prints it as "#152"), then +4 to get the pool,
#    and sets the request capacity field (req[2]) to the stock size.
#    Read the ACTUAL N3 offset and capacity — do NOT assume 0x98 / 0x800 carry
#    over (they likely do: same SDK). Record whatever N3 shows.
```

### 5. Fill in the N3 `#else` branch of s2_ap_hook.c
With the proven N3 values, add to the `#ifndef TARGET_G3_1400` side:
`USB_POOL_GET`, `USB_POOL_PUT`, the `dev + <off>` pool-base offset, and
`USB_REQ_STOCK_SZ`, then compile the pool-upgrade block (currently G3-only) for
N3.

---

## Appendix — proven G3 reference values (from ap.bin, for the N3 analogy)
| symbol | G3 addr (thumb) | file off | shape |
|---|---|---|---|
| DEV_WRITE | 0x0000e425 | 0xe424 | dispatch shim, tail-calls `[[dev+4]+0xc]` |
| pool_get  | 0x00021bd9 | 0x21bd8 | `node=dequeue(pool,tmo); ret node?node+8:0` |
| pool_put  | 0x00021ca9 | 0x21ca8 | `base=obj-8; …; bx [base+0x30]` |
| pool base | — | — | `*(dev+0x98)+4` (source/djAI; re-verify on N3) |
| req layout| — | — | `req[0]=buf, req[2]=cap(=0x800), req[3]=len` |

Tools present on this host: `arm-none-eabi-objdump`, `radare2`/`r2`, `objdump`
(no python `capstone`). `sdr/tools/s2img.py` subcommands: report/xref/strings/dis/
ipc/map/list; `dis`/`xref`/`strings` accept `--base` (needed since ap_n3.bin is
not in the manifest) and `dis` needs the thumb bit cleared on `--start`.
