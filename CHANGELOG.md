# Unreleased

- The launcher is no longer written to the top flash when the emulator starts: it stays inside the firmware and is copied there only to flash another `.uf2` chosen in the browser (as pico-nes; pico-launcher ce9395a)
- The top flash is checked first: Murmulator OS / MOS2 is kept, unknown data is overwritten only after a "Yes"
- "Return to launcher" only when a launcher started the firmware (a `/.firmware` left on the card is ignored after flashing by BOOTSEL)
- ROMs in flash: the size of the chip is read from its JEDEC ID and the last 260 KB are never written (before: counted from 16 MB once the launcher was embedded)

# v2.2.0

- pico-launcher Common: the file browser, SD, keyboard, NES/SNES/USB pads and I2C joysticks; the embedded Resident (RP2040, RP2350), UF2 handoff, Return to launcher
- murmHandheld menu, input recording, Demo with OSD, F10 cycle, quick save / load, Clocks, activity LED, files in /.config/lynx
- Exact Lynx colours (pens of up to 6 palettes per frame, three frame buffers shown in the vertical blank), Palette Original / CUSTOM, game palettes (F6..F9)
- Screen 2x / 3x / Full (4x) on VGA, HDMI, TV-SOFT; Gray lines on VGA / HDMI; the backplane (.lxbp) on RP2350
- Cartridge EEPROM saved in /.config/lynx/<cartridge>.eep (its type was not taken from the header)
- Video and audio drivers of pico-gameboy (clock changes at run time, Olimex PICO-PC, Waveshare RP2350-PiZero)

# v1.0.0

Fully working