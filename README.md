# T1000LE cyberdeck: keep the LCD and keyboard, add a Raspberry Pi 4

```
Raspberry Pi 4 ──GPIO (3.3V, direct)──► PJ7  LCD (640x400 dual-scan STN)
      │                  (clock buffer only if needed)
      │                  + switched 5V, VEE supply, VEE failsafe
      └──USB──► Pico ──► PJ8  keyboard matrix (11 scan x 8 return)
```

- `lcd/`: `t1kfb`, a userspace driver that bit-bangs the panel from Pi GPIO,
  the same way [hzeller/rpi-rgb-led-matrix](https://github.com/hzeller/rpi-rgb-led-matrix)
  drives LED panels. It mirrors `/dev/fb0` to the LCD and has test patterns.
- `keyboard/`: Pico firmware (pico-sdk + TinyUSB). The Pico shows up as a
  standard USB boot keyboard, plus a serial port that logs matrix events.
- `tools/map_keys.py`: press each key when asked; it writes `keyboard/src/keymap.h`.

> **Known:** PVBL (pin 1, thick wire, returning on pin 2) is the backlight's
> **power supply**, not a logic signal. VEE is −22 V.
> **Unverified so far:** the panel timing details (bit order, FP position),
> the voltage PVBL needs (5V did not start the inverter), and the exact role
> of CBLON/CBLHI. The driver has flags for the timing details
> (see bring-up below). The panel's part number (sticker on the back of the
> LCD module) would lead to a datasheet that settles them.

---

## 1. LCD hardware

### Signals (PJ7)

| PJ7 | Signal | Meaning (best guess) | Pi GPIO (header pin) |
|---|---|---|---|
| 1 | PVBL | backlight power (voltage unconfirmed) | via backlight switch, enable GPIO 27 (13). **Never direct to GPIO** |
| 2, 6, 10, 17, 22 | GND | | GND |
| 3 | CBLON (active low) | backlight-related, unconfirmed | 5 (29) |
| 4 | CBLHI (active low) | probably brightness select, unconfirmed | 6 (31) |
| 5 | N/C | | |
| 7 | FP | frame pulse | 26 (37) |
| 8 | LP | line latch | 25 (22) |
| 9 | SCP | shift clock | 24 (18) |
| 11–14 | UD0–3 | upper-half data | 16, 17, 18, 19 (36, 11, 12, 35) |
| 15 | LCD5V | panel logic 5V | via 5V switch, enable GPIO 13 (33) |
| 16 | LCDVEE | panel bias voltage | via VEE supply, enable GPIO 12 (32) |
| 18–21 | LD0–3 | lower-half data | 20, 21, 22, 23 (38, 40, 15, 16) |

Pins are defined in `lcd/pins.h`. All must stay in GPIO 0–31.

### Wiring by Pi header pin

| Header | GPIO | Signal | Goes to |
|---|---|---|---|
| 2 / 4 | 5V | 5V supply | 5V switch input (→ PJ7-15), VEE supply input, backlight switch input if PVBL turns out to be 5V |
| 6 | GND | GND | PJ7-2 |
| 9 | GND | GND | PJ7-6 |
| 11 | 17 | UD1 | PJ7-12 |
| 12 | 18 | UD2 | PJ7-13 |
| 13 | 27 | BL_EN | backlight switch (NPN base via 1k) → switched supply to PJ7-1 (PVBL). **Not direct to PJ7-1** |
| 14 | GND | GND | PJ7-10 |
| 15 | 22 | LD2 | PJ7-20 |
| 16 | 23 | LD3 | PJ7-21 |
| 18 | 24 | SCP | PJ7-9 (via 33–100 Ω) |
| 20 | GND | GND | PJ7-17 |
| 22 | 25 | LP | PJ7-8 (via 33–100 Ω) |
| 25 | GND | GND | PJ7-22 |
| 29 | 5 | CBLON | PJ7-3 |
| 31 | 6 | CBLHI | PJ7-4 |
| 32 | 12 | VEE_EN | VEE supply enable (through the failsafe AND) → VEE out to PJ7-16 |
| 33 | 13 | LCD5V_EN | 5V switch (NPN base via 1k) → switched 5V to PJ7-15 |
| 35 | 19 | UD3 | PJ7-14 |
| 36 | 16 | UD0 | PJ7-11 |
| 37 | 26 | FP | PJ7-7, and the 74HCT123 failsafe input |
| 38 | 20 | LD0 | PJ7-18 |
| 40 | 21 | LD1 | PJ7-19 |

