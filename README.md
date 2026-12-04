# T1000LE cyberdeck: keep the LCD and keyboard, add a Raspberry Pi

```
Raspberry Pi 3/4 ──GPIO via SMI + DMA (3.3V, direct)──► PJ7  LCD (640x400 dual-scan STN)
      │                  (clock buffer only if needed)
      │                  + switched 5V, VEE supply, VEE failsafe
      └──USB──► Pico ──► PJ8  keyboard matrix (11 scan x 8 return)
```

- `lcd/`: `t1kfb`, a userspace driver that mirrors `/dev/fb0` to the LCD and
  has test patterns. Two engines:
  - **`smi` (default):** a DMA channel streams a prebuilt frame into the Pi's
    SMI parallel interface, which outputs it at a fixed rate. Refresh is done
    in hardware, with no CPU per line, so interrupts and load don't disturb it.
  - **`bitbang` (fallback):** a busy loop on an isolated core writes the GPIO
    registers, the way [hzeller/rpi-rgb-led-matrix](https://github.com/hzeller/rpi-rgb-led-matrix)
    drives LED panels.
- `keyboard/`: Pico firmware (pico-sdk + TinyUSB). The Pico shows up as a
  standard USB boot keyboard, plus a serial port that logs matrix events.
- `tools/map_keys.py`: press each key when asked; it writes `keyboard/src/keymap.h`.
- `sdl/`: replaces the system SDL 1.2 and SDL 2 with builds that draw into
  `/dev/fb0`, so the packaged `dosbox` and `dosbox-x` run on the LCD with no X
  (section 6).

> **Known:** PVBL (pin 1, thick wire, returning on pin 2) is the backlight's
> **power supply**, not a logic signal. VEE is −22 V.
> **Unverified so far:** the panel timing details (bit order, FP position),
> the exact PVBL voltage (the inverter starts just above 5.2 V), and the exact role
> of CBLON/CBLHI. The driver has flags for the timing details
> (see bring-up below). The panel's part number (sticker on the back of the
> LCD module) would lead to a datasheet that settles them.

---

## 1. LCD hardware

### Signals (PJ7)

| PJ7 | Signal | Meaning (best guess) | Pi GPIO (header pin) |
|---|---|---|---|
| 1 | PVBL | backlight power, starts just above 5.2 V | via backlight switch, enable GPIO 27 (13). **Never direct to GPIO** |
| 2, 6, 10, 17, 22 | GND | | GND |
| 3 | CBLON (active low) | backlight-related, unconfirmed | 5 (29) |
| 4 | CBLHI (active low) | probably brightness select, unconfirmed | 6 (31) |
| 5 | N/C | | |
| 7 | FP | frame pulse | 10 (19) |
| 8 | LP | line latch | 9 (21) |
| 9 | SCP | shift clock | 8 (24) |
| 11–14 | UD0–3 | upper-half data | 16, 17, 18, 19 (36, 11, 12, 35) |
| 15 | LCD5V | panel logic 5V | via 5V switch, enable GPIO 13 (33) |
| 16 | LCDVEE | panel bias voltage | via VEE supply, enable GPIO 12 (32) |
| 18–21 | LD0–3 | lower-half data | 20, 21, 22, 23 (38, 40, 15, 16) |

Pins are defined in `lcd/pins.h`. For the SMI engine, the 8 data lines plus
SCP, LP and FP must be on GPIO 8–23 (SMI data bits), in any order. The power
and backlight enables can be anywhere in GPIO 0–31. Both engines use the same
wiring.

### Rewiring from the earlier bit-bang layout

Only the three timing wires move. Keep their series resistors with them.

| Signal | PJ7 | Was (GPIO / header) | Now (GPIO / header) |
|---|---|---|---|
| SCP | 9 | 24 / 18 | **8 / 24** |
| LP | 8 | 25 / 22 | **9 / 21** |
| FP | 7 | 26 / 37 | **10 / 19** |

FP also feeds the 74HCT123 VEE failsafe, so move that wire too.

### Wiring by Pi header pin

