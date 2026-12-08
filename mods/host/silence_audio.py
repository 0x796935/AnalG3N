#!/usr/bin/env python3
"""silence_audio.py — mute the goggles' UI button sounds via resource-redirect.

The stock UI plays /system/etc/audio/<name>.wav (also /etc/audio/) for menu
navigation. This tool writes a short silent 48 kHz stereo PCM WAV and a
resource-redirect rules file mapping the button sounds to it. No /system write.

Examples:
  python3 mods/host/silence_audio.py --out /tmp/odji_audio
  # push silence.wav + audio.conf to /data/local/tmp/odji/
  # preload resource_redirect.so with ODJI_REDIRECT_CONF=/data/local/tmp/odji/audio.conf
"""
from __future__ import annotations

import argparse
import os
import struct
import sys

# Menu/navigation sounds only; warnings (18-23), recording and shooting sounds
# are left audible.
BUTTON_SOUNDS = [
    "2-ButtonAndSelectBox.wav",
    "3-Selector.wav",
    "4-Back.wav",
    "5-SwitchSelectedBox.wav",
    "6-EnterMenu.wav",
    "7-ExitMenu.wav",
    "14-SwitchGear.wav",
    "15-MoveFocus.wav",
    "16-ParentMenu.wav",
    "17-SubMenu.wav",
]
PREFIXES = ("/system/etc/audio/", "/etc/audio/")


def silent_wav(path: str, seconds: float = 0.1,
               rate: int = 48000, channels: int = 2) -> str:
    frames = int(rate * seconds)
    data = b"\x00\x00" * channels * frames
    block = channels * 2
    with open(path, "wb") as f:
        f.write(b"RIFF")
        f.write(struct.pack("<I", 36 + len(data)))
        f.write(b"WAVEfmt ")
        f.write(struct.pack("<IHHIIHH", 16, 1, channels, rate,
                            rate * block, block, 16))
        f.write(b"data")
        f.write(struct.pack("<I", len(data)))
        f.write(data)
    return path


def rules_text(device_silence: str) -> str:
    lines = ["# silence_audio: mute the UI menu button sounds"]
    for p in PREFIXES:
        for name in BUTTON_SOUNDS:
            lines.append(f"{p}{name}={device_silence}")
    return "\n".join(lines) + "\n"


def write_pack(out: str, device_silence: str) -> tuple[str, str]:
    os.makedirs(out, exist_ok=True)
    wav = silent_wav(os.path.join(out, "silence.wav"))
    conf = os.path.join(out, "audio.conf")
    with open(conf, "w", encoding="utf-8") as f:
        f.write(rules_text(device_silence))
    return wav, conf


def _self_test() -> int:
    import tempfile
    out = tempfile.mkdtemp(prefix="odji_audio_")
    wav, conf = write_pack(out, "/data/local/tmp/odji/silence.wav")
    with open(wav, "rb") as f:
        hdr = f.read(44)
    assert hdr[:4] == b"RIFF" and hdr[8:12] == b"WAVE"
    assert hdr[12:16] == b"fmt " and hdr[36:40] == b"data"
    n = len(open(conf, encoding="utf-8").read().strip().splitlines()) - 1
    assert n == len(PREFIXES) * len(BUTTON_SOUNDS), n
    print(f"silence_audio self-test: OK ({n} rules, 48 kHz stereo PCM)")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="mute UI button sounds")
    ap.add_argument("--out", default=".")
    ap.add_argument("--device-silence", default="/data/local/tmp/odji/silence.wav")
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args()
    if a.self_test:
        return _self_test()
    wav, conf = write_pack(a.out, a.device_silence)
    print(f"wrote {wav} and {conf}")
    print("push both to /data/local/tmp/odji/ and preload resource_redirect.so "
          "with ODJI_REDIRECT_CONF=/data/local/tmp/odji/audio.conf")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