PJ7-5 is not connected. The VEE supply's ground and the 5V switch also share
the common ground.

### Adapter board

1. **Logic levels: try direct first.** The panel is 5V logic driven from
   3.3V GPIO. That is out of spec on paper: 5V CMOS inputs are usually only
   guaranteed to read high from 3.5–4.0V. In practice they switch around
   2.5V, so it will very likely work.
   - It's also harmless: every PJ7 signal goes from the Pi to the panel, and
     3.3V can't damage a 5V input.
   - Put a **33–100 Ω series resistor** at the Pi end of SCP and LP to tame
     ringing on the ribbon.
   - If the image is unstable (smeared or shifted rows, jitter), buffer just
     the clocks SCP, LP and FP with one **74AHCT125** (or a 74AHCT1G125 per
     line), powered from the switched LCD 5V. Use AHCT so the inputs stay
     3.3V-safe while the chip is unpowered.
   - Data errors only cause stray pixels. Buffer the data lines too (two
     74AHCT245, DIR high, /OE low) only if the clock buffer isn't enough.
   - To know for sure, read the part number on the column driver chips (on
     the panel PCB, where UD/LD go). Their datasheet gives the real
     input-high threshold.
   - **Don't hot-plug the ribbon while the driver runs.** With 5V off, a high
     GPIO back-powers the panel through its input protection diodes. The
     driver avoids this at startup by holding every line low until the 5V
     switch is on.
2. **Switched 5V.** P-MOSFET high-side switch (for example AO3401) with a 10k
   gate pull-up to 5V and an NPN (2N3904, 1k base resistor) from GPIO 13.
   GPIO high turns the panel on.
3. **VEE = −22 V.** The mainboard generated this, so you need your own supply.
   - Use an adjustable inverting DC-DC (MC34063-style or a small module) with
     an enable input. Make it adjustable around −22 V, roughly −18 to −24 V:
     VEE is the contrast control, and the best value shifts with temperature.
   - At first power-up, start a few volts short of −22 V (around −18 V) and
     approach it while watching the image.
   - Check the polarity twice before connecting the panel.
4. **VEE failsafe (strongly recommended).** STN panels are damaged by DC
   across the liquid crystal. That is what happens if VEE stays on while the
   clocks stop (for example, the Pi hangs or the driver crashes).
   - Feed FP into a **74HCT123** retriggerable one-shot (B input; A = GND;
     /CLR = 5V). Use the HCT version: its TTL input threshold accepts 3.3V
     from the Pi. R = 100k and C = 1µF gives about 45 ms.
   - AND its Q output with GPIO 12 (74HCT08, or two transistors in series) to
     drive the VEE enable.
   - At 70 Hz, FP arrives every 14 ms. If it stops for more than about 45 ms,
     VEE is cut in hardware.
5. **Backlight.** PVBL (PJ7-1) powers the backlight inverter in the lid, with
   PJ7-2 as its return. CBLON/CBLHI are probably the inverter's on and
   brightness controls.
   - Switch PVBL with a second P-MOSFET high-side switch, built like the
     LCD5V one, with its NPN driven from GPIO 27. Never connect PJ7-1 to a
     GPIO: a pin can't supply the inverter's current.
   - The voltage is still unknown. 5V drew only about 60 mA in total with
     every CBLON/CBLHI combination, so the inverter didn't start. Check the
     manual's power-supply table, or the inverter's capacitor ratings and
     chip part number, before trying anything higher. If it needs more than
     5V, add a boost converter in front of the switch.
   - If the inverter or lamp is dead, a white LED backlight cut to size
     (5V, dimmable from GPIO 27 with PWM) is a simpler replacement.

## 2. Keyboard hardware (PJ8 → Pico)

| PJ8 | Signal | Pico GPIO |
|---|---|---|
| 1–11 | KBSC0–10 | GP0–GP10 |
| 12–19 | KBRTN0–7 | GP11–GP18 |
| 20 | N/C | |

