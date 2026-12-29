# v2.2.11

- Builds: only the `.uf2` and, for I2S, only the TDA1387; `m1p2launcher` (`.m1p2`, `.m2p2`) and `I2S_CS4334` are marked as obsolete. The firmware is that of v2.2.10

# v2.2.10

First release since v2.1.3, for wide testing: builds for every supported board, video and sound output (README, "Builds"). TV and TV-SOFT on Murmulator 2.0 are not in it (README, "TODO").

- A damaged cartridge image can no longer hang the emulator: when its program never starts the display, the menu, the browser and the keys work as in any game, and "No picture: damaged ROM?" is shown after a while
- Nor can a lost program get out of the memory of the Lynx: sprites past its end, a program counter past its end, a loader with a wrong block count and a wrong bank size in the .lnx header
- Sprites without an end and sprite lists closed in a ring are stopped after half a second of the Lynx

# v2.2.9

- HDMI, 3x: the monitor lost the picture. The pixels shared by two colours had more ones than zeros or fewer on the wire; now every one of them is balanced, as in the other modes
- HDMI: the DMA of the picture goes before the cores on the bus; a line at 3x takes less time

# v2.2.8

- HDMI, 3x: every pixel of the Lynx is 3 screen pixels wide; before, they were 4 and 2 in turn and the small letters looked ragged

# v2.2.7

- The backplane around the vertical games too: a Lynx held upright, to the side the game is held (RP2350, 2x and 3x)

# v2.2.6

- RP2350 with a QSPI PSRAM: the cartridges are loaded there, as in pico-nes and pico-gameboy, and not written to the flash; after power off or a reset a cartridge is chosen anew
- Overclocking: the clock and the size of the PSRAM, its speed limit (`psram_freq` in `clocks.cfg`), or "PSRAM: not found"

# v2.2.5

- Menu: Overclocking shows the flash clock in use next to the CPU clock

# v2.2.4

- The launcher is no longer written to the top flash when the emulator starts: it stays inside the firmware and is copied there only to flash another `.uf2` chosen in the browser (as pico-nes; pico-launcher ce9395a)
- The top flash is checked first: Murmulator OS / MOS2 is kept, unknown data is overwritten only after a "Yes"
- "Return to launcher" only when a launcher started the firmware (a `/.firmware` left on the card is ignored after flashing by BOOTSEL)
- ROMs in flash: the size of the chip is read from its JEDEC ID and the last 260 KB are never written (before: counted from 16 MB once the launcher was embedded)

# v2.2.3

- Homebrew (.o, .com) starts: the load address and the size of the header are high byte first, the program was copied outside of the Lynx RAM
- No crash when a homebrew program is left: the image in the flash was freed as heap memory
- Writes to cartridge bank 1 no longer go to the flash image or, in homebrew, to address 0
- Vertical games are turned upright with the D-pad (Klax, Gauntlet, Raiden, NFL Football, Lexis, Centipede, or by the .lnx header); Menu: Rotation Auto / OFF / Left / Right
- Keyboard: P is the B button again (it was PAUSE since v2.2.0), PAUSE is on Space and Pause; the keys of the game are in the Help (F1) of the browser

# v2.2.2

- Colours: the red of the game was taken from its green and the green from its red (VGA, HDMI, TV, TV-SOFT)
- Sound: every frame plays exactly the samples it made, in their order (blocks of 367 were cut from a ring of 392), and an output change is placed at its own time
- Games with another frame rate than 60 Hz (75 Hz) run at their own speed
- Menu: Overclocking (was Clocks) shows the CPU clock in use
- No palettes: Palette, Link palette to game, Unlink all sticky game palettes and F6..F9 are gone, the colours are the console's
- The built-in backplane is a Lynx II

# v2.2.1

- The default build is Murmulator 2.0, RP2350, HDMI, I2S

# v2.2.0

- pico-launcher Common: the file browser, SD, keyboard, NES/SNES/USB pads and I2C joysticks; the embedded Resident (RP2040, RP2350), UF2 handoff, Return to launcher
- murmHandheld menu, input recording, Demo with OSD, F10 cycle, quick save / load, Clocks, activity LED, files in /.config/lynx
- Exact Lynx colours (pens of up to 6 palettes per frame, three frame buffers shown in the vertical blank), Palette Original / CUSTOM, game palettes (F6..F9)
- Screen 2x / 3x / Full (4x) on VGA, HDMI, TV-SOFT; Gray lines on VGA / HDMI; the backplane (.lxbp) on RP2350
- Cartridge EEPROM saved in /.config/lynx/<cartridge>.eep (its type was not taken from the header)
- Video and audio drivers of pico-gameboy (clock changes at run time, Olimex PICO-PC, Waveshare RP2350-PiZero)

# v2.1.3

- Murmulator 2.0 (RP2040, RP2350)
- Builds for m1p2-launcher; the settings are saved; more keys and buttons; Pico SDK 2.1.1

# v1.0.0

Fully working