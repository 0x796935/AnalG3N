#!/usr/bin/env bash
# Dump decrypted dsp.img + cp.img (+ CP2 overlay) from the Sparrow2 radio, for the DSP
# demod-offload work (findings/sdr/dsp-demod-offload-feasibility.md, step 1).
#
# RUN WITH THE GOGGLES SUPERVISED: it stages through LK, which takes the analog stream offline
# for a few minutes. sparrow2_lk_dump.py restores dji.sdrs_agent_service on exit, so the radio
# returns to stock when it finishes. Recoverable but disruptive — not during a flight.
#
# Usage: sdr/tools/dump_dsp_cp.sh <adb-serial>   (e.g. 987654321ABCDEF)
set -euo pipefail
SERIAL="${1:?usage: dump_dsp_cp.sh <adb-serial>}"
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="/tmp/s2-plain"
FW=/vendor/modem_firmware/sparrow2
A() { adb -s "$SERIAL" "$@"; }

echo "1/3  Verifying stage sources on the device..."
missing=0
for f in bootarea scp pwr ipc dsp l1c cp; do
  A shell "[ -f $FW/$f.img ]" || { echo "  MISSING: $FW/$f.img"; missing=1; }
done
[ "$missing" = 0 ] || { echo "Some images are missing (info/amt/cpnvram/rfnvram may be under /cali/sdr/nvram). Fix paths before dumping."; exit 1; }

echo "2/3  Putting the daemon in digital mode (radio to stock before LK entry)..."
A shell 'printf "set-mode digital\n" >> /data/local/tmp/odji/analog.cmd' || true
sleep 4

echo "3/3  Staging the signed chain through LK and dumping dsp/cp/cp2 to $OUT ..."
python3 "$ROOT/sdr/sparrow2_lk_dump.py" --outdir "$OUT" \
  --stage modem-pub_key:$FW/bootarea.img \
  --stage modem-sparrow-scp:$FW/scp.img \
  --stage modem-sparrow-pwr:$FW/pwr.img \
  --stage modem-sparrow-ipc:$FW/ipc.img \
  --stage modem-sparrow-dsp:$FW/dsp.img \
  --stage modem-sparrow-l1c:$FW/l1c.img \
  --stage modem-sparrow-cp:$FW/cp.img \
  --region dsp:0x20730000:0x3e440 \
  --region cp:0x70000000:0x6e490 \
  --region cp2:0x73078000:0xde44

echo "Done. Plaintext in $OUT. Expected: dsp.bin header 01 00 00 00 00 10 00 00 (255040 B)."
echo "Re-enter analog with:  adb -s $SERIAL shell 'printf \"set-mode analog band R ch 1 freq 5658\\nset-antenna auto\\n\" >> /data/local/tmp/odji/analog.cmd'"
