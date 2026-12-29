# Raspberry Pi Pico Atari Lynx emulator for MURMULATOR devboard

[MURMULATOR](https://github.com/AlexEkb4ever/MURMULATOR_classical_scheme) devboard 
Murmulator devboard have MicroSD card slot, PS/2 keyboard input and VGA output


Based on Handy (the Atari Lynx emulator of K. Wilkins).

# pico-launcher

The file browser and the SD, keyboard and gamepad services come from the
`launcher` submodule (pico-launcher Common), as in the Game Boy, WonderSwan,
Gamate, Supervision, NES and SMS emulators. Initialize it before building:

```
git submodule update --init launcher
```

Configure then checks out the current pico-launcher `main` in `launcher/`
(CMake option `LAUNCHER_FOLLOW_MAIN`, ON by default), so a launcher change
needs no new submodule revision here. Without network or with local changes
in `launcher/` the build uses what is checked out; `-DLAUNCHER_FOLLOW_MAIN=OFF`
builds the recorded revision (release builds).

A `.uf2` chosen in the browser is flashed by the launcher. When the launcher
started this firmware, it gets control at once. Otherwise (Lynx flashed by
BOOTSEL) the copy of the launcher inside this firmware is used: every build
for RP2040 and RP2350 carries one for its board and video. It stays in the
lower flash; only when a `.uf2` is chosen is it copied to the top 256 KB,
where it flashes the `.uf2`. Starting Lynx writes nothing there (as pico-nes).

What is already in the top flash is found first:

| Top flash | What happens |
| --- | --- |
| empty | the launcher is copied |
| the launcher | it is updated if it differs |
| Murmulator OS / MOS2 | it is kept; run the `.uf2` from the OS or by BOOTSEL |
| something else | Lynx asks; without a "Yes" nothing is written |

The `m1p2launcher` build carries no launcher: it is made to be started by one.
"Return to launcher" is offered only when a launcher started this firmware.

A cartridge in flash never reaches the last 260 KB of the chip (the launcher
or Murmulator OS and the sector below it): the size of the chip is read from
its JEDEC ID, an unknown one counts as 2 MB.

Boards: Murmulator 1.x and 2.0 (RP2040, RP2350), Olimex RP2040-PICO-PC
(PCp1, PCp2) and Waveshare RP2350-PiZero (z0p2, HDMI). Video: VGA, HDMI,
TV-SOFT, TV, TFT. The version is set once, `PICO_LYNX_VERSION` in
`CMakeLists.txt`.

# Builds

A release has a file for every line of this table and every video and sound
output in it: `<prefix>-lynx-<video>-<sound>-<version>.uf2`.

| Prefix | Board | Chip | Video | Sound |
|---|---|---|---|---|
| `m1p1` | Murmulator 1.x | RP2040 | HDMI, VGA, TV, TV-SOFT, TFT-ST7789, TFT-ILI9341 | I2S, I2S-CS4334, PWM |
| `m1p2` | Murmulator 1.x | RP2350 | the same | I2S, I2S-CS4334, PWM |
| `m2p1` | Murmulator 2.0 | RP2040 | HDMI, VGA, TFT-ST7789, TFT-ILI9341 | I2S, I2S-CS4334, PWM |
| `m2p2` | Murmulator 2.0 | RP2350 | the same | I2S, I2S-CS4334, PWM |
| `PCp1` | Olimex RP2040-PICO-PC | RP2040 | HDMI | PWM |
| `PCp2` | Olimex RP2040-PICO-PC | RP2350 | HDMI | PWM |
| `z0p2` | Waveshare RP2350-PiZero | RP2350B | HDMI | I2S, I2S-CS4334, PWM |

- I2S: TDA1387, PCM5102A. I2S-CS4334: a DAC with a master clock (CS4334,
  CS4344), it gets the clock on the BCLK pin. PWM: no DAC.
- `.m1p2` and `.m2p2` files (RP2350, I2S and PWM) are for m1p2-launcher, which
  starts them at 0x10010000; do not flash them by BOOTSEL.
- One build is chosen by the `set(...)` lines of `CMakeLists.txt`,
  `PICO_BOARD` and `PICO_PLATFORM`; releases use the recorded launcher
  revision (`-DLAUNCHER_FOLLOW_MAIN=OFF`).

# TODO

Not in the releases:

- Murmulator 2.0 with TV and TV-SOFT: these builds compile, but the picture
  goes to the pins of Murmulator 1.x (`TV_BASE_PIN` is 6 in `drivers/tv/tv.h`
  and `drivers/tv-software/tv-software.h`). Here GPIO 6..11 are the SD card,
  the PSRAM and the sound, the video connector is on 12..19. pico-launcher has
  the same constant, so the launcher inside the firmware needs the fix too.
- Olimex RP2040-PICO-PC with VGA, TV, TV-SOFT and TFT: they do not build,
  pico-launcher has only HDMI for this board.
- Waveshare RP2350-PiZero with VGA, TV, TV-SOFT and TFT: the board has only an
  HDMI connector. `CMakeLists.txt` makes an HDMI build of the first three, and
  the board file has no pins for a TFT.

To do in `CMakeLists.txt`: the second `set(I2S ON)` also acts on the PICO-PC,
whose audio jack is PWM; for that board it has to be commented out.

# Controls

NES/Dendy/SNES gamepads (either port), USB gamepads (XInput, DualShock 4 /
DualSense, HID pads) and the murmulator I2C joysticks on the NES connector
are read by Common.

| Gamepad / keyboard | Action |
|---|---|
| D-pad, arrows, W A S D, NumPad | D-pad |
| A / B, Z O NumPad 0 / X P NumPad . | A / B (Swap AB in the menu) |
| START, Enter, NumPad Enter | OPTION 2 |
| SELECT, Backspace, Esc, NumPad + | OPTION 1 |
| Space, Pause | PAUSE |
| START + SELECT, Enter + Backspace | Menu |
| START + DOWN / START + UP | Quick save / load (current slot) |
| Ctrl + F1..F8 / Alt + F1..F8 | Save / load slot 1..8 |
| F10 | Game -> browser -> settings -> game |
| Ctrl + Home | Restart with the firmware's clocks (also: SELECT held at power-on) |
| Ctrl + Alt + Del | Reboot |

## File browser (pico-launcher Common)

| Key / button | Action |
|---|---|
| Enter / START | Open folder / run cartridge (`.lnx`, `.lyx`, `.o`, `.com`) |
| R / P | Record / play the input of the cartridge under the cursor |
| SELECT / Backspace / Esc | Back to the previous cartridge |
| Pad B / X | Demo of this folder |
| F10 / START + SELECT | Settings |
| F1 | Help (more keys) |

## Menu (the murmHandheld order)
Return to game, Save state, Load state, Reset to ROM select, Start recording
game, Play recording game, Demo time / name OSD / timer OSD, Start Demo, the
settings (Swap AB, Rotation of the running cartridge, TV system and colours
on TV-SOFT, Screen, Backplane and Skin on RP2350, Gray lines / level on VGA
and HDMI, VGA flash line/frame, Overclocking with the clocks in use),
Hard Reset (Return to launcher when the launcher started this firmware) last.
Items that need a running cartridge are grey without it. From the browser,
Start / Play recording use the cartridge under the cursor.

## Picture
The Lynx colours are shown as they are (4 bits per channel): a frame is
drawn with the pens of its palettes, up to 6 palettes when a game changes
them during the frame, and is shown whole in the vertical blank (three frame
buffers). VGA, HDMI and TV-SOFT: Screen 2x (320x204), 3x (480x306) or Full
(4x, 640x408), the aspect kept. TFT and TV: 2x.

Vertical games (Klax, Gauntlet, Raiden, NFL Football, Lexis, Centipede) are
turned upright, together with the D-pad: 2x (204x320) or 3x (306x480, also
for Full), 1.5x (153x240) on TFT and TV; the backplane is turned too.
"Rotation: Auto" knows them by the CRC32 of the cartridge and else takes the
rotation of the `.lnx` header; OFF, Left (counter-clockwise) and Right
(clockwise) are for the running cartridge, another one starts with Auto.

## Backplane (RP2350)
On RP2350 builds with VGA, HDMI or TV-SOFT a picture of a handheld is drawn
around the game at 2x and 3x ("Backplane: ON"; Full has none; RP2040 has no
RAM for its cells). The files have the format of the backplanes of
pico-gameboy, with the Lynx game windows (`.lxbp`: magic `LXBP`, the same layout as `.gbbp`; the
window is 160x102 cells from row 69 at 2x and 240x153 cells from row 43 at
3x, centred): `tools/make_lxbp.py` makes one from any picture, as
`make_gbbp.py` of pico-gameboy (see its tools README). The built-in one
(`sd-card/LYNX/lynx-black.lxbp`, packed into the firmware at build time with
Python 3) is a Lynx II, the front as far as it fits around the game at 2x
and the panel around the screen at 3x; `tools/make_lynx_backplane.py` draws
the two pictures. A `.lxbp` selected in the browser is copied to
`/.config/lynx/backplane.lxbp` and becomes "Skin: CUSTOM"; delete that file to
have the built-in one only.

Around a vertical game it is the same Lynx held upright
(`drivers/graphics/lynx-black-vertical.lxbp`; the windows are 102x160 cells
from row 40 at 2x and 153x240 at 3x), turned by 180 degrees for the games held
the other way. "Skin: CUSTOM" has it too: a file has the horizontal windows
only.

## Cartridges
`.lnx` images (and the headerless `.lyx`), `.o` / `.com` homebrew. On an
RP2350 board with a QSPI PSRAM the cartridge is loaded there: no wait for the
flash to be erased, no wear. It is gone after power off or a reset, so the
browser then has no "previous" cartridge. Without a PSRAM it goes to the
flash after the firmware and stays there after power off. The window of the
loader names the one in use. The PSRAM is looked for at start on GPIO 19
(Murmulator 1.x) or GPIO 8 (Murmulator 2.0, Olimex, PiZero), on RP2350B on
GPIO 47.

The EEPROM of a cartridge (its type from the `.lnx` header) is kept in
`/.config/lynx/<cartridge>.eep`: written once the game changed it, when the
menu or the browser opens and every 5 seconds (not during the Demo or a
replay).

## Files
Everything of the emulator is in `/.config/lynx/` on the SD card: save
states (`<cartridge>.save`, `<cartridge>_<slot>.save`), the EEPROM of the
cartridges (`<cartridge>.eep`), the settings
(`<platform>/<video>/emulator.cfg`, with `clocks.cfg`), the installed
backplane (`backplane.lxbp`) and the recordings
(`replay/<cartridge>.lxr`). States and Swap AB of older versions
(`\LYNX\*.save`, `\LYNX\emulator.cfg`) are still read.

## Recording and Demo
A recording is the input of the buttons from the cartridge's reset. A save
state keeps the movie position: loading it during recording continues the
movie from there. Demo plays the cartridges of a folder one after another
for the "Demo time", with the name and the time left on screen.

## Overclocking
Menu -> Overclocking: CPU clock, voltage (RP2350), flash speed and PSRAM
speed (when there is one, else "PSRAM: not found"), applied at once and saved
when they work. The menu item shows the CPU and flash clocks in use. The
default is 252 MHz.

## Activity LED
The built-in LED is on only while the SD card is accessed or the flash is
erased/programmed; reads through XIP leave it off.
