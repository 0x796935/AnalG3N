# Reddit post draft (r/fpv, r/djifpv). Not part of the repo.

Attach: docs/media/banner-v10.png (post image), optionally docs/media/latency-240fps-slowmo.mp4.

---

**Title:**

AnalG3N v10: analog 5.8 GHz on the stock DJI Goggles 3, new decoder, ~52 ms glass-to-glass (open source)

---

**Body:**

For anyone new: **AnalG3N** lets the **DJI Goggles 3 / N3 receive normal 5.8 GHz analog FPV video with their own built-in radio**. No analog module, no AV-in dongle, no soldering. It only receives (the transmit side is blocked in the radio hook) and nothing on the radio is flashed. One button or a reboot puts you back on stock O4.

v10 is a rewrite of the decoder, the part that turns the radio signal into a picture.

**What's new**

- **New decoder.** Line timing comes from a fit over the recent sync pulses (bad ones are thrown out), so one noisy pulse can't tear a line. Colour uses an adaptive 3-line comb filter, and still parts of the image get temporal noise reduction. On a recorded NTSC capture, compared with v9.2 (left vs right in the image): the black-line glitches are gone, the picture is sharper, static walls have about half the noise, and interlace combing is about 3x lower.
- **Faster.** The decoder now uses 16-bit (fp16) NEON maths on the goggles' CPU, so most steps do 8 pixels per instruction instead of 4, split over 3 threads. It takes **8.0 ms per field**, against about 11.4 ms for v9.2. (The first v10 build took 16.2 ms, too slow for 60 fields/s, so video queued up behind it. That's fixed now.)
- **~52 ms glass-to-glass.** I flipped a PC screen between white and black, pointed the drone camera at it, and filmed the screen and the goggle eyepiece at 240 fps. Over 18 flips the eyepiece followed after 11-14 camera frames, which is 46-58 ms. That includes the analog camera, the VTX and the OLED. The slow-mo video in the repo has a counter on each flip, so you can count the frames yourself. For comparison, v9.2 measured about 70 ms, though I filmed that one at 120 fps with a faster-flashing test page, so take the before/after as rough.

**Honest caveats**

- Tested on the **Goggles 3 (fw 01.00.1600)** only. The N3 should run the same decoder, but I haven't tried v10 on one yet. Reports welcome.
- **Dual-antenna mode (ANT2+ANT3 combined) is still hit-and-miss.** When it starts cleanly it now keeps up in real time. On roughly 2 of 3 radio starts it comes up in a slower mode, and the goggles automatically fall back to the best single antenna. The latency numbers above were taken on a single antenna.
- With a strong signal, the goggles' radio still pauses for ~6 ms about 30 times a second. Those gaps are filled and concealed, but you can sometimes spot them.
- 52 ms is not dedicated-analog-goggles territory. After a field has fully arrived, the goggles now need ~5 ms to put it on the panel. I haven't broken down the rest yet (camera, waiting for the whole field, OLED refresh).
- Unofficial tinkering: use at your own risk.

**Code** (GPL-3.0):

- Codeberg (main): https://codeberg.org/yi5/AnalG3N
- GitHub (mirror): https://github.com/0x796935/AnalG3N

The Goggles 3 has a one-click installer, and there's also a RAM-only mode that writes nothing permanent. The README has the before/after images, the latency method and the changelog.

If you try it, tell me your channel, VTX, camera (NTSC/PAL) and how it looks. Recordings of bad cases help most.
