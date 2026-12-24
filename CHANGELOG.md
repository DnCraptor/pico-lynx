# v2.2.0

- pico-launcher Common: the file browser, SD, keyboard, NES/SNES/USB pads and I2C joysticks; the embedded Resident (RP2040, RP2350), UF2 handoff, Return to launcher
- murmHandheld menu, input recording, Demo with OSD, F10 cycle, quick save / load, Clocks, activity LED, files in /.config/lynx
- Exact Lynx colours (pens of up to 6 palettes per frame, three frame buffers shown in the vertical blank), Palette Original / CUSTOM, game palettes (F6..F9)
- Screen 2x / 3x / Full (4x) on VGA, HDMI, TV-SOFT; Gray lines on VGA / HDMI; the backplane (.lxbp) on RP2350
- Cartridge EEPROM saved in /.config/lynx/<cartridge>.eep (its type was not taken from the header)
- Video and audio drivers of pico-gameboy (clock changes at run time, Olimex PICO-PC, Waveshare RP2350-PiZero)

# v1.0.0

Fully working