| Header | GPIO | Signal | Goes to |
|---|---|---|---|
| 2 / 4 | 5V | 5V supply | 5V switch input (→ PJ7-15), VEE supply input, (PVBL needs its own ~5.5–6 V supply, see Backlight) |
| 6 | GND | GND | PJ7-2 |
| 9 | GND | GND | PJ7-6 |
| 11 | 17 | UD1 | PJ7-12 |
| 12 | 18 | UD2 | PJ7-13 |
| 13 | 27 | BL_EN | backlight switch (NPN base via 1k) → switched supply to PJ7-1 (PVBL). **Not direct to PJ7-1** |
| 14 | GND | GND | PJ7-10 |
| 15 | 22 | LD2 | PJ7-20 |
| 16 | 23 | LD3 | PJ7-21 |
| 19 | 10 | FP | PJ7-7, and the 74HCT123 failsafe input |
| 20 | GND | GND | PJ7-17 |
| 21 | 9 | LP | PJ7-8 (via 33–100 Ω) |
| 24 | 8 | SCP | PJ7-9 (via 33–100 Ω) |
| 25 | GND | GND | PJ7-22 |
| 29 | 5 | CBLON | PJ7-3 |
| 31 | 6 | CBLHI | PJ7-4 |
| 32 | 12 | VEE_EN | VEE supply enable (through the failsafe AND) → VEE out to PJ7-16 |
| 33 | 13 | LCD5V_EN | 5V switch (NPN base via 1k) → switched 5V to PJ7-15 |
| 35 | 19 | UD3 | PJ7-14 |
| 36 | 16 | UD0 | PJ7-11 |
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
   - **The inverter starts just above 5.2 V** (measured on the bench). At
     5.0 V it only drew about 60 mA and didn't start. The Pi's 5 V rail,
     minus the switch's drop, is not enough, so feed the switch from a
     small adjustable boost converter (MT3608 or similar) set to about
     5.5–6 V. That leaves margin for the drop without stressing the
     inverter; measure the current it draws once lit and size the
     converter for at least twice that.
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

**SMI engine (default):**
- **Leave SPI off.** SMI uses GPIO 8–23, and SPI0 uses GPIO 8–11. It's off
  by default; make sure `/boot/firmware/config.txt` has no
  `dtparam=spi=on`. Also don't load `dtoverlay=smi` (the kernel SMI driver);
  `t1kfb` drives SMI directly.
- **No core isolation needed.** Remove `isolcpus`, `nohz_full`, `rcu_nocbs`
  and `irqaffinity` from `cmdline.txt`, and skip `--rt` and the
  `sched_rt_runtime_us` change. Keep `force_turbo=1` until the SMI timing
  is confirmed stable.
- **Runs as root.** It maps `/dev/mem` and allocates GPU memory through
  `/dev/vcio`.
- **DMA channel 10** is the default (the same one rpi_ws281x uses as safe).
  If startup reports a DMA error, try another with `--dma-chan`.
- **Frame buffer:** to show `/dev/fb0` at 640×400, see the framebuffer notes
  below.

**Bitbang engine (`--engine bitbang`)** additionally needs core 3 isolated.
Add to the end of the single line in `/boot/firmware/cmdline.txt`:

```
isolcpus=3 rcu_nocbs=3 irqaffinity=0-2
```

and run with `--rt` after `sudo sysctl kernel.sched_rt_runtime_us=-1`.

**Framebuffer size:** `video=HDMI-A-1:640x400@70D` in `cmdline.txt` forces a
640×400 framebuffer with KMS. If that falls back to another size, the legacy
framebuffer is more reliable: comment out `dtoverlay=vc4-kms-v3d` in
`config.txt` and add `hdmi_force_hotplug=1`, `framebuffer_width=640` and
`framebuffer_height=400`. Either way you get an 80×25 text console with the
default 8×16 font. Check with `fbset`. If the size differs, `--fb-offset` and
`--fb-scale` pick the region to show.

Build and run on the Pi:

```bash
cd lcd && make && sudo ./t1kfb --help
```

`/dev/fb0` shows the text console. It also works for X11 using the `fbdev`
driver (`xserver-xorg-video-fbdev`). Wayland compositors render outside
`/dev/fb0`, so they won't appear yet. That would need a DRM capture source.

Run at boot once everything works: `sudo make install && sudo systemctl enable --now t1kfb`.
Put your options (such as `--dither`) in the `ExecStart=` line of
`lcd/t1kfb.service` before installing.

The service starts as early as systemd allows (`DefaultDependencies=no`,
part of `sysinit.target`), not after the rest of the system. Everything it
needs (`/dev/fb0`, `/dev/gpiomem`, `/dev/vcio`) already exists at that point.
The framebuffer has been collecting kernel messages since boot, so they appear
as soon as the panel lights up. Before that, only the firmware and the kernel
are running, about 3-5 s on a Pi 3, and nothing can drive the panel yet.
`systemd-analyze critical-chain t1kfb.service` shows when it started.

**Inverting colours or switching dithering while it runs:** `make install`
also installs `t1kfb-invert` and `t1kfb-dither`:

```bash
sudo t1kfb-invert toggle
```

```bash
sudo t1kfb-dither toggle
```

Both take `on`, `off`, `toggle` and `status`. The driver picks the change up
within half a second, with no restart, and the choice survives reboots. They
work by creating or removing `/etc/t1kfb/invert` and `/etc/t1kfb/dither`,
which `t1kfb` checks; each flag flips whatever `--invert` / `--dither` say on
the command line. Use `--invert-file` / `--dither-file` to change those paths,
or pass `""` to turn the check off.

## 4. LCD bring-up procedure

Go step by step. Stop at the first thing that looks wrong.

1. **Scope or meter only, no panel.** Run `sudo ./t1kfb --no-vee --stats`.
   - **SMI engine:** the startup line prints the tick length, the SCP
     frequency, the actual refresh rate, and how much of each line the shift
     uses. With the defaults (200 ns tick, 2 ticks per clock) that's SCP
     2.5 MHz and 70 Hz. If your meter has a frequency mode, FP (PJ7-7)
     should read the printed fps and LP the fps × 200. That confirms the SMI
     clock is what the driver assumes.
   - **Bitbang engine:** SCP about 2.2 MHz in bursts, LP 14 kHz, FP 70 Hz,
     and "overruns 0" in the stats.

   If SCP edges ring or look rounded at the panel end of the ribbon, add the
   series resistors and/or slow it down: `--smi-tick-ns` (SMI) or
   `--slowdown` (bitbang).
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
   | Smeared, shifted or jittering rows | slow the clock: `--fps 60 --smi-tick-ns 230` (SMI) or `--slowdown 16` (bitbang). If that fixes it, the 3.3V clocks are marginal: add series resistors or the clock buffer |
   | Random dark rows (bitbang) | the scan thread was interrupted: see the bitbang setup, or use the SMI engine |
   | Flicker | raise `--fps` |
   | SMI: horizontal stripes only while playing video or under load | the DMA can't keep the SMI fed through bus contention, so some lines get stretched and show darker. `--stats` measures the real frame rate (it pauses updates for half a second every 5 s to do it); below the nominal rate confirms it. The defaults (`--smi-clock-ticks 2 --smi-tick-ns 200`) already halve the data rate compared with 3 × 100 ns, which fixed it on a Pi 3B; if it comes back, lower `--fps` |
   | SMI: "shifting it takes ... ticks" error at startup | the clock is too slow for that refresh rate: lower `--smi-tick-ns` or `--fps` |

   **SMI speed tuning:** `--smi-tick-ns` sets the SCP speed. By default a
   clock is 2 ticks of 200 ns: data changes on the SCP rising edge and the
   panel latches on the falling edge (confirmed on the T1000LE panel). That
   sends half the DMA traffic of `--smi-clock-ticks 3 --smi-tick-ns 100`
   (setup/high/hold), which striped under video load on a Pi 3B because the
   DMA fell behind. Every tick is a 16-bit word, so a longer tick means less
   bus traffic; keep the shift within the line (the startup line shows the
   percentage).
   | Panel shows nothing but timing is right | check VEE is actually reaching PJ7-16 |
   | Image readable but no backlight | `--backlight high`; check the inverter's power |

   There is no AC ("M") signal on the connector, so the panel must generate
   it internally. The driver turns the backlight (PVBL) on together with VEE,
   after the warm-up frames, and off first on shutdown.
5. **Real output.** Run `sudo ./t1kfb --source fb --dither`. For DOS
   programs, see section 6.

Other test patterns: `checker`, `border`, `halves`, `hlines`, `vlines`,
`diag`, `grey` (dither levels in 17 bands, to check how the panel shows
dithering), `all`, `none`. `--source pbm:image.pbm` shows a 1-bit image.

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

## 6. DOSBox (and other SDL programs) on the LCD, no X

`t1kfb --source fb` mirrors `/dev/fb0`, so a program only has to draw there.
The distro's SDL libraries don't:

- The packaged `dosbox` uses SDL 1.2. On newer Raspberry Pi OS that's
  sdl12-compat, which runs on SDL 2.
- SDL 2 (used by the packaged `dosbox-x`) draws through KMS/DRM, which
  bypasses `/dev/fb0`. Its DirectFB driver can draw to `/dev/fb0`, but
  distro builds leave it out.

`sudo make install` in `sdl/` replaces the system libraries with builds
that do:

- SDL 1.2 with only its `fbcon` driver, which draws to `/dev/fb0` and reads
  the keyboard from the console.