The matrix is passive, so no level shifting is needed. You'll want an FFC/FPC
breakout that matches the ribbon's pitch (measure it, probably 1.0 or 1.25 mm).
Pins are defined in `keyboard/src/matrix_pins.h`.

## 3. Raspberry Pi setup

Add to the end of the single line in `/boot/firmware/cmdline.txt`:

```
isolcpus=3 nohz_full=3 rcu_nocbs=3 video=HDMI-A-1:640x400@70D
```

- `isolcpus` and friends keep Linux off core 3, so the scan thread runs
  undisturbed.
- `video=...D` forces a 640×400 framebuffer even with no monitor attached.
  That gives an 80×25 text console with the default 8×16 font. Check the
  result with `fbset`. If you end up with a different size, `--fb-offset`
  and `--fb-scale` pick the region to show.

Build and run on the Pi:

```bash
cd lcd && make && sudo ./t1kfb --help
```

`/dev/fb0` shows the text console. It also works for X11 using the `fbdev`
driver (`xserver-xorg-video-fbdev`). Wayland compositors render outside
`/dev/fb0`, so they won't appear yet. That would need a DRM capture source.

Run at boot once everything works: `sudo make install && sudo systemctl enable --now t1kfb`.

## 4. LCD bring-up procedure

Go step by step. Stop at the first thing that looks wrong.

1. **Scope only, no panel.** Run `sudo ./t1kfb --no-vee --stats` and check:
   - SCP, about 2.2 MHz in bursts
   - LP, 14 kHz
   - FP, 70 Hz
   - "overruns 0" in the stats

   If SCP edges ring or look rounded at the panel end of the ribbon, add the
   series resistors and/or raise `--slowdown`.
2. **Panel connected, VEE supply disconnected.** Check that the logic current
   on LCD5V is sane: a few tens of mA.
3. **Connect VEE at minimal magnitude.** Run `sudo ./t1kfb --source test:calib`
   and slowly turn the VEE magnitude up until the image appears.
4. **Tune with the calib pattern** (border, solid top-left block, centre
   cross, thin diagonals):

   | Symptom | Fix |
   |---|---|
   | Diagonals look jagged or broken every 4 pixels | `--lsb-first` |
   | Image is shifted vertically by a line or wrapped | `--fp-line 1` (or 199) |
   | Dark and clear are swapped | `--invert` |
   | Upper and lower halves look swapped | `test:halves` shows which half is which; swap UD/LD in `pins.h` |
   | Smeared, shifted or jittering rows | `--slowdown 16`; if that fixes it, the 3.3V clocks are marginal: add series resistors or the clock buffer |
   | Flicker | raise `--fps`, try `--rt` |
   | Panel shows nothing but timing is right | check VEE is actually reaching PJ7-16 |
   | Image readable but no backlight | `--backlight high`; check the inverter's power |

   There is no AC ("M") signal on the connector, so the panel must generate
   it internally. The driver turns the backlight (PVBL) on together with VEE,
   after the warm-up frames, and off first on shutdown.
5. **Real output.** Run `sudo ./t1kfb --source fb --dither`.

Other test patterns: `checker`, `border`, `halves`, `hlines`, `vlines`,
`diag`, `all`, `none`. `--source pbm:image.pbm` shows a 1-bit image.

## 5. Keyboard firmware

```bash
export PICO_SDK_PATH=~/pico-sdk          # git clone --recursive https://github.com/raspberrypi/pico-sdk
cd keyboard && mkdir -p build && cd build
cmake ..                                 # add -DPICO_BOARD=pico2 for a Pico 2
make
```

Hold BOOTSEL, plug in the Pico, and copy `t1k_keyboard.uf2` to it. Then map
the keys:

```bash
pip install pyserial
python3 tools/map_keys.py /dev/cu.usbmodem*     # or /dev/ttyACM0 on Linux
```

Rebuild and flash again. Fn combos go in layer 1 of `keymap.h`, edited by
hand.

Any serial terminal on that port shows `down SC3 RTN5`-style events, which
helps when debugging the wiring. Keyboards without diodes can produce
"ghost" keys. The firmware ignores ambiguous 3-key rectangles instead of
reporting phantom keys.
