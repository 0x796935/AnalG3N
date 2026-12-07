#!/usr/bin/env python3
"""Inspect, verify, and compute FFT spectra for DJI Goggles N3 Sparrow2 raw I/Q captures.

Hardware format verified live on DJI Goggles N3 (fw 01.00.0900, RXDFE2/RXDFE3 -> 0x50020000 Ch1 -> 0x731d8000):
  - Interleaved 2-antenna 32-bit complex words (8 bytes per sample pair):
      word 0 (bytes 0..3): ANT2 (RXDFE2) — int16_le lo16, int16_le hi16
      word 1 (bytes 4..7): ANT3 (RXDFE3) — int16_le lo16, int16_le hi16
    (When only ANT2 is enabled via ant_mask=0x04, word 1 is zero-filled.)
  - Post-filter tap=1 (cfg=0x00103100, BW=20 MHz): 30.720000 MSPS/ant (245,760 B/ms @ 2 ants)
  - Raw ADC     tap=0 (cfg=0x00123100, BW=20 MHz): 61.440000 MSPS/ant (491,520 B/ms @ 2 ants)
"""
from __future__ import annotations

import argparse
import json
import math
import pathlib
import sys
import numpy as np


def analyze_iq(path: pathlib.Path, fs_mhz: float = 30.72, center_mhz: float = 0.0,
               fft_size: int = 2048, wrap_offset: int | None = None) -> dict:
    raw = path.read_bytes()
    n_bytes = (len(raw) // 8) * 8
    raw = raw[:n_bytes]
    # Unroll circular ring buffer if wrap_offset is provided
    if wrap_offset is not None and 0 < wrap_offset < n_bytes:
        w = (wrap_offset // 8) * 8
        raw = raw[w:] + raw[:w]

    i16 = np.frombuffer(raw, dtype="<i2")
    a2 = i16[0::4].astype(np.float64) + 1j * i16[1::4].astype(np.float64)
    a3 = i16[2::4].astype(np.float64) + 1j * i16[3::4].astype(np.float64)

    res = {
        "file": path.name,
        "bytes": n_bytes,
        "samples_per_ant": int(len(a2)),
        "duration_ms": round(len(a2) / (fs_mhz * 1000.0), 3),
        "fs_mhz": fs_mhz,
        "center_mhz": center_mhz,
    }

    win = np.hanning(fft_size)
    for key, sig in [("ant2", a2), ("ant3", a3)]:
        n_segs = len(sig) // fft_size
        if n_segs == 0:
            res[key] = {"error": "too_short"}
            continue
        seg = sig[: n_segs * fft_size].reshape(n_segs, fft_size)
        dc_i = float(np.mean(sig.real))
        dc_q = float(np.mean(sig.imag))
        seg_ac = seg - np.mean(seg, axis=1, keepdims=True)
        rms = float(np.sqrt(np.mean(np.abs(seg_ac) ** 2)))
        peak = float(np.max(np.abs(seg_ac)))
        spec = np.fft.fftshift(np.fft.fft(seg_ac * win[None, :], axis=1), axes=1)
        psd = np.mean(np.abs(spec) ** 2, axis=0)
        psd_db = 10.0 * np.log10(psd + 1e-12)
        # Mask +/- 2 bins around DC when reporting off-DC RF peak
        psd_nodc = psd_db.copy()
        mid = fft_size // 2
        psd_nodc[mid - 2 : mid + 3] = -1e9
        pk_bin = int(np.argmax(psd_nodc))
        pk_off_mhz = (pk_bin - mid) * (fs_mhz / fft_size)
        med_db = float(np.median(psd_db))
        b8 = [round(float(b.mean()), 1) for b in np.array_split(psd_db, 8)]
        res[key] = {
            "dc_i": round(dc_i, 2),
            "dc_q": round(dc_q, 2),
            "ac_rms": round(rms, 2),
            "ac_peak": round(peak, 1),
            "median_psd_db": round(med_db, 1),
            "peak_psd_db": round(float(psd_nodc[pk_bin]), 1),
            "peak_snr_db": round(float(psd_nodc[pk_bin] - med_db), 1),
            "peak_offset_mhz": round(pk_off_mhz, 3),
            "peak_freq_mhz": round(center_mhz + pk_off_mhz, 3) if center_mhz else None,
            "psd_8band_db": b8,
        }
    return res


def main() -> int:
    ap = argparse.ArgumentParser(description="Analyze Sparrow2 N3 raw I/Q capture files.")
    ap.add_argument("files", nargs="+", type=pathlib.Path)
    ap.add_argument("--fs", type=float, default=30.72, help="Sample rate in MSPS (default 30.72)")
    ap.add_argument("--center", type=float, default=0.0, help="Center RF frequency in MHz")
    ap.add_argument("--fft", type=int, default=2048, help="FFT size (default 2048)")
    ap.add_argument("--json", action="store_true", help="Emit JSON output")
    args = ap.parse_args()

    out = [analyze_iq(p, fs_mhz=args.fs, center_mhz=args.center, fft_size=args.fft) for p in args.files]
    if args.json:
        print(json.dumps(out, indent=2))
        return 0
    for r in out:
        print(f"=== {r['file']} ({r['bytes']} B, {r['samples_per_ant']} samp/ant = {r['duration_ms']} ms @ {r['fs_mhz']} MSPS) ===")
        for ant in ("ant2", "ant3"):
            a = r[ant]
            print(
                f"  {ant.upper()}: DC=({a['dc_i']:+6.2f},{a['dc_q']:+6.2f}) RMS={a['ac_rms']:6.2f} pk={a['ac_peak']:6.1f} "
                f"medPSD={a['median_psd_db']:5.1f} dB peak={a['peak_psd_db']:5.1f} dB (+{a['peak_snr_db']:4.1f} dB @ {a['peak_offset_mhz']:+6.2f} MHz)"
            )
            print(f"        8-band PSD: {a['psd_8band_db']}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