- SDL 2 with only its DirectFB driver, using DirectFB's fbdev backend. It
  uses the distro's `libdirectfb-dev` if there is one. Newer releases
  dropped DirectFB, so otherwise it builds
  [DirectFB2](https://github.com/directfb2/DirectFB2), the maintained fork,
  and installs it under `/usr/local`. Building DirectFB2 needs its
  `fluxcomp` tool, which is built too and stays in the build tree.

Both leave out X11, Wayland and KMS, so after this every SDL program on the
Pi draws to the framebuffer, with nothing to configure per program.

How it replaces them: each library goes into the system library directory
(`/usr/lib/aarch64-linux-gnu` or similar) as, for example,
`libSDL2-2.0.so.99.0.0`. `ldconfig` points `libSDL2-2.0.so.0` at the
highest version, which is ours. Nothing from the packages is deleted, and
apt upgrades of SDL keep ours because their `ldconfig` run picks it again.
The install checks that both links point at the new files.

On the Pi:

```bash
sudo apt install dosbox dosbox-x
```

```bash
cd sdl && sudo make install
```

It installs the build dependencies, fetches and builds both libraries, and
replaces the system ones. Run it again any time to reinstall; it only
rebuilds what changed. `make clean` forces a full rebuild, and
`sudo make uninstall` goes back to the distro's libraries.

Create `~/dos` and put your DOS programs there. Then, from the Pi's own
console, typing on the T1000LE keyboard:

```bash
dosbox -conf ~/t1100le/sdl/t1k-dosbox.conf
```

(adjust the path to where this repo is), or the same with `dosbox-x`.
[`sdl/t1k-dosbox.conf`](sdl/t1k-dosbox.conf) mounts `~/dos` as `C:`. You
can also copy its settings into your own `~/.dosbox` config.

- **Run it from the console, not over SSH.** The keyboard is read from the
  active virtual terminal. From SSH, start it on the console with
  `sudo openvt -s -w -- dosbox ...`. That runs as root, so `~/dos` is then
  `/root/dos`.
- **Permissions:** a normal user needs the `video` group for `/dev/fb0`.
  DirectFB (SDL 2) also reads the keyboard from `/dev/input`, which needs the
  `input` group. The default user on Raspberry Pi OS has both.
- **Settings in `t1k-dosbox.conf`:**
  - The framebuffer has to be 640×400 (section 3), and
    `fullresolution=640x400` must match `fbset`.
  - `scaler=normal2x` doubles 320×200 games to exactly 640×400.
  - If a mode is cropped or the program exits with a video mode error, try
    `machine=ega`, which every mode fits. Games that need VGA won't run
    there.
- **Speed:** on 64-bit Raspberry Pi OS the packaged `dosbox` (0.74) has no
  dynamic CPU core for AArch64, so heavier games are slow. Try `dosbox-x`
  for those.
- **DirectFB options** (mode, depth, and so on) go in `directfbrc`:
  `/etc/directfbrc` for the distro's DirectFB, `/usr/local/etc/directfbrc`
  for DirectFB2. The install writes both from `sdl/directfbrc`, unless they
  already exist. `system=fbdev` matters: without it DirectFB2 draws through
  DRM/KMS when it can, which `t1kfb` can't see.
- **"No available video device" from an SDL 1.2 program** means it couldn't
  open `/dev/fb0` for writing (check `ls -l /dev/fb0` and that you're in the
  `video` group), or the library in use isn't ours (check with
  `ldd $(command -v dosbox) | grep SDL`).
- **Grey levels:** most games use colour. On the 1-bit panel, start `t1kfb`
  with `--dither`, or tune `--threshold`. Dithering applies only to smooth
  areas: next to a brightness jump larger than `--dither-edge` (default 48)
  the plain threshold is used, so text and lines stay sharp. Raise it if
  shaded graphics come out with too-hard outlines; `0` dithers everything,
  which on the STN panel breaks up thin text. The default 4x4 pattern
  (`--dither-matrix balanced`) puts the same number of dots in every row at
  every grey level. Classic Bayer (`--dither-matrix bayer`) leaves some
  levels with full rows next to empty ones, and the STN panel shows that as
  horizontal stripes.
- **More grey levels (FRC):** `--frc` (SMI engine) adds greys over time, the
  way monochrome LCD controllers of the era did. The panel itself is strictly
  1 bit per pixel per frame; with `--frc` it is shown 4 frames in turn, and
  its slow response blends them. Each frame is still a row-balanced dither
  (no stripes, and large areas don't flicker as a whole), and each pixel
  takes its turn through the pattern, so greys look smoother and there are
  65 levels instead of 17. Text and edges stay sharp as with `--dither`, and
  `t1kfb-dither` still turns it all on and off. `test:grey` shows 65 bands
  with `--frc`. Cost: each image change writes 4 frames to GPU memory
  instead of 1, more bus traffic during video; `--stats` shows whether the
  refresh still keeps up. A weak VEE also washes out
  dithering first: the panel needs the full −22 V under load (check with
  `test:grey`). `t1kfb` keeps up if a program
  switches the framebuffer to 8 bpp (palette) or another depth while it
  runs; the log shows each mode change.
- **Lag:** `t1kfb` samples the framebuffer 30 times a second. For games,
  `--conv-hz 60` is smoother, at the cost of more CPU.
