#pragma GCC optimize("Ofast")
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cmath>
#include <cctype>
#include <strings.h>
#include <hardware/flash.h>
#include <hardware/vreg.h>
#include <hardware/watchdog.h>
#include <hardware/clocks.h>
#include <hardware/sync.h>
#include <pico/multicore.h>
#include <pico/stdlib.h>
#include <pico/rand.h>
#include <pico/critical_section.h>
#if PICO_RP2350
#include <hardware/structs/qmi.h>
#endif

#include "lynx/handy.h"

#include <graphics.h>
#include "audio.h"
#include "activity_led.h"
#include "clocks.h"
#if PICO_RP2350
#include "flash_config.h"
#endif

#include "nespad.h"
#include "ff.h"
#include "browser_api.h"
#include "resident_services.h"
#include "resident_keyboard.h"
#include "launcher_client.h"
#include "resident_high.h"
#if CH_EMBEDDED_RESIDENT
#include <pico/runtime_init.h>
#include "resident_activate_hw.h"
#include "resident_direct_boot.h"
#endif
#include "ui/ui_input.h"
#include "ui/ui_widgets.h"

#define HOME_DIR "\\LYNX"
#define CONFIG_DIR "/.config/lynx"
extern "C" const uint8_t __flash_binary_end[];
extern "C" char __flash_binary_start;
#define FLASH_TARGET_OFFSET (((((uintptr_t)__flash_binary_end - XIP_BASE) / FLASH_SECTOR_SIZE) + 4) * FLASH_SECTOR_SIZE)
static const uintptr_t rom = XIP_BASE + FLASH_TARGET_OFFSET;

#define AUDIO_SAMPLE_RATE HANDY_AUDIO_SAMPLE_FREQ
#define AUDIO_BUFFER_LENGTH HANDY_AUDIO_BUFFER_LENGTH

#ifdef TEXTMODE_COLS_MAX // text columns change at run time (TV-SOFT)
#define TEXT_BUFFER_COLS TEXTMODE_COLS_MAX
#else
#define TEXT_BUFFER_COLS TEXTMODE_COLS
#endif

/* pico-launcher: the Resident that started this image (if any) owns the
   firmware flash; a .uf2 chosen in the browser is handed over to it. */
static ch_launcher_owner_t launcher_owner;
#if CH_EMBEDDED_RESIDENT
extern "C" const uint32_t __vectors[];
extern "C" void ch_application_menu_entry(void);
static ch_install_result_t launcher_install_result = CH_INSTALL_DENIED;
static bool launcher_install_failed; // reported by the browser
#if PICO_RP2040
/* RP2040 has no ROM boot record: direct is this image's own SDK BOOT2 in
   sector zero (an installed Resident's BOOT2 vectors to 0x10FC0100). */
static bool lynx_direct_boot() {
    return ch_direct_boot_matches_p1((uintptr_t)&__flash_binary_start, (uintptr_t)__vectors,
        (const uint8_t *)XIP_BASE, (uintptr_t)__ch_resident_bundle_start__,
        (uintptr_t)&ch_application_menu_entry);
}
#else
static boot_info_t launcher_boot_info;
static bool launcher_boot_info_valid;

// Capture the ROM's original boot route before SDK bootrom reset or any
// emulator initialization. No flash write or high-XIP probe at this stage.
static void lynx_capture_boot_info() {
    launcher_boot_info_valid = rom_get_boot_info(&launcher_boot_info);
}
PICO_RUNTIME_INIT_FUNC_RUNTIME(lynx_capture_boot_info, "00040");

static bool lynx_direct_boot() {
    return ch_direct_boot_matches(launcher_boot_info_valid, launcher_boot_info.boot_type,
        launcher_boot_info.partition, launcher_boot_info.tbyb_and_update_info,
        launcher_boot_info.reboot_params[0], (uintptr_t)&__flash_binary_start,
        (uintptr_t)__vectors, (const uint8_t *)__vectors,
        (uintptr_t)__ch_resident_bundle_start__, (uintptr_t)&ch_application_menu_entry);
}
#endif

/* The Resident stays in this image. When another firmware is chosen in the
   browser, it leaves an order and resets; here, before anything else uses the
   flash, the Resident is copied to the top and gets control to flash the UF2.
   What is already there is identified first (lynx_browser_firmware() asks).
   An ordinary start writes nothing to the top flash (as pico-nes). */
static void lynx_run_install_order() {
    const ch_install_order_t order = ch_launcher_take_install();
    if (!order.pending) return;
    launcher_install_failed = true; // success never returns
    if (launcher_owner.command || !lynx_direct_boot()) return;
    // One temporary internal SRAM sector, not the core0 stack.
    auto *sector = (uint32_t *)malloc(CH_BUNDLE_SECTOR_SIZE);
    if (!sector) {
        launcher_install_result = CH_INSTALL_INVALID;
        return;
    }
    launcher_install_result = ch_resident_activate_request(CH_INSTALL_DIRECT,
        __vectors[1], CH_EMBEDDED_PROFILE, CH_EMBEDDED_VIDEO, CH_EMBEDDED_FLAGS, sector,
        order.overwrite_unknown, &order.hash);
    free(sector);
}
#endif

/* ------------------------------------------------------------------------
 * The cartridge: in flash after the firmware, its metadata in the sector
 * before it (written last), so it survives power-off.
 * ---------------------------------------------------------------------- */
char filename[256] = {};
static size_t rom_size = 0;
static char rom_dir[256];              // the directory of the loaded cartridge (main: \LYNX)
static bool rom_image_damaged = false; // a failed flash write left a partial ROM
static uint32_t game_load_generation = 0;

#define ROM_CACHE_OFFSET (FLASH_TARGET_OFFSET - FLASH_SECTOR_SIZE)
#define ROM_CACHE_MAGIC 0x3158594Cu /* LYX1 */

struct CachedRomHeader {
    uint32_t magic;
    uint32_t size;
    char name[FLASH_PAGE_SIZE - 2 * sizeof(uint32_t)];
};
static_assert(sizeof(CachedRomHeader) == FLASH_PAGE_SIZE, "ROM cache header size");

/* The flash is an external chip: its size does not depend on the board
 * header, and PICO_FLASH_SIZE_BYTES is 16 MiB (the SDK write ceiling) once a
 * Resident is embedded.  Read it from the JEDEC ID (9Fh), as pico-nes and
 * pico-gameboy: the third ID byte is log2(capacity).  Called once in main(),
 * before the clocks change and core 1 starts.  An unknown ID counts as
 * 2 MiB, the smallest chip of these boards, so a cartridge is never written
 * past the real end of the chip. */
static size_t flash_bytes = 2u << 20;

static void __no_inline_not_in_flash_func(detect_flash_size)() {
    uint8_t tx[4] = { 0x9f, 0, 0, 0 };
    uint8_t rx[4] = { 0 };
    const uint32_t ints = save_and_disable_interrupts();
#if PICO_RP2350
    /* the SDK re-enters XIP with the boot-time QMI window-0 setup */
    const uint32_t timing = qmi_hw->m[0].timing;
    const uint32_t rfmt = qmi_hw->m[0].rfmt;
    const uint32_t rcmd = qmi_hw->m[0].rcmd;
#endif
    flash_do_cmd(tx, rx, sizeof tx);
#if PICO_RP2350
    qmi_hw->m[0].timing = timing;
    qmi_hw->m[0].rfmt = rfmt;
    qmi_hw->m[0].rcmd = rcmd;
    __asm volatile ("dsb; isb" ::: "memory");
#endif
    restore_interrupts(ints);
    /* 16 MiB is the XIP window of one chip select */
    if (rx[1] && rx[1] != 0xff && rx[3] >= 21 && rx[3] <= 24)
        flash_bytes = (size_t)1 << rx[3];
}

/* The top 260 KiB of the flash belong to the launcher or Murmulator OS: 256
 * KiB of code and, below it, the sector with the original start of this
 * firmware.  A cartridge never reaches them. */
#define ROM_FLASH_END (flash_bytes - 260u * 1024u)

static bool valid_rom_size(size_t size) {
    if (size < 16) return false; // CSystem: smaller is no cartridge
    const size_t erase_size = (size + FLASH_SECTOR_SIZE - 1) & ~(FLASH_SECTOR_SIZE - 1);
    return FLASH_TARGET_OFFSET <= ROM_FLASH_END &&
           erase_size <= ROM_FLASH_END - FLASH_TARGET_OFFSET;
}

static bool load_cached_rom() {
    rom_size = 0;
    filename[0] = '\0';
    const auto *header = reinterpret_cast<const CachedRomHeader *>(XIP_BASE + ROM_CACHE_OFFSET);
    if (header->magic != ROM_CACHE_MAGIC || !valid_rom_size(header->size) ||
        !header->name[0] || !memchr(header->name, '\0', sizeof(header->name))) {
        return false;
    }
    rom_size = header->size;
    strcpy(filename, header->name);
    return true;
}

bool reboot = false;
semaphore vga_start_semaphore;
static volatile bool render_ready = false;
static CSystem *lynx = nullptr;

/* The frames: three Lynx pictures (pens of the colour banks, see mikie.h),
 * one on the screen, one complete to be shown, one being drawn.  SCREEN is
 * also the text buffer of the menus and, at its tail, the flash sector
 * buffer of the loader (a game redraws it). */
#define LYNX_W HANDY_SCREEN_WIDTH
#define LYNX_H HANDY_SCREEN_HEIGHT
alignas(4) uint8_t SCREEN[LYNX_H][LYNX_W];
static_assert(TEXT_BUFFER_COLS * TEXTMODE_ROWS * 2 + FLASH_SECTOR_SIZE <= sizeof(SCREEN),
              "no room for the flash sector buffer");
static_assert(sizeof(SCREEN) % 4 == 0, "flash sector buffer must stay word aligned");
alignas(4) static uint8_t SCREEN_2[2][LYNX_H][LYNX_W];
static uint8_t (*const frames[3])[LYNX_W] = { SCREEN, SCREEN_2[0], SCREEN_2[1] };

struct frame_banks_t {
    uint8_t banks;
    uint16_t colour[CMikie::PEN_BANKS][16];
};
static frame_banks_t frame_banks[3];

static critical_section_t frame_lock;
static volatile int8_t frame_front = 0;    // on the screen (render core)
static volatile int8_t frame_pending = -1; // complete, to be shown
static int8_t frame_back = 1;              // being drawn (emulator core)

struct input_bits_t {
    bool a: true;
    bool b: true;
    bool select: true;
    bool start: true;
    bool right: true;
    bool left: true;
    bool up: true;
    bool down: true;
};

static input_bits_t keyboard = { false, false, false, false, false, false, false, false };
static input_bits_t gamepad1_bits = { false, false, false, false, false, false, false, false };
static volatile bool keyboard_pause = false; // P: the PAUSE button of the Lynx

/* The settings: /.config/lynx/<platform>/<video>/emulator.cfg (up to v2.1.3
   \LYNX\emulator.cfg with Swap AB only, read when there is no new one) */
typedef struct __attribute__((packed)) {
    uint8_t version;
    uint8_t swap_ab;
    uint8_t flash_line;
    uint8_t flash_frame;
    uint8_t demo_duration;  // 15 s .. 10 min
    uint8_t demo_name;      // Demo name OSD
    uint8_t demo_timer;     // Demo timer OSD
    uint8_t palette;        // 0: the console's colours, 1: CUSTOM
    uint16_t custom_hue;    // CUSTOM: 0..359 degrees
    uint8_t custom_sat;     // CUSTOM: 50..150 %
    uint8_t save_slot;
    uint8_t screen_scale;   // VGA / HDMI / TV-SOFT: 2x, 3x, Full (4x)
    uint8_t backplane;      // RP2350, VGA / HDMI / TV-SOFT: the picture around the game (2x, 3x)
    uint8_t backplane_skin; // BACKPLANE_LYNX_BLACK or BACKPLANE_CUSTOM (the installed file)
    uint8_t gray_lines;     // VGA / HDMI: the gaps between the pixels in grey
    uint8_t gray_level;
    uint8_t tv_system;      // TV-SOFT: 0 PAL, 1 NTSC
    uint8_t tv_color;
} SETTINGS;

static SETTINGS settings = { 1, 0, 1, 1, 0, 1, 1, 0, 0, 100, 0, 1, 1, BACKPLANE_CUSTOM, 0, 1, 0, 1 };

/* RAM is short on RP2040: one file object, one file info and one path for
   the loader, the settings, the states, Demo and the menu, used one after
   another, never nested. */
static FIL file;
static FILINFO lynx_info;
static char pathname[512];

/* Common owns the one FATFS volume and keeps it mounted */
static inline FRESULT sd_mount() { return ch_services_sd_mount() ? FR_OK : FR_NOT_READY; }

i2s_config_t i2s_config;

#define CLOCKS_RESET_MAGIC 0x4B4C4352u
static volatile uint32_t __uninitialized_ram(clocks_reset_magic);

/* Ctrl+Alt+Del, Ctrl+Home, Hard Reset and the UF2 handoff: lower clk_sys
   and VREG, then the watchdog resets the board */
static void __no_inline_not_in_flash_func(lynx_safe_reset)() {
    watchdog_enable(100, true); // failsafe while lowering clk_sys
    save_and_disable_interrupts();
#if PICO_RP2350
    set_sys_clock_khz(150000, false);
    vreg_set_voltage(VREG_VOLTAGE_1_10);
    sleep_ms(10);
#else
    set_sys_clock_khz(125000, false);
#endif
    watchdog_enable(10, true);
    while (true)
        tight_loop_contents();
}

#if (VGA || HDMI || SOFTTV) && PICO_RP2350
/* HDMI / VGA / TV-SOFT on RP2350: the picture of the Lynx around the game
 * in 2x and 3x (the cells take 75..90 KB of RAM - no room on RP2040), as the
 * backplanes of pico-gameboy, with the Lynx windows (.lxbp). */
#define BACKPLANE 1
static bool backplane_custom_available;
static void apply_backplane();
static bool lxbp_custom_exists();
static void lxbp_try_install(const char* path);
#endif

/* the video settings to the driver and the game picture on the screen */
static void graphics_game_mode() {
#if SOFTTV
    graphics_set_tv(settings.tv_system == 0, settings.tv_color != 0); // applied by graphics_set_mode()
#endif
#if VGA || HDMI || SOFTTV
    graphics_set_scale((enum graphics_scale_t)settings.screen_scale);
#endif
#if VGA || HDMI
    graphics_set_gray_lines(settings.gray_lines, settings.gray_level);
#endif
#if BACKPLANE
    apply_backplane(); // before the mode: no frame of the window without its picture
#endif
    graphics_set_mode(GRAPHICSMODE_DEFAULT);
}

void nespad_tick() {
    ch_services_gamepad_poll(); // NES/SNES pads, I2C joysticks, USB pads (Common)
    // either pad plays: the Lynx has one set of controls
    const uint32_t pad = nespad_state | nespad_state2;
    if (settings.swap_ab) {
        gamepad1_bits.a = keyboard.b || (pad & DPAD_A) != 0;
        gamepad1_bits.b = keyboard.a || (pad & DPAD_B) != 0;
    } else {
        gamepad1_bits.b = keyboard.b || (pad & DPAD_A) != 0;
        gamepad1_bits.a = keyboard.a || (pad & DPAD_B) != 0;
    }
    gamepad1_bits.select = keyboard.select || (pad & DPAD_SELECT) != 0;
    gamepad1_bits.start = keyboard.start || (pad & DPAD_START) != 0;
    gamepad1_bits.up = keyboard.up || (pad & DPAD_UP) != 0;
    gamepad1_bits.down = keyboard.down || (pad & DPAD_DOWN) != 0;
    gamepad1_bits.left = keyboard.left || (pad & DPAD_LEFT) != 0;
    gamepad1_bits.right = keyboard.right || (pad & DPAD_RIGHT) != 0;
}

static bool isInReport(hid_keyboard_report_t const *report, const unsigned char keycode) {
    for (unsigned char i: report->keycode) {
        if (i == keycode) {
            return true;
        }
    }
    return false;
}

static bool key_pressed(hid_keyboard_report_t const* report, hid_keyboard_report_t const* prev,
                        const unsigned char keycode) {
    return isInReport(report, keycode) && (!prev || !isInReport(prev, keycode));
}

volatile bool altPressed = false;
volatile bool ctrlPressed = false;
volatile uint8_t fxPressedV = 0;
static volatile bool palette_random_requested = false;         // F6
static volatile bool palette_random_persist_requested = false; // F7
static volatile bool palette_save_requested = false;           // F8
static volatile bool palette_default_requested = false;        // F9
static volatile bool filebrowser_toggle_requested = false;     // F10
static volatile bool browser_active = false;

/* Called by Common's keyboard poll (core1 loop, not an IRQ): from flash */
void process_kbd_report(hid_keyboard_report_t const *report, hid_keyboard_report_t const *prev_report) {
    keyboard.start = isInReport(report, HID_KEY_ENTER) || isInReport(report, HID_KEY_KEYPAD_ENTER);
    keyboard.select = isInReport(report, HID_KEY_BACKSPACE) || isInReport(report, HID_KEY_ESCAPE) || isInReport(report, HID_KEY_KEYPAD_ADD);
    keyboard.a = isInReport(report, HID_KEY_Z) || isInReport(report, HID_KEY_O) || isInReport(report, HID_KEY_KEYPAD_0);
    keyboard.b = isInReport(report, HID_KEY_X) || isInReport(report, HID_KEY_KEYPAD_DECIMAL);
    // P: PAUSE in the game ("Play recording" in the browser of Common)
    keyboard_pause = !browser_active && isInReport(report, HID_KEY_P);

    bool b7 = isInReport(report, HID_KEY_KEYPAD_7);
    bool b9 = isInReport(report, HID_KEY_KEYPAD_9);
    bool b1 = isInReport(report, HID_KEY_KEYPAD_1);
    bool b3 = isInReport(report, HID_KEY_KEYPAD_3);

    keyboard.up = b7 || b9 || isInReport(report, HID_KEY_ARROW_UP) || isInReport(report, HID_KEY_W) || isInReport(report, HID_KEY_KEYPAD_8);
    keyboard.down = b1 || b3 || isInReport(report, HID_KEY_ARROW_DOWN) || isInReport(report, HID_KEY_S) || isInReport(report, HID_KEY_KEYPAD_2) || isInReport(report, HID_KEY_KEYPAD_5);
    keyboard.left = b7 || b1 || isInReport(report, HID_KEY_ARROW_LEFT) || isInReport(report, HID_KEY_A) || isInReport(report, HID_KEY_KEYPAD_4);
    keyboard.right = b9 || b3 || isInReport(report, HID_KEY_ARROW_RIGHT)  || isInReport(report, HID_KEY_D) || isInReport(report, HID_KEY_KEYPAD_6);

    altPressed = (report->modifier & (KEYBOARD_MODIFIER_LEFTALT | KEYBOARD_MODIFIER_RIGHTALT)) != 0;
    ctrlPressed = (report->modifier & (KEYBOARD_MODIFIER_LEFTCTRL | KEYBOARD_MODIFIER_RIGHTCTRL)) != 0;

    const bool reset_clocks = ctrlPressed && !altPressed && isInReport(report, HID_KEY_HOME);
    if (reset_clocks || (altPressed && ctrlPressed && isInReport(report, HID_KEY_DELETE))) {
        if (reset_clocks) {
            clocks_reset_magic = CLOCKS_RESET_MAGIC;
            __dmb();
        }
        lynx_safe_reset();
    }
    if (browser_active) { // the browser of Common has its own keys
        fxPressedV = 0;
        return;
    }
    if (ctrlPressed || altPressed) {
        // Ctrl/Alt + F1..F8: one event per key press
        for (uint8_t n = 1; n <= 8; ++n) {
            if (key_pressed(report, prev_report, (unsigned char)(HID_KEY_F1 + n - 1))) {
                fxPressedV = n;
                break;
            }
        }
    } else {
        if (key_pressed(report, prev_report, HID_KEY_F6)) palette_random_requested = true;
        if (key_pressed(report, prev_report, HID_KEY_F7)) palette_random_persist_requested = true;
        if (key_pressed(report, prev_report, HID_KEY_F8)) palette_save_requested = true;
        if (key_pressed(report, prev_report, HID_KEY_F9)) palette_default_requested = true;
    }
    if (key_pressed(report, prev_report, HID_KEY_F10)) filebrowser_toggle_requested = true;
}

/* ------------------------------------------------------------------------
 * Colours: the console's ones, or CUSTOM: their hue turned and saturation
 * scaled with the brightness kept (YIQ), so a game stays readable.  F6 shows
 * a random turn only; F7 makes it the game's CUSTOM palette.  The pens of a
 * frame are palette slots 0..95 (6 colour banks of 16), set by the render
 * core in the vertical blank, with the frame they belong to.
 * ---------------------------------------------------------------------- */
#define PEN_SLOTS (CMikie::PEN_BANKS * 16)
static bool palette_temp_active = false;
static uint16_t palette_temp_hue = 0;
static uint8_t palette_temp_sat = 100;
static volatile bool hw_pal_invalid = true; // the colour settings changed: all slots again
static uint32_t hw_pal[PEN_SLOTS];          // what the video driver holds (render core)
#if !(VGA || HDMI || SOFTTV)
/* TFT / TV: the OSD text is drawn into the frame with these slots */
#define OSD_FG 96
#define OSD_BG 97
#endif

static uint32_t turn_color(const uint32_t c, const uint16_t hue, const uint8_t sat) {
    if (hue == 0 && sat == 100) return c;
    const float r = (float)((c >> 16) & 0xff), g = (float)((c >> 8) & 0xff), b = (float)(c & 0xff);
    const float y = 0.299f * r + 0.587f * g + 0.114f * b;
    const float i = 0.596f * r - 0.274f * g - 0.322f * b;
    const float q = 0.211f * r - 0.523f * g + 0.312f * b;
    const float a = (float)hue * 3.14159265f / 180.0f, s = (float)sat / 100.0f;
    const float ca = cosf(a) * s, sa = sinf(a) * s;
    const float i2 = i * ca - q * sa, q2 = i * sa + q * ca;
    const float rgb[3] = { y + 0.956f * i2 + 0.621f * q2, y - 0.272f * i2 - 0.647f * q2,
                           y - 1.106f * i2 + 1.703f * q2 };
    uint32_t out = 0;
    for (float v : rgb) {
        const int n = (int)(v + 0.5f);
        out = (out << 8) | (uint32_t)(n < 0 ? 0 : n > 255 ? 255 : n);
    }
    return out;
}

/* a Lynx colour (bits 0-3 green, 4-7 red, 8-11 blue) as RGB888 */
static uint32_t lynx_rgb(const uint16_t c) {
    const uint32_t g = (c & 15u) * 17u, r = (c >> 4 & 15u) * 17u, b = (c >> 8 & 15u) * 17u;
    return r << 16 | g << 8 | b;
}

static uint32_t shown_color(const uint32_t c) {
    if (palette_temp_active) return turn_color(c, palette_temp_hue, palette_temp_sat);
    if (settings.palette) return turn_color(c, settings.custom_hue, settings.custom_sat);
    return c;
}

/* RGB888 to the driver's colour: RGB888() is RGB565 on TFT */
static uint32_t video_color(const uint32_t c) {
    return RGB888((c >> 16) & 0xffu, (c >> 8) & 0xffu, c & 0xffu);
}

/* the colour settings changed: the render core sets every slot again */
static void palette_apply() {
    hw_pal_invalid = true;
}

static void palette_random_turn(uint16_t &hue, uint8_t &sat) {
    hue = (uint16_t)(30 + get_rand_32() % 300);  // a visible turn
    sat = (uint8_t)(70 + get_rand_32() % 71);    // 70..140 %
}

/* emulator core: the back buffer holds a complete frame */
static void frame_complete() {
    critical_section_enter_blocking(&frame_lock);
    const int8_t done = frame_back;
    const int8_t dropped = frame_pending;
    frame_pending = done;
    frame_back = dropped >= 0 ? dropped : (int8_t)(3 - frame_front - done);
    critical_section_exit(&frame_lock);
}

/* render core, in the vertical blank: show the pending frame with its colours
   (a colour slot is written only when it changes) */
static void __time_critical_func(frame_show)() {
    critical_section_enter_blocking(&frame_lock);
    const int8_t p = frame_pending;
    if (p >= 0) {
        frame_front = p;
        frame_pending = -1;
    }
    const int8_t f = frame_front;
    critical_section_exit(&frame_lock);
    // no new frame: the colours again only when their settings changed
    if (p < 0 && !hw_pal_invalid) return;
    if (hw_pal_invalid) {
        hw_pal_invalid = false;
        memset(hw_pal, 0xff, sizeof hw_pal); // no colour has all bits set
    }
    const frame_banks_t &fb = frame_banks[f];
    for (unsigned b = 0; b < fb.banks && b < CMikie::PEN_BANKS; ++b) {
        for (unsigned pen = 0; pen < 16; ++pen) {
            const uint32_t c = shown_color(lynx_rgb(fb.colour[b][pen]));
            uint32_t &slot = hw_pal[b * 16 + pen];
            if (slot != c) {
                slot = c;
                graphics_set_palette((uint8_t)(b * 16 + pen), video_color(c));
            }
        }
    }
    if (p >= 0) graphics_set_buffer((uint8_t *)frames[p], LYNX_W, LYNX_H);
}

/* ------------------------------------------------------------------------
 * Input recording (murmHandheld standard): a movie of the buttons from the
 * cartridge's reset; a save state keeps the movie position, loading it cuts
 * the movie there ("cancelled future").
 * ---------------------------------------------------------------------- */
static constexpr uint32_t REPLAY_MAGIC = 0x31524C58u;       /* XLR1 */
static constexpr uint32_t REPLAY_STATE_MAGIC = 0x31534C58u; /* XLS1 */

typedef struct __attribute__((packed)) replay_header_s {
    uint32_t magic;
    uint16_t version;
    uint16_t header_size;
    uint32_t rom_size;
    uint64_t session_id;
    uint32_t total_frames;
    char rom_name[80];
} replay_header_t;

typedef struct __attribute__((packed)) replay_event_s {
    uint32_t frame;
    uint16_t buttons;
} replay_event_t;

typedef struct __attribute__((packed)) replay_state_s {
    uint32_t magic;
    uint64_t session_id;
    uint32_t frame;
    uint32_t file_offset;
    uint16_t buttons;
} replay_state_t;

enum replay_mode_t : uint8_t { REPLAY_OFF = 0, REPLAY_RECORD, REPLAY_PLAYBACK };
enum replay_start_mode_t : uint8_t { REPLAY_START_NONE = 0, REPLAY_START_RECORD, REPLAY_START_PLAYBACK };
static replay_start_mode_t replay_start_mode = REPLAY_START_NONE;
static replay_mode_t replay_mode = REPLAY_OFF;
static FIL replay_file;
static bool replay_file_open = false;
static uint64_t replay_session_id = 0;
static uint32_t replay_frame = 0;
static uint32_t replay_total_frames = 0;
static uint16_t replay_buttons = 0;
static uint32_t replay_last = 0xffffffffu;
static bool replay_ignore_launch_enter = false;
static replay_event_t replay_next_event = {};
static bool replay_have_next_event = false;

static void config_mkdirs() {
    f_mkdir("/.config");
    f_mkdir(CONFIG_DIR);
}

static void replay_path(char *path, size_t size) {
    snprintf(path, size, CONFIG_DIR "/replay/%s.lxr", filename);
}

static void replay_stop() {
    if (replay_file_open) {
        if (replay_mode == REPLAY_RECORD) {
            const FSIZE_t end = f_tell(&replay_file);
            UINT bytes_written = 0;
            f_lseek(&replay_file, offsetof(replay_header_t, total_frames));
            f_write(&replay_file, &replay_frame, sizeof(replay_frame), &bytes_written);
            f_lseek(&replay_file, end);
            f_sync(&replay_file);
        }
        f_close(&replay_file);
    }
    replay_file_open = false;
    replay_mode = REPLAY_OFF;
    replay_have_next_event = false;
}

static bool replay_read_next() {
    UINT bytes_read = 0;
    replay_have_next_event = false;
    if (!replay_file_open || replay_mode != REPLAY_PLAYBACK)
        return false;
    if (FR_OK == f_read(&replay_file, &replay_next_event, sizeof(replay_next_event), &bytes_read) &&
        bytes_read == sizeof(replay_next_event)) {
        replay_have_next_event = true;
        return true;
    }
    return false;
}

static bool replay_start_recording() {
    replay_stop();
    if (FR_OK != sd_mount() || !filename[0])
        return false;
    config_mkdirs();
    f_mkdir(CONFIG_DIR "/replay");
    replay_path(pathname, sizeof(pathname));
    if (FR_OK != f_open(&replay_file, pathname, FA_CREATE_ALWAYS | FA_WRITE))
        return false;
    replay_header_t header = {};
    header.magic = REPLAY_MAGIC;
    header.version = 1;
    header.header_size = sizeof(header);
    header.rom_size = (uint32_t)rom_size;
    header.session_id = time_us_64();
    snprintf(header.rom_name, sizeof(header.rom_name), "%.79s", filename);
    UINT bytes_written = 0;
    if (FR_OK != f_write(&replay_file, &header, sizeof(header), &bytes_written) || bytes_written != sizeof(header)) {
        f_close(&replay_file);
        return false;
    }
    f_sync(&replay_file);
    replay_file_open = true;
    replay_mode = REPLAY_RECORD;
    replay_session_id = header.session_id;
    replay_frame = 0;
    replay_total_frames = 0;
    replay_buttons = 0;
    replay_last = 0xffffffffu;
    replay_ignore_launch_enter = keyboard.start;
    return true;
}

static bool replay_start_playback() {
    replay_stop();
    if (FR_OK != sd_mount() || !filename[0])
        return false;
    replay_path(pathname, sizeof(pathname));
    if (FR_OK != f_open(&replay_file, pathname, FA_READ))
        return false;
    replay_header_t header = {};
    UINT bytes_read = 0;
    if (FR_OK != f_read(&replay_file, &header, sizeof(header), &bytes_read) ||
        bytes_read != sizeof(header) || header.magic != REPLAY_MAGIC || header.version != 1 ||
        header.header_size != sizeof(header) || header.rom_size != (uint32_t)rom_size ||
        strncmp(header.rom_name, filename, sizeof(header.rom_name)) != 0) {
        f_close(&replay_file);
        return false;
    }
    replay_file_open = true;
    replay_mode = REPLAY_PLAYBACK;
    replay_session_id = header.session_id;
    replay_frame = 0;
    replay_total_frames = header.total_frames;
    replay_buttons = 0;
    replay_ignore_launch_enter = false;
    replay_read_next();
    return true;
}

static void replay_checkpoint() {
    if (replay_mode != REPLAY_RECORD || !replay_file_open)
        return;
    const FSIZE_t end = f_tell(&replay_file);
    UINT bytes_written = 0;
    if (FR_OK != f_lseek(&replay_file, offsetof(replay_header_t, total_frames)) ||
        FR_OK != f_write(&replay_file, &replay_frame, sizeof(replay_frame), &bytes_written) ||
        bytes_written != sizeof(replay_frame) ||
        FR_OK != f_lseek(&replay_file, end) ||
        FR_OK != f_sync(&replay_file)) {
        replay_stop();
    }
}

/* One frame of the console's buttons: recorded, or replaced by the movie */
static void replay_frame_input(uint16_t &buttons) {
    if (replay_mode == REPLAY_RECORD) {
        if (replay_ignore_launch_enter) {
            // Enter that started the cartridge from the browser is not the
            // first START (OPTION 2) of the movie: hidden until released.
            if (keyboard.start) buttons &= (uint16_t)~BUTTON_OPT2;
            else replay_ignore_launch_enter = false;
        }
        replay_buttons = buttons;
        if (buttons != replay_last) {
            const replay_event_t event = { replay_frame, buttons };
            UINT bytes_written = 0;
            if (FR_OK != f_write(&replay_file, &event, sizeof(event), &bytes_written) ||
                bytes_written != sizeof(event)) {
                replay_stop();
                return;
            }
            replay_last = buttons;
        }
        ++replay_frame;
        if ((replay_frame % 60u) == 0)
            replay_checkpoint();
    } else if (replay_mode == REPLAY_PLAYBACK) {
        while (replay_have_next_event && replay_next_event.frame == replay_frame) {
            replay_buttons = replay_next_event.buttons;
            replay_read_next();
        }
        buttons = replay_buttons;
        if (replay_have_next_event && replay_next_event.frame < replay_frame) {
            replay_stop();
            return;
        }
        ++replay_frame;
        if (replay_total_frames != 0 && replay_frame >= replay_total_frames)
            replay_stop();
    }
}

static replay_state_t replay_make_state() {
    replay_state_t state = {};
    if (replay_mode == REPLAY_RECORD && replay_file_open) {
        state.magic = REPLAY_STATE_MAGIC;
        state.session_id = replay_session_id;
        state.frame = replay_frame;
        state.file_offset = (uint32_t)f_tell(&replay_file);
        state.buttons = replay_buttons;
    }
    return state;
}

static void replay_restore_state(const replay_state_t &state) {
    if (replay_mode != REPLAY_RECORD || !replay_file_open)
        return;
    if (state.magic != REPLAY_STATE_MAGIC || state.session_id != replay_session_id ||
        state.file_offset < sizeof(replay_header_t)) {
        replay_stop();
        return;
    }
    if (FR_OK != f_lseek(&replay_file, state.file_offset) || FR_OK != f_truncate(&replay_file)) {
        replay_stop();
        return;
    }
    f_sync(&replay_file);
    replay_frame = state.frame;
    replay_buttons = state.buttons;
    replay_last = 0xffffffffu;
    replay_ignore_launch_enter = false;
}

/* ------------------------------------------------------------------------
 * Demo: the cartridges of a directory one after another, each for the
 * "Demo time"; the name and the time left on screen (OSD).
 * ---------------------------------------------------------------------- */
static bool demo_active = false;
static bool demo_requested = false;
static bool demo_advance_pending = false;
static char demo_dir[256];   // main: \LYNX
static char demo_current_name[80] = "";
static uint64_t demo_game_started_at = 0;
static uint64_t demo_title_until = 0;
static const uint16_t demo_seconds[] = { 15, 30, 45, 60, 120, 180, 300, 600 };

/* One text line: VGA / HDMI / TV-SOFT show it in the bar of the scanout at
   the bottom of the screen, TFT / TV in the bottom lines of the frame (drawn
   into each complete frame, before it is shown). */
static char osd_text[40];
static volatile uint8_t osd_len = 0;

static void osd_set(const char *text) {
    if (!text || !text[0]) {
        osd_len = 0;
#if VGA || HDMI || SOFTTV
        graphics_set_overlay(nullptr, false);
#endif
        return;
    }
    size_t len = strlen(text);
#if !(VGA || HDMI || SOFTTV)
    const size_t max = LYNX_W / 6 - 1; // the frame is 160 pixels wide
#else
    const size_t max = sizeof(osd_text) - 1;
#endif
    if (len > max) len = max;
    osd_len = 0;
    memcpy(osd_text, text, len);
    osd_text[len] = '\0';
    __dmb();
    osd_len = (uint8_t)len;
#if VGA || HDMI || SOFTTV
    graphics_set_overlay(osd_text, true);
#endif
}

static void osd_update() {
    char text[sizeof(osd_text)];
    text[0] = '\0';
    const uint64_t now = time_us_64();
    if (demo_active && demo_game_started_at) {
        const uint8_t idx = settings.demo_duration < count_of(demo_seconds) ? settings.demo_duration : 0;
        const uint64_t duration_us = (uint64_t)demo_seconds[idx] * 1000000ull;
        const uint64_t elapsed = now - demo_game_started_at;
        const unsigned left = (unsigned)(((elapsed < duration_us ? duration_us - elapsed : 0) + 999999ull) / 1000000ull);
        char title[24] = "";
        if (settings.demo_name && now < demo_title_until) {
            const char *dot = strrchr(demo_current_name, '.');
            size_t len = dot ? (size_t)(dot - demo_current_name) : strlen(demo_current_name);
            if (len > sizeof(title) - 1) len = sizeof(title) - 1;
            for (size_t i = 0; i < len; ++i)
                title[i] = demo_current_name[i] == '_' ? ' ' : demo_current_name[i];
            title[len] = '\0';
        }
        if (title[0] && settings.demo_timer) snprintf(text, sizeof(text), "%s  %us", title, left);
        else if (title[0]) snprintf(text, sizeof(text), "%s", title);
        else if (settings.demo_timer) snprintf(text, sizeof(text), "%us", left);
    } else if (replay_mode == REPLAY_RECORD) {
        const uint32_t s = replay_frame / 60u;
        snprintf(text, sizeof(text), "REC %02lu:%02lu:%02lu", (unsigned long)(s / 3600u),
                 (unsigned long)((s / 60u) % 60u), (unsigned long)(s % 60u));
    }
    if (strcmp(text, osd_len ? osd_text : "") != 0) osd_set(text);
}

#if !(VGA || HDMI || SOFTTV)
/* TFT / TV: the OSD over the bottom 8 lines of a complete frame */
static void osd_draw(uint8_t (*frame)[LYNX_W]) {
    const unsigned len = osd_len;
    if (!len) return;
    const int y0 = LYNX_H - 9;
    const int width = (int)len * 6;
    const int x0 = LYNX_W / 2 - width / 2;
    for (int row = 0; row < 8; ++row) {
        uint8_t *dst = frame[y0 + row];
        for (int x = x0 - 2; x < x0 + width + 2; ++x)
            if (x >= 0 && x < LYNX_W) dst[x] = OSD_BG;
        for (unsigned c = 0; c < len; ++c) {
            uint8_t bits = font_6x8[(uint8_t)osd_text[c] * 8 + row];
            uint8_t *p = dst + x0 + (int)c * 6;
            for (int gx = 0; gx < 6; ++gx, bits >>= 1)
                if (bits & 1) p[gx] = OSD_FG;
        }
    }
}
#endif

static bool is_rom_filename(const char *name) {
    const char *dot = name ? strrchr(name, '.') : nullptr;
    return dot && (!strcasecmp(dot, ".lnx") || !strcasecmp(dot, ".lyx") || !strcasecmp(dot, ".o") ||
                   !strcasecmp(dot, ".com"));
}

#if PICO_RP2350
/* flash_range_erase/program leave XIP through the boot-time XIP setup, which
 * restores the QMI window-0 timing chosen for the boot clock.  clocks_set()
 * runs the flash with its own timing at 378+ MHz, so the boot value would
 * clock the flash far too fast afterwards and every XIP fetch would return
 * garbage.  Keep the clocks_set() setup; nothing runs from flash in between.
 * The erase, program and status commands themselves run in QMI direct mode at
 * clk_sys / DIRECT_CSR.CLKDIV with no RX delay; the boot-time XIP setup leaves
 * the bootrom's boot divisor there, so set ~12.5 MHz (the bootrom's own
 * default at 150 MHz) before each sector (as pico-gameboy). */
static void __no_inline_not_in_flash_func(flash_write_sector)(const uint32_t offset, const uint8_t* data,
                                                              const uint32_t direct_div) {
    const uint32_t qmi_timing = qmi_hw->m[0].timing;
    const uint32_t qmi_rfmt = qmi_hw->m[0].rfmt;
    const uint32_t qmi_rcmd = qmi_hw->m[0].rcmd;
    hw_write_masked(&qmi_hw->direct_csr, direct_div << QMI_DIRECT_CSR_CLKDIV_LSB, QMI_DIRECT_CSR_CLKDIV_BITS);
    flash_range_erase(offset, FLASH_SECTOR_SIZE);
    hw_write_masked(&qmi_hw->direct_csr, direct_div << QMI_DIRECT_CSR_CLKDIV_LSB, QMI_DIRECT_CSR_CLKDIV_BITS);
    flash_range_program(offset, data, FLASH_SECTOR_SIZE);
    qmi_hw->m[0].timing = qmi_timing;
    qmi_hw->m[0].rfmt = qmi_rfmt;
    qmi_hw->m[0].rcmd = qmi_rcmd;
    __asm volatile ("dsb; isb" ::: "memory");
}
#else
/* The same on RP2040: XIP comes back through boot2, with its SSI divider
 * (PICO_FLASH_SPI_CLKDIV), not the one clocks_set() chose for clk_sys. */
static void __no_inline_not_in_flash_func(flash_write_sector)(const uint32_t offset, const uint8_t* data,
                                                              const uint32_t direct_div) {
    (void)direct_div;
    flash_range_erase(offset, FLASH_SECTOR_SIZE);
    flash_range_program(offset, data, FLASH_SECTOR_SIZE);
    clocks_flash_restore();
}
#endif

/* One sector of the flash from the sector buffer, when it differs; then
   verified.  Core 1 stays out of the flash meanwhile. */
static bool flash_put_sector(const uint32_t offset, const uint8_t* buffer, const uint32_t direct_div) {
    const auto* mapped = (const uint8_t *)(XIP_BASE + offset);
    if (memcmp(mapped, buffer, FLASH_SECTOR_SIZE) == 0) return true;
    multicore_lockout_start_blocking();
    const uint32_t ints = save_and_disable_interrupts();
    flash_write_sector(offset, buffer, direct_div);
    restore_interrupts(ints);
    multicore_lockout_end_blocking();
    return memcmp(mapped, buffer, FLASH_SECTOR_SIZE) == 0;
}

/* The cartridge goes to flash after the firmware; the metadata sector
   before it is written last.  Uses the shared `file` / `lynx_info`. */
bool filebrowser_loadfile(const char path[256]) {
    const int window_w = (int)TEXTMODE_COLS < 43 ? (int)TEXTMODE_COLS : 43;
    const int window_y = (TEXTMODE_ROWS - 5) / 2;
    const int window_x = ((int)TEXTMODE_COLS - window_w) / 2;

    draw_window("Loading ROM", window_x, window_y, window_w, 5);

    FILINFO &fileinfo = lynx_info;
    if (f_stat(path, &fileinfo) != FR_OK ||
        !valid_rom_size(fileinfo.fsize) ||
        f_open(&file, path, FA_READ) != FR_OK) {
        draw_text("ERROR: Cannot load ROM", window_x + 1, window_y + 2, 13, 1);
        sleep_ms(demo_active ? 800 : 1500);
        return false;
    }

    CachedRomHeader header = {};
    header.magic = ROM_CACHE_MAGIC;
    header.size = fileinfo.fsize;
    const size_t name_len = strlen(fileinfo.fname);
    if (name_len >= sizeof(header.name)) {
        f_close(&file);
        draw_text("ERROR: ROM name too long", window_x + 1, window_y + 2, 13, 1);
        sleep_ms(1500);
        return false;
    }
    memcpy(header.name, fileinfo.fname, name_len + 1);

    draw_text("Loading...", window_x + 1, window_y + 2, 10, 1);

    /* the sector buffer lives in the tail of SCREEN, behind the text mode */
    uint8_t* const buffer = &SCREEN[0][0] + sizeof(SCREEN) - FLASH_SECTOR_SIZE;
    /* QMI direct-mode divisor for the flash commands: ~12.5 MHz */
    uint32_t direct_div = (clock_get_hz(clk_sys) + 12499999u) / 12500000u;
    if (direct_div > 255u) direct_div = 0; /* 0 = 256 */

    rom_size = 0;
    rom_image_damaged = true; // the running cartridge is overwritten from here
    // Invalidate the old metadata before overwriting its ROM.
    memset(buffer, 0xff, FLASH_SECTOR_SIZE);
    bool ok = flash_put_sector(ROM_CACHE_OFFSET, buffer, direct_div);

    uint32_t target = FLASH_TARGET_OFFSET;
    for (size_t remaining = header.size; ok && remaining;) {
        memset(buffer, 0xff, FLASH_SECTOR_SIZE);
        const UINT count = remaining < FLASH_SECTOR_SIZE ? (UINT)remaining : FLASH_SECTOR_SIZE;
        UINT bytes_read = 0;
        if (f_read(&file, buffer, count, &bytes_read) != FR_OK || bytes_read != count) {
            ok = false;
            break;
        }
        ok = flash_put_sector(target, buffer, direct_div);
        target += FLASH_SECTOR_SIZE;
        remaining -= count;
    }
    f_close(&file);

    // Publish the metadata only after the complete ROM has been written.
    if (ok) {
        memset(buffer, 0xff, FLASH_SECTOR_SIZE);
        memcpy(buffer, &header, sizeof(header));
        ok = flash_put_sector(ROM_CACHE_OFFSET, buffer, direct_div);
    }
    memset(buffer, 0, FLASH_SECTOR_SIZE);

    if (!ok || !load_cached_rom()) {
        draw_window("Loading ROM", window_x, window_y, window_w, 5);
        draw_text("ERROR: ROM write failed", window_x + 1, window_y + 2, 13, 1);
        sleep_ms(1500);
        return false;
    }
    rom_image_damaged = false;
    snprintf(rom_dir, sizeof(rom_dir), "%s", path);
    if (char *slash = strrchr(rom_dir, '\\')) *slash = '\0';
    else rom_dir[0] = '\0';
    ++game_load_generation;
    return true;
}

/* Demo: the next cartridge of demo_dir after `after_name` (by name) */
static bool __noinline demo_load_next_rom(const char *after_name) {
    if (FR_OK != sd_mount())
        return false;
    char after[80] = { 0 };
    if (after_name && after_name[0])
        snprintf(after, sizeof(after), "%s", after_name);
    while (true) {
        static DIR dir;
        FILINFO &info = lynx_info;
        if (FR_OK != f_opendir(&dir, demo_dir))
            return false;
        char best[80] = { 0 };
        while (f_readdir(&dir, &info) == FR_OK && info.fname[0] != '\0') {
            if (info.fattrib & AM_DIR)
                continue;
            if (!is_rom_filename(info.fname))
                continue;
            if (after[0] && strcmp(info.fname, after) <= 0)
                continue;
            if (!best[0] || strcmp(info.fname, best) < 0)
                snprintf(best, sizeof(best), "%.79s", info.fname);
        }
        f_closedir(&dir);
        if (!best[0])
            return false;
        if (snprintf(pathname, 256, "%s\\%s", demo_dir, best) >= 256 || !filebrowser_loadfile(pathname)) {
            snprintf(after, sizeof(after), "%s", best);
            continue;
        }
        snprintf(demo_current_name, sizeof(demo_current_name), "%s", best);
        demo_game_started_at = time_us_64();
        demo_title_until = demo_game_started_at + 10000000ull;
        return true;
    }
}

/* ------------------------------------------------------------------------
 * The file browser of pico-launcher Common: cartridges, R/P recording, the
 * settings, the previous cartridge, Demo and (from a Resident) firmware.
 * ---------------------------------------------------------------------- */
void save_config();
static ch_browser_location_t fb_location; // main: \LYNX
enum fb_action_t : uint8_t { FB_NONE, FB_ROM, FB_SETTINGS, FB_DEMO, FB_PREVIOUS };
static fb_action_t fb_action = FB_NONE;
static bool browser_f10_menu = false;

static bool lynx_browser_geometry(void *, ui_video_info_t *info) {
    info->cols = TEXTMODE_COLS;
    info->rows = TEXTMODE_ROWS;
    return true;
}

static void lynx_browser_draw(void *, const char *text, uint32_t length,
                              uint32_t x, uint32_t y, uint8_t fg, uint8_t bg) {
    // Common's clipped span is not necessarily NUL-terminated.
    char line[161];
    if (length >= sizeof line) length = sizeof line - 1;
    memcpy(line, text, length);
    line[length] = '\0';
    draw_text(line, x, y, fg, bg);
}

static bool lynx_browser_load(void *, const char *path) {
    if (!path || !filebrowser_loadfile(path)) return false;
    fb_action = FB_ROM;
    return true;
}

#if BACKPLANE
static bool lynx_browser_backplane(void *, const char *path) {
    if (path) lxbp_try_install(path);
    return false; // the browser stays open
}
#endif

static bool lynx_browser_rom_selected(void *, const ch_browser_selection_t *sel) {
    return sel->path && !sel->is_directory && is_rom_filename(sel->filename);
}

static bool lynx_browser_record(void *, const ch_browser_selection_t *sel) {
    if (!lynx_browser_load(nullptr, sel->path)) return false;
    replay_start_mode = REPLAY_START_RECORD;
    return true;
}

static bool lynx_browser_play(void *, const ch_browser_selection_t *sel) {
    if (!lynx_browser_load(nullptr, sel->path)) return false;
    replay_start_mode = REPLAY_START_PLAYBACK;
    return true;
}

static bool lynx_browser_settings(void *, const ch_browser_selection_t *) {
    fb_action = FB_SETTINGS;
    return true;
}

static bool lynx_browser_demo(void *, const ch_browser_selection_t *sel) {
    snprintf(demo_dir, sizeof(demo_dir), "%s", sel->directory ? sel->directory : HOME_DIR);
    fb_action = FB_DEMO;
    return true;
}

/* SELECT / Backspace / Esc: back to the cartridge that is loaded */
static bool lynx_browser_previous(void *, const ch_browser_selection_t *) {
    if (!rom_size || rom_image_damaged) {
        ui_message_box("Previous ROM", rom_image_damaged ? "Previous ROM incomplete"
                                                         : "No previous ROM",
                       "Select a cartridge", 38, 13, 1);
        sleep_ms(1200);
        return false;
    }
    fb_action = FB_PREVIOUS;
    return true;
}

static bool lynx_browser_disabled(void *, const ch_browser_selection_t *) {
    return false;
}

static bool firmware_message(const char *line1, const char *line2) {
    ui_message_box("Firmware", line1, line2, 38, 13, 1);
    sleep_ms(2500);
    return false;
}

/* Another firmware is flashed by the launcher's Resident from the top of the
   flash: the one that started this firmware, or the copy embedded in this
   image (copied there on demand, as pico-nes). */
static bool lynx_browser_firmware(void *, const char *path) {
    const uint32_t image_start = (uint32_t)(uintptr_t)&__flash_binary_start;
    const bool resident = ch_launcher_owner_valid(launcher_owner, image_start);
    uint32_t command = CH_HANDOFF_FLASH, hash;
    if (!resident) {
        const ch_high_kind_t high = ch_high_identify_flash();
#if CH_EMBEDDED_RESIDENT
        const bool direct = lynx_direct_boot();
        if (high == CH_HIGH_MOS)
            return firmware_message("Murmulator OS is in the top flash",
                                    direct ? "Kept. Flash this UF2 by BOOTSEL"
                                           : "Hard Reset, then run the UF2 there");
        if (!direct) {
            char detail[36];
#if PICO_RP2040
            // the BOOT2 in sector zero: valid CRC, vectoring to another owner
            const uint8_t *boot2 = (const uint8_t *)XIP_BASE;
            snprintf(detail, sizeof detail, "BOOT2 CRC:%d foreign:%d",
                ch_bundle_boot2_valid(boot2), ch_bundle_boot2_foreign(boot2));
#else
            snprintf(detail, sizeof detail, "ROM:%d T:%02x P:%d U:%08lx",
                launcher_boot_info_valid, (unsigned)launcher_boot_info.boot_type,
                (int)launcher_boot_info.partition, (unsigned long)launcher_boot_info.reboot_params[0]);
#endif
            return firmware_message("Started by another loader", detail);
        }
        command = CH_HANDOFF_INSTALL;
        if (high == CH_HIGH_UNKNOWN) {
            if (!ch_browser_confirm("Unknown data in the top flash",
                                    "Overwrite it with the launcher?",
                                    "Enter/START = Yes  Esc/SELECT = No"))
                return false;
            command = CH_HANDOFF_INSTALL_OVER;
        }
#else
        return firmware_message(high == CH_HIGH_MOS ? "Murmulator OS is in the top flash"
                                                    : "Resident launcher not confirmed",
                                high == CH_HIGH_MOS ? "Hard Reset, then run the UF2 there"
                                                    : "Start Lynx from updated launcher");
#endif
    }
    save_config();
    if (!(resident ? ch_launcher_prepare_flash(launcher_owner, image_start, path, &hash)
                   : ch_launcher_write_request(path, &hash)))
        return firmware_message("Cannot prepare UF2 request", "No flash changes made");
    if (!resident)
        ui_message_box("Firmware", "Copying the launcher...", "The screen goes dark meanwhile",
                       38, 15, 1);
    if (!ch_services_sd_unmount()) {
        f_unlink(CH_HANDOFF_REQUEST_FILE);
        return firmware_message("Cannot unmount SD", "No flash changes made");
    }
    if (!resident) sleep_ms(1000); // the message above
    ch_handoff_set(command, hash);
    lynx_safe_reset();
    return false; // reset never returns
}

static const char *const *lynx_browser_help(void *, size_t *count) {
    static const char *const lines[] = {
        "Atari Lynx browser",
        "Enter/START  Open folder / run cartridge",
        "Arrows/WASD  Move; Home/End  First/last",
        "PgUp/PgDn    Move by half page",
        "R/P          Record/play selected ROM",
        "SELECT/Backspace/Esc  Previous ROM",
        "Pad B / X    Demo of this folder",
        "F10 or START+SELECT  Settings",
        "Tab          More footer shortcuts",
        "F3/F4        View/edit selected file",
        "F8/Delete    Delete",
        "UF2          Flash and start it (launcher)",
#if BACKPLANE
        "LXBP         Install backplane",
#endif
        "",
        "Esc/F1/F10/Enter closes Help"
    };
    *count = sizeof(lines) / sizeof(lines[0]);
    return lines;
}

/* The browser in text mode.  in_game: opened by F10 over a running game,
   closing it goes back there.  Results: fb_action FB_ROM (a cartridge is
   loaded), FB_DEMO (demo_requested), FB_SETTINGS (browser_f10_menu),
   FB_PREVIOUS or a closed browser (the loaded cartridge). */
static void __noinline filebrowser(const bool in_game) {
    static const ch_browser_association_t files[] = {
        {"lnx", lynx_browser_load, "Run "},
        {"lyx", lynx_browser_load, "Run "},
        {"o", lynx_browser_load, "Run "},
        {"com", lynx_browser_load, "Run "},
#if BACKPLANE
        {"lxbp", lynx_browser_backplane, "Install "},
#endif
    };
    // The A/B swap of the emulator is kept: Demo is on the B button.
    const ch_browser_hotkey_t keys[] = {
        {0x13, 0, {"R", "Rec "}, lynx_browser_rom_selected, lynx_browser_record},
        {0x19, 0, {"P", "Play "}, lynx_browser_rom_selected, lynx_browser_play},
        {0x44, DPAD_START | DPAD_SELECT, {"F10", "Menu"}, nullptr, lynx_browser_settings},
        {0x0e, DPAD_SELECT, {"Sel", "Prev"}, nullptr, lynx_browser_previous},
        {0x01, 0, {}, nullptr, lynx_browser_previous},
        {0x4e, 0, {}, nullptr, lynx_browser_previous},
        {static_cast<uint16_t>(settings.swap_ab ? 0x2c : 0x2d),
         static_cast<uint32_t>(settings.swap_ab ? DPAD_A : DPAD_B),
         {settings.swap_ab ? "A/Z" : "B/X", "Demo "}, nullptr, lynx_browser_demo},
        {0, static_cast<uint32_t>(settings.swap_ab ? DPAD_B : DPAD_A), {}, lynx_browser_disabled,
         lynx_browser_demo},
    };
    const ch_browser_callbacks_t callbacks{nullptr, nullptr, nullptr,
                                           lynx_browser_firmware, lynx_browser_help};
    const ch_browser_options_t options{files, sizeof(files) / sizeof(files[0]),
                                       keys, sizeof(keys) / sizeof(keys[0]), &fb_location};
    static const ui_video_backend_t video{nullptr, lynx_browser_geometry, lynx_browser_draw};

    browser_f10_menu = false;
    for (;;) {
        fb_action = FB_NONE;
        replay_start_mode = REPLAY_START_NONE;
        graphics_set_mode(TEXTMODE_DEFAULT);
        browser_active = true;
        ui_input_flush();
        ch_services::input = 0;
        ui_browser_set_storage_services(CH_UI_STORAGE_FLASH);
        const bool bound = ui_video_bind(&video);
#if CH_EMBEDDED_RESIDENT
        if (bound && launcher_install_failed) { // the order of the last start was not done
            char detail[36];
            snprintf(detail, sizeof detail, "Status: %u", (unsigned)launcher_install_result);
            launcher_install_failed = false;
            firmware_message(launcher_install_result == CH_INSTALL_OCCUPIED
                                 ? "The top flash is occupied" : "Cannot copy the launcher", detail);
        }
#endif
        const auto result = bound ? ch_browser_run_ex(&callbacks, &options) : CH_BROWSER_ERROR;
        ui_video_unbind();
        ui_input_flush();
        browser_active = false;
        filebrowser_toggle_requested = false;
        if (result == CH_BROWSER_ERROR) {
            draw_text("Browser unavailable", 1, 1, 12, 0);
            sleep_ms(1000);
            fb_action = FB_SETTINGS; // the settings stay reachable
        }
        switch (fb_action) {
            case FB_ROM:
                return;
            case FB_DEMO:
                demo_requested = true;
                return;
            case FB_SETTINGS:
                browser_f10_menu = true;
                return;
            default: // FB_PREVIOUS or closed
                if (in_game || (rom_size && !rom_image_damaged)) return;
                break;
        }
    }
}

// ABI menu entry belongs to the app's initialized CRT. The Resident
// transfers via the app reset vector; main opens the same browser.
extern "C" void ch_application_menu_entry(void) {
    filebrowser(false);
}

/* ------------------------------------------------------------------------
 * The settings and the palettes linked to the games
 * (/.config/lynx/<game>.ini; never in the settings).
 * ---------------------------------------------------------------------- */
const char *config_platform_name() {
#if PICO_RP2350
    return "rp2350";
#else
    return "rp2040";
#endif
}

const char *config_video_name() {
#if defined(TFT)
    return "TFT";
#elif defined(SOFTTV)
    return "TV-SOFT";
#elif defined(TV)
    return "TV";
#elif defined(HDMI)
    return "HDMI";
#else
    return "VGA";
#endif
}

static void config_file_path(char *path, size_t size, const char *name, bool mkdirs) {
    if (mkdirs) {
        config_mkdirs();
        snprintf(path, size, CONFIG_DIR "/%s", config_platform_name());
        f_mkdir(path);
        snprintf(path, size, CONFIG_DIR "/%s/%s", config_platform_name(), config_video_name());
        f_mkdir(path);
    }
    snprintf(path, size, CONFIG_DIR "/%s/%s/%s", config_platform_name(), config_video_name(), name);
}

static struct {
    uint8_t palette, sat;
    uint16_t hue;
} palette_cfg;
static bool palette_from_game = false; // the palette in use came from the game's .ini
static bool game_ini_linked = false;

static void palette_cfg_capture() {
    palette_cfg.palette = settings.palette;
    palette_cfg.hue = settings.custom_hue;
    palette_cfg.sat = settings.custom_sat;
}

static void palette_cfg_restore() {
    settings.palette = palette_cfg.palette;
    settings.custom_hue = palette_cfg.hue;
    settings.custom_sat = palette_cfg.sat;
    palette_from_game = false;
}

static void settings_sanitize() {
    settings.version = 1;
    settings.swap_ab = settings.swap_ab ? 1 : 0;
    settings.flash_line = settings.flash_line ? 1 : 0;
    settings.flash_frame = settings.flash_frame ? 1 : 0;
    if (settings.demo_duration >= count_of(demo_seconds)) settings.demo_duration = 0;
    if (settings.demo_name > 1) settings.demo_name = 1;
    if (settings.demo_timer > 1) settings.demo_timer = 1;
    if (settings.palette > 1) settings.palette = 0;
    if (settings.custom_hue > 359) settings.custom_hue = 0;
    if (settings.custom_sat < 50 || settings.custom_sat > 150) settings.custom_sat = 100;
    if (settings.save_slot > 8) settings.save_slot = 0;
    if (settings.screen_scale > GRAPHICS_SCALE_STRETCH) settings.screen_scale = GRAPHICS_SCALE_3X;
    settings.backplane = settings.backplane ? 1 : 0;
    if (settings.backplane_skin > BACKPLANE_CUSTOM) settings.backplane_skin = BACKPLANE_LYNX_BLACK;
#if BACKPLANE
    if (!backplane_custom_available && settings.backplane_skin == BACKPLANE_CUSTOM)
        settings.backplane_skin = BACKPLANE_LYNX_BLACK;
#endif
    if (settings.gray_lines > 3) settings.gray_lines = 0;
#if HDMI
    if (settings.gray_lines) settings.gray_lines = GRAPHICS_GRAY_HORIZONTAL; // a sample is 2 pixels wide
#endif
    if (settings.gray_level > 3) settings.gray_level = 1;
    settings.tv_system = settings.tv_system ? 1 : 0;
    settings.tv_color = settings.tv_color ? 1 : 0;
}

#if BACKPLANE
/* A backplane file (.lxbp, made by tools/make_lxbp.py: the GBBP file of
 * pico-gameboy with the Lynx windows):
 *   "LXBP", version (1 byte, LXBP_VERSION) - other versions are refused;
 *   for HDMI / VGA (320 cells across), then for TV-SOFT (384 cells):
 *     32 colours (R, G, B bytes), the 2x cells, the 3x cells (W x 240 colour
 *     numbers 0..31 each, a row after row; the game window cells are unused).
 * A TV-SOFT build reads its part after the HDMI / VGA one.  Installed from the
 * file manager: copied to /.config/lynx/backplane.lxbp and selected as CUSTOM. */
#define LXBP_VERSION 1
#define LXBP_FILE CONFIG_DIR "/backplane.lxbp"
#define LXBP_TEMP CONFIG_DIR "/backplane.tmp"
#define LXBP_BACKUP CONFIG_DIR "/backplane.bak"
static constexpr uint32_t lxbp_part(const uint32_t w) { return BACKPLANE_LOADED_COLORS * 3 + 2 * w * 240; }
static constexpr uint32_t LXBP_HEADER = 5;
static constexpr uint32_t LXBP_SIZE = LXBP_HEADER + lxbp_part(320) + lxbp_part(384);

static bool lxbp_header_ok(FIL* f) {
    uint8_t h[LXBP_HEADER];
    UINT br = 0;
    return f_size(f) == LXBP_SIZE && f_lseek(f, 0) == FR_OK && f_read(f, h, sizeof h, &br) == FR_OK &&
           br == sizeof h && !memcmp(h, "LXBP", 4) && h[4] == LXBP_VERSION;
}

static bool lxbp_custom_exists() {
    FRESULT result = f_open(&file, LXBP_FILE, FA_READ);
    if (result == FR_NO_FILE && f_rename(LXBP_BACKUP, LXBP_FILE) == FR_OK)
        result = f_open(&file, LXBP_FILE, FA_READ);
    if (result != FR_OK) return false;
    const bool valid = lxbp_header_ok(&file);
    return f_close(&file) == FR_OK && valid;
}

/* the installed backplane: the part of this build, the cells of the scale */
static bool lxbp_load(const enum graphics_scale_t scale) {
    if (f_open(&file, LXBP_FILE, FA_READ) != FR_OK) return false;
    bool ok = lxbp_header_ok(&file);
    static uint8_t rgb[BACKPLANE_LOADED_COLORS * 3];
    const uint32_t part = LXBP_HEADER + (BACKPLANE_W == 384 ? lxbp_part(320) : 0);
    const UINT cells_size = BACKPLANE_W * BACKPLANE_H;
    UINT br = 0;
    ok = ok && f_lseek(&file, part) == FR_OK && f_read(&file, rgb, sizeof rgb, &br) == FR_OK && br == sizeof rgb;
    uint8_t* const buffer = ok ? backplane_buffer() : nullptr;
    ok = buffer && f_lseek(&file, part + sizeof rgb + (scale == GRAPHICS_SCALE_3X ? cells_size : 0)) == FR_OK &&
         f_read(&file, buffer, cells_size, &br) == FR_OK && br == cells_size;
    f_close(&file);
    if (ok) backplane_show_loaded(rgb);
    return ok; // otherwise the built-in one is unpacked again
}

/* the backplane of the settings: 2x and 3x; the installed file is read once,
 * until the scale changes or the built-in skin was shown */
static int8_t lxbp_shown_scale = -1; // the scale the custom cells hold (-1: none)

static void apply_backplane() {
    const auto scale = (enum graphics_scale_t)settings.screen_scale;
    const bool on = settings.backplane && scale != GRAPHICS_SCALE_STRETCH;
    if (on && settings.backplane_skin == BACKPLANE_CUSTOM) {
        if (lxbp_shown_scale == (int8_t)scale && backplane_cells) return;
        if (lxbp_load(scale)) {
            lxbp_shown_scale = (int8_t)scale;
            return;
        }
    }
    lxbp_shown_scale = -1;
    graphics_set_backplane(on, scale, BACKPLANE_LYNX_BLACK);
}

static bool lxbp_commit_install() {
    // Preserve the previous custom skin until the staged file takes its place.
    const FRESULT removed = f_unlink(LXBP_BACKUP);
    if (removed != FR_OK && removed != FR_NO_FILE) return false;
    const FRESULT backup = f_rename(LXBP_FILE, LXBP_BACKUP);
    if (backup != FR_OK && backup != FR_NO_FILE) return false;
    if (f_rename(LXBP_TEMP, LXBP_FILE) != FR_OK) {
        if (backup == FR_OK) f_rename(LXBP_BACKUP, LXBP_FILE);
        return false;
    }
    if (backup == FR_OK) f_unlink(LXBP_BACKUP);
    return true;
}

static void lxbp_try_install(const char* path) {
    const int window_w = (int)TEXTMODE_COLS < 43 ? (int)TEXTMODE_COLS : 43;
    const int window_y = (TEXTMODE_ROWS - 5) / 2;
    const int window_x = ((int)TEXTMODE_COLS - window_w) / 2;
    draw_window("Backplane", window_x, window_y, window_w, 5);

    static FIL dst; // the source is the shared file object
    const char* message = "This backplane version is unsupported";
    bool staged = false;
    bool copied = false;
    if (f_open(&file, path, FA_READ) == FR_OK) {
        if (lxbp_header_ok(&file)) {
            message = "ERROR: can't write the backplane";
            config_mkdirs();
            if (f_lseek(&file, 0) == FR_OK && f_open(&dst, LXBP_TEMP, FA_CREATE_ALWAYS | FA_WRITE) == FR_OK) {
                staged = true;
                static uint8_t chunk[512]; // one sector: f_read/f_write go through the FIL buffer anyway
                bool ok = true;
                for (UINT br = 1; ok && br;) {
                    UINT bw = 0;
                    ok = f_read(&file, chunk, sizeof chunk, &br) == FR_OK &&
                         f_write(&dst, chunk, br, &bw) == FR_OK && bw == br;
                }
                copied = f_close(&dst) == FR_OK && ok;
            }
        }
        copied = f_close(&file) == FR_OK && copied;
    }
    const bool installed = copied && lxbp_commit_install();
    if (installed) {
        message = "Custom backplane installed";
        backplane_custom_available = true;
        settings.backplane_skin = BACKPLANE_CUSTOM;
        save_config();
    } else if (staged) {
        f_unlink(LXBP_TEMP);
        backplane_custom_available = lxbp_custom_exists();
        if (!backplane_custom_available && settings.backplane_skin == BACKPLANE_CUSTOM)
            settings.backplane_skin = BACKPLANE_LYNX_BLACK;
    }
    // read again by the next game picture (the file may have changed)
    graphics_set_backplane(false, GRAPHICS_SCALE_2X, BACKPLANE_LYNX_BLACK);
    lxbp_shown_scale = -1;
    draw_text(message, window_x + 1, window_y + 2, installed ? 10 : 13, 1);
    sleep_ms(2000);
}
#endif

void load_config() {
    UINT bytes_read = 0;
    config_file_path(pathname, sizeof(pathname), "emulator.cfg", false);
    if (FR_OK == f_open(&file, pathname, FA_READ)) {
        SETTINGS loaded = settings;
        f_read(&file, &loaded, sizeof(loaded), &bytes_read);
        f_close(&file);
        if (bytes_read == sizeof(loaded) && loaded.version == 1) settings = loaded;
    } else if (FR_OK == f_open(&file, HOME_DIR "\\emulator.cfg", FA_READ)) {
        // up to v2.1.3: swap_ab only
        bool swap_ab = false;
        f_read(&file, &swap_ab, sizeof(swap_ab), &bytes_read);
        f_close(&file);
        settings.swap_ab = swap_ab;
    }
#if BACKPLANE
    backplane_custom_available = lxbp_custom_exists();
#endif
    settings_sanitize();
    palette_cfg_capture();
    palette_from_game = false;
}

void save_config() {
    settings_sanitize();
    if (sd_mount() != FR_OK) return;
    config_file_path(pathname, sizeof(pathname), "emulator.cfg", true);
    if (FR_OK == f_open(&file, pathname, FA_CREATE_ALWAYS | FA_WRITE)) {
        // a game's linked palette is not the palette of the settings
        if (!palette_from_game) palette_cfg_capture();
        SETTINGS out = settings;
        out.palette = palette_cfg.palette;
        out.custom_hue = palette_cfg.hue;
        out.custom_sat = palette_cfg.sat;
        UINT bytes_written;
        f_write(&file, &out, sizeof(out), &bytes_written);
        f_close(&file);
    }
}

static bool game_palette_ini_path(char* path, size_t size) {
    if (!rom_size || !filename[0]) return false;
    char basename[128];
    snprintf(basename, sizeof(basename), "%.127s", filename);
    char* dot = strrchr(basename, '.');
    if (dot && dot != basename) *dot = '\0';
    return snprintf(path, size, CONFIG_DIR "/%s.ini", basename) > 0;
}

static char ini_path[160]; // static: a small core0 stack

static bool game_palette_ini_exists() {
    char *path = ini_path;
    return game_palette_ini_path(path, sizeof(ini_path)) && FR_OK == f_stat(path, &lynx_info);
}

static bool write_game_palette_ini() {
    char *path = ini_path;
    if (!game_palette_ini_path(path, sizeof(ini_path))) return false;
    config_mkdirs();
    char data[96];
    const int len = snprintf(data, sizeof(data), "[palette]\r\npalette=%u\r\nhue=%u\r\nsat=%u\r\n",
                             (unsigned)settings.palette, (unsigned)settings.custom_hue,
                             (unsigned)settings.custom_sat);
    if (len <= 0 || (size_t)len >= sizeof(data)) return false;
    if (FR_OK != f_open(&file, path, FA_CREATE_ALWAYS | FA_WRITE)) return false;
    UINT written = 0;
    const FRESULT fr = f_write(&file, data, (UINT)len, &written);
    const FRESULT close_fr = f_close(&file);
    return fr == FR_OK && written == (UINT)len && close_fr == FR_OK;
}

static bool load_game_palette_ini() {
    char *path = ini_path;
    if (!game_palette_ini_path(path, sizeof(ini_path))) return false;
    if (FR_OK != f_open(&file, path, FA_READ)) return false;
    char data[96] = { 0 };
    UINT bytes_read = 0;
    const FRESULT fr = f_read(&file, data, sizeof(data) - 1, &bytes_read);
    f_close(&file);
    if (fr != FR_OK || bytes_read == 0) return false;
    unsigned palette, hue, sat;
    if (3 != sscanf(data, "[palette]\r\npalette=%u\r\nhue=%u\r\nsat=%u", &palette, &hue, &sat))
        return false;
    if (palette > 1 || hue > 359 || sat < 50 || sat > 150) return false;
    settings.palette = (uint8_t)palette;
    settings.custom_hue = (uint16_t)hue;
    settings.custom_sat = (uint8_t)sat;
    return true;
}

static void apply_game_palette_on_load() {
    // Every game starts from the palette of the settings, not from the
    // previous game's linked one.  A linked .ini then sets this game's only.
    palette_cfg_restore();
    palette_temp_active = false;
    game_ini_linked = game_palette_ini_exists();
    palette_from_game = load_game_palette_ini();
    palette_apply();
}

static void link_game_palette() {
    if (write_game_palette_ini()) {
        game_ini_linked = true;
        palette_from_game = true;
    }
}

static bool game_ini_action() {
    char *path = ini_path;
    if (!game_palette_ini_path(path, sizeof(ini_path))) return false;
    if (game_ini_linked) {
        const FRESULT fr = f_unlink(path);
        if (fr == FR_OK || fr == FR_NO_FILE) {
            game_ini_linked = false;
            if (palette_from_game) palette_cfg_restore(); // back to the palette of the settings
        }
    } else {
        link_game_palette();
    }
    palette_apply();
    return false;
}

/* "Unlink all sticky game palettes": the game .ini files are moved to
   /.config/lynx/unlinked/ (kept on the card, can be moved back) */
static unsigned unlink_all_game_palettes() {
    static const char unlinked[] = CONFIG_DIR "/unlinked";
    static DIR dir;
    static char to[320];
    unsigned moved = 0;
    if (sd_mount() != FR_OK) return 0;
    config_mkdirs();
    f_mkdir(unlinked);
    if (f_opendir(&dir, CONFIG_DIR) != FR_OK) return 0;
    while (f_readdir(&dir, &lynx_info) == FR_OK && lynx_info.fname[0]) {
        if (lynx_info.fattrib & AM_DIR) continue;
        const size_t len = strlen(lynx_info.fname);
        if (len < 5 || strcasecmp(lynx_info.fname + len - 4, ".ini") != 0) continue;
        snprintf(pathname, sizeof(pathname), CONFIG_DIR "/%s", lynx_info.fname);
        snprintf(to, sizeof(to), "%s/%s", unlinked, lynx_info.fname);
        f_unlink(to); // an older copy of the same game
        if (f_rename(pathname, to) == FR_OK) ++moved;
    }
    f_closedir(&dir);
    if (game_ini_linked) {
        game_ini_linked = false;
        if (palette_from_game) palette_cfg_restore();
    }
    palette_apply();
    return moved;
}

/* F6..F9 in the game */
static void handle_palette_hotkeys() {
    bool changed = false;
    if (palette_random_requested) { // F6: shown only, the menu's palette kept
        palette_random_requested = false;
        palette_random_turn(palette_temp_hue, palette_temp_sat);
        palette_temp_active = true;
        changed = true;
    }
    if (palette_random_persist_requested) { // F7: a random CUSTOM, linked to the game
        palette_random_persist_requested = false;
        uint16_t hue;
        uint8_t sat;
        palette_random_turn(hue, sat); // SETTINGS is packed: no references to its fields
        settings.palette = 1;
        settings.custom_hue = hue;
        settings.custom_sat = sat;
        palette_temp_active = false;
        link_game_palette();
        changed = true;
    }
    if (palette_save_requested) { // F8: the palette on screen, linked to the game
        palette_save_requested = false;
        if (palette_temp_active) { // an F6 palette becomes the game's CUSTOM one
            settings.palette = 1;
            settings.custom_hue = palette_temp_hue;
            settings.custom_sat = palette_temp_sat;
            palette_temp_active = false;
        }
        link_game_palette();
        changed = true;
    }
    if (palette_default_requested) { // F9: the console's colours, shown only
        palette_default_requested = false;
        settings.palette = 0;
        palette_temp_active = false;
        changed = true;
    }
    if (changed) palette_apply();
}

/* ------------------------------------------------------------------------
 * Save states: /.config/lynx/<cartridge>.save, <cartridge>_<slot>.save (up
 * to v2.1.3 \LYNX\..., still read); the movie position after the state.
 * ---------------------------------------------------------------------- */
static void state_path(char *path, size_t size, bool legacy) {
    const char *dir = legacy ? HOME_DIR : CONFIG_DIR;
    const char sep = legacy ? '\\' : '/';
    if (settings.save_slot) snprintf(path, size, "%s%c%s_%d.save", dir, sep, filename, settings.save_slot);
    else snprintf(path, size, "%s%c%s.save", dir, sep, filename);
}

bool save() {
    if (!rom_size || !lynx) return false;
    if (replay_mode == REPLAY_RECORD)
        replay_checkpoint();
    const replay_state_t replay_state = replay_make_state();
    config_mkdirs();
    state_path(pathname, sizeof(pathname), false);
    if (FR_OK != f_open(&file, pathname, FA_CREATE_ALWAYS | FA_WRITE)) return false;
    lynx->ContextSave(&file);
    UINT wb;
    f_write(&file, &replay_state, sizeof(replay_state), &wb);
    return f_close(&file) == FR_OK;
}

bool load() {
    if (!rom_size || !lynx) return false;
    state_path(pathname, sizeof(pathname), false);
    if (f_open(&file, pathname, FA_READ) != FR_OK) {
        state_path(pathname, sizeof(pathname), true); // a state of an older version
        if (f_open(&file, pathname, FA_READ) != FR_OK) return false;
    }
    lynx->ContextLoad(&file);
    replay_state_t replay_state = {};
    UINT rb;
    f_read(&file, &replay_state, sizeof(replay_state), &rb);
    f_close(&file);
    replay_restore_state(replay_state); // the movie is cut at the state ("cancelled future")
    return true;
}

/* Quick save / load from the gamepad, as in pico-nes: START+DOWN saves,
   START+UP loads the current slot.  START/UP/DOWN are then hidden from the
   game until each of them is released. */
static uint8_t quick_mask = 0; // 1 START, 2 UP, 4 DOWN
static void quick_save_load(input_bits_t &pad) {
    if (!pad.start) quick_mask &= (uint8_t)~1u;
    if (!pad.up) quick_mask &= (uint8_t)~2u;
    if (!pad.down) quick_mask &= (uint8_t)~4u;
    // START+SELECT is the menu, UP+DOWN together is ambiguous
    if (pad.start && !pad.select && !(quick_mask & 1u) && pad.up != pad.down) {
        if (pad.down) save();
        else load();
        quick_mask = (uint8_t)(1u | (pad.up ? 2u : 0) | (pad.down ? 4u : 0));
    }
    if (quick_mask & 1u) pad.start = false;
    if (quick_mask & 2u) pad.up = false;
    if (quick_mask & 4u) pad.down = false;
}

/* ------------------------------------------------------------------------
 * Clocks (CPU, VREG, flash), as in the other murmHandheld emulators:
 * /.config/lynx/<platform>/<video>/clocks.cfg
 * ---------------------------------------------------------------------- */
#if PICO_RP2350
static const uint16_t cpu_freqs[] = { 252, 366, 378, 396, 404, 408, 412, 416, 420, 424, 432, 460, 504 };
static const uint16_t flash_opts[] = { 66, 84, 100, 133, 166 };
static const int16_t volt_opts[] = { CLOCKS_VOLTAGE_AUTO, VREG_VOLTAGE_1_30, VREG_VOLTAGE_1_35,
    VREG_VOLTAGE_1_40, VREG_VOLTAGE_1_50, VREG_VOLTAGE_1_60, VREG_VOLTAGE_1_65,
    VREG_VOLTAGE_1_70, VREG_VOLTAGE_1_80 };
static const char* const volt_labels[] = { "Auto", "1.30 V", "1.35 V", "1.40 V", "1.50 V",
    "1.60 V", "1.65 V", "1.70 V", "1.80 V" };
#define CONFIG_FLASH_KEY "flash_freq"
#else
static const uint16_t cpu_freqs[] = { 252, 366, 378, 396, 404, 408, 412, 416, 420, 424, 432, 460 };
static const uint16_t flash_opts[] = { 2, 4, 6, 8 };
static const int16_t volt_opts[] = { CLOCKS_VOLTAGE_AUTO };
#define CONFIG_FLASH_KEY "flash_div"
#endif

struct clock_settings_t {
    uint16_t cpu, flash;
    int16_t voltage;
    bool operator==(const clock_settings_t& o) const {
        return cpu == o.cpu && flash == o.flash && voltage == o.voltage;
    }
};

// 252 MHz: the firmware's former start clock (Overclocking: 252)
static constexpr clock_settings_t clocks_default = { 252, CLOCKS_FLASH_DEFAULT, CLOCKS_VOLTAGE_AUTO };
static clock_settings_t clocks_now = clocks_default;

template<typename T, size_t N>
static uint8_t clock_index(const T (&values)[N], int value, uint8_t fallback = 0xff) {
    for (size_t i = 0; i < N; ++i)
        if (values[i] == value) return (uint8_t)i;
    return fallback;
}

static bool clocks_load_config(clock_settings_t& result) {
    config_file_path(pathname, sizeof pathname, "clocks.cfg", false);
    if (f_open(&file, pathname, FA_READ) != FR_OK) return false;
    char data[96] = {};
    UINT got = 0;
    const FRESULT fr = f_read(&file, data, sizeof data - 1, &got);
    const FRESULT close_fr = f_close(&file);
    if (fr != FR_OK || close_fr != FR_OK || !got || got == sizeof data - 1) return false;
    unsigned cpu, flash;
    int voltage;
    if (sscanf(data, "cpu_freq=%u\n" CONFIG_FLASH_KEY "=%u\nvoltage=%d", &cpu, &flash, &voltage) != 3)
        return false;
    if (clock_index(cpu_freqs, (int)cpu) == 0xff || clock_index(flash_opts, (int)flash) == 0xff ||
        clock_index(volt_opts, voltage) == 0xff)
        return false;
    result = { (uint16_t)cpu, (uint16_t)flash, (int16_t)voltage };
    return true;
}

static bool clocks_save_config() {
    char data[96];
    if (sd_mount() != FR_OK) return false;
    config_file_path(pathname, sizeof pathname, "clocks.cfg", true);
    const int len = snprintf(data, sizeof data, "cpu_freq=%u\r\n" CONFIG_FLASH_KEY "=%u\r\nvoltage=%d\r\n",
        (unsigned)clocks_now.cpu, (unsigned)clocks_now.flash, (int)clocks_now.voltage);
    if (len <= 0 || len >= (int)sizeof data) return false;
    if (f_open(&file, pathname, FA_CREATE_ALWAYS | FA_WRITE) != FR_OK) return false;
    UINT written = 0;
    const FRESULT fr = f_write(&file, data, (UINT)len, &written);
    const FRESULT close_fr = f_close(&file);
    return fr == FR_OK && close_fr == FR_OK && written == (UINT)len;
}

/* clk_sys, the core voltage and the flash clock while everything runs (as
 * pico-gameboy): core 1 waits in RAM while the flash timing changes, then
 * every divider derived from clk_sys is set again */
static bool clocks_apply(const clock_settings_t& s) {
    const bool core1 = render_ready; // core 1 has started: the lockout has its victim
    if (core1) multicore_lockout_start_blocking();
    const bool ok = clocks_set(s.cpu, s.flash, s.voltage);
    if (ok) {
        clocks_now = s;
        graphics_reclock();
        i2s_reclock(&i2s_config);
        ch_services_reclock(); // gamepad, keyboard and SD of Common
    }
    if (core1) multicore_lockout_end_blocking();
    return ok;
}

enum : uint8_t {
    MENU_BTN_UP     = 1u << 0,
    MENU_BTN_DOWN   = 1u << 1,
    MENU_BTN_LEFT   = 1u << 2,
    MENU_BTN_RIGHT  = 1u << 3,
    MENU_BTN_START  = 1u << 4,
    MENU_BTN_SELECT = 1u << 5,
    MENU_BTN_BACK   = 1u << 6,
    MENU_BTN_A      = 1u << 7
};

static uint8_t menu_buttons() {
    uint8_t buttons = 0; // gamepad1_bits holds the keyboard too
    if (gamepad1_bits.up) buttons |= MENU_BTN_UP;
    if (gamepad1_bits.down) buttons |= MENU_BTN_DOWN;
    if (gamepad1_bits.left) buttons |= MENU_BTN_LEFT;
    if (gamepad1_bits.right) buttons |= MENU_BTN_RIGHT;
    if (gamepad1_bits.start) buttons |= MENU_BTN_START;
    if (gamepad1_bits.select) buttons |= MENU_BTN_SELECT;
    if (gamepad1_bits.b) buttons |= MENU_BTN_BACK;
    if (gamepad1_bits.a) buttons |= MENU_BTN_A;
    return buttons;
}

static void __noinline clocks_menu() {
    enum { ITEM_CPU, ITEM_VOLT, ITEM_FLASH };
    uint8_t items[3];
    unsigned count = 0;
    items[count++] = ITEM_CPU;
#if PICO_RP2350
    items[count++] = ITEM_VOLT;
#endif
    items[count++] = ITEM_FLASH;

    uint8_t cpu_idx, flash_idx, volt_idx;
    const auto sync = [&]() {
        cpu_idx = clock_index(cpu_freqs, clocks_now.cpu, 0);
        flash_idx = clock_index(flash_opts, clocks_now.flash, 0);
        volt_idx = clock_index(volt_opts, clocks_now.voltage, 0);
    };
    sync();
    bool applied = false;
    unsigned cursor = 0;
    uint8_t previous = menu_buttons();
    draw_window("Clocks", 0, 0, TEXTMODE_COLS, TEXTMODE_ROWS);
    for (;;) {
        const uint8_t held = menu_buttons();
        const uint8_t pressed = held & ~previous;
        previous = held;
        // B, or Select / Esc / Backspace, or F10
        if ((pressed & (MENU_BTN_BACK | MENU_BTN_SELECT)) || filebrowser_toggle_requested) {
            filebrowser_toggle_requested = false;
            if (applied && !clocks_save_config()) {
                draw_text("Clock settings not saved!", 2, 22, 12, 0);
                sleep_ms(1200);
            }
            return;
        }
        if ((pressed & MENU_BTN_DOWN) && cursor + 1 < count) ++cursor;
        if ((pressed & MENU_BTN_UP) && cursor) --cursor;
        uint8_t* value = &cpu_idx;
        unsigned max = count_of(cpu_freqs) - 1;
        switch (items[cursor]) {
            case ITEM_VOLT: value = &volt_idx; max = count_of(volt_opts) - 1; break;
            case ITEM_FLASH: value = &flash_idx; max = count_of(flash_opts) - 1; break;
            default: break;
        }
        if ((pressed & MENU_BTN_RIGHT) && *value < max) ++*value;
        if ((pressed & MENU_BTN_LEFT) && *value) --*value;
        if (pressed & (MENU_BTN_A | MENU_BTN_START)) {
            const clock_settings_t selected = { cpu_freqs[cpu_idx], flash_opts[flash_idx], volt_opts[volt_idx] };
            if (clocks_apply(selected)) {
                applied = true;
                draw_text("Applied                    ", 2, 22, 10, 0);
            } else {
                draw_text("PLL cannot make this clock ", 2, 22, 12, 0);
            }
            sync();
        }
        const auto colour = [&](uint8_t i) { return items[cursor] == i ? 0 : 7; };
        const auto bg = [&](uint8_t i) { return items[cursor] == i ? 15 : 0; };
        char line[40];
        snprintf(line, sizeof line, "CPU clock: %3u MHz", (unsigned)cpu_freqs[cpu_idx]);
        draw_text(line, 2, 2, colour(ITEM_CPU), bg(ITEM_CPU));
#if PICO_RP2350
        snprintf(line, sizeof line, "Voltage:   %-6s", volt_labels[volt_idx]);
        draw_text(line, 2, 3, colour(ITEM_VOLT), bg(ITEM_VOLT));
#endif
        snprintf(line, sizeof line, "  VREG: %4lu mV     ", (unsigned long)clocks_voltage_mv());
        draw_text(line, 2, 4, 6, 0);
#if PICO_RP2350
        snprintf(line, sizeof line, "Flash max: %3u MHz", (unsigned)flash_opts[flash_idx]);
#else
        snprintf(line, sizeof line, "Flash div: %3u    ", (unsigned)flash_opts[flash_idx]);
#endif
        draw_text(line, 2, 6, colour(ITEM_FLASH), bg(ITEM_FLASH));
        snprintf(line, sizeof line, "  Flash: %3lu MHz     ",
                 (unsigned long)((clocks_flash_hz() + MHZ / 2) / MHZ));
        draw_text(line, 2, 7, 6, 0);
        draw_text("Left/Right: change A/Start: apply", 2, 12, 7, 0);
        draw_text("B/Esc: back and save applied clocks", 2, 13, 7, 0);
        draw_text("No picture: Ctrl+Home to reset", 2, 18, 7, 0);
        draw_text("Or hold Select while powering on", 2, 19, 7, 0);
        sleep_ms(25);
    }
}

enum menu_type_e {
    NONE,
    INT,
    TEXT,
    ARRAY,
    RETURN,
    ROM_SELECT,
    START_RECORD,
    PLAY_RECORD,
    START_DEMO,
    CLOCKS,
    GAME_INI,
    UNLINK_ALL,
    HARD_RESET,
};

typedef bool (*menu_callback_t)();

typedef struct __attribute__((__packed__)) {
    const char *text;
    menu_type_e type;
    const void *value;
    menu_callback_t callback;
    uint8_t max_value;
    char value_list[8][12];
} MenuItem;

/* The order of the murmHandheld menu (Game Boy, WonderSwan, Gamate,
   Supervision, NES, SMS, Lynx): game actions first, then Demo, the settings,
   Hard Reset last.  At most TEXTMODE_ROWS - 2 lines (the title and the build). */
static const MenuItem menu_items[] = {
    { "Return to game", RETURN, nullptr, nullptr, 0, {} },
    { "Save state: %i", INT, &settings.save_slot, &save, 8, {} },
    { "Load state: %i", INT, &settings.save_slot, &load, 8, {} },
    { "Reset to ROM select", ROM_SELECT, nullptr, nullptr, 0, {} },
    { "Start recording game", START_RECORD, nullptr, nullptr, 0, {} },
    { "Play recording game", PLAY_RECORD, nullptr, nullptr, 0, {} },
    { "", NONE, nullptr, nullptr, 0, {} },
    { "Demo time:      %s", ARRAY, &settings.demo_duration, nullptr, 7,
      { "15 sec", "30 sec", "45 sec", "1 min", "2 min", "3 min", "5 min", "10 min" } },
    { "Demo name OSD:  %s", ARRAY, &settings.demo_name, nullptr, 1, { "OFF", "ON " } },
    { "Demo timer OSD: %s", ARRAY, &settings.demo_timer, nullptr, 1, { "OFF", "ON " } },
    { "Start Demo", START_DEMO, nullptr, nullptr, 0, {} },
    { "", NONE, nullptr, nullptr, 0, {} },
    { "Swap AB <> BA: %s", ARRAY, &settings.swap_ab, nullptr, 1, { "NO ", "YES" } },
#if SOFTTV
    { "TV system: %s", ARRAY, &settings.tv_system, nullptr, 1, { "PAL ", "NTSC" } },
    { "Colors: %s", ARRAY, &settings.tv_color, nullptr, 1, { "NO ", "YES" } },
#endif
#if VGA || HDMI || SOFTTV
    { "Screen: %s", ARRAY, &settings.screen_scale, nullptr, 2, { "2x  ", "3x  ", "Full" } },
#endif
#if BACKPLANE
    { "Backplane: %s", ARRAY, &settings.backplane, nullptr, 1, { "OFF", "ON " } },
    { "Skin: %s", ARRAY, &settings.backplane_skin, nullptr, BACKPLANE_CUSTOM, { "Black ", "CUSTOM" } },
#endif
#if VGA
    { "Gray lines: %s", ARRAY, &settings.gray_lines, nullptr, 3,
      { "No        ", "Vertical  ", "Horizontal", "Both      " } },
#elif HDMI
    { "Gray lines: %s", ARRAY, &settings.gray_lines, nullptr, GRAPHICS_GRAY_HORIZONTAL,
      { "OFF", "", "ON " } },
#endif
#if VGA || HDMI
    { "Gray level: %s", ARRAY, &settings.gray_level, nullptr, 3, { "0", "1", "2", "3" } },
#endif
#if VGA
    { "Flash line: %s", ARRAY, &settings.flash_line, nullptr, 1, { "NO ", "YES" } },
    { "Flash frame: %s", ARRAY, &settings.flash_frame, nullptr, 1, { "NO ", "YES" } },
#endif
    { "Palette: %s", ARRAY, &settings.palette, nullptr, 1, { "Original", "CUSTOM  " } },
    { "", GAME_INI, nullptr, &game_ini_action, 0, {} },
    { "Clocks", CLOCKS, nullptr, nullptr, 0, {} },
    { "Unlink all sticky game palettes", UNLINK_ALL, nullptr, nullptr, 0, {} },
    { "Hard Reset", HARD_RESET, nullptr, nullptr, 0, {} },
};
#define MENU_ITEMS_NUMBER (sizeof(menu_items) / sizeof (MenuItem))
static_assert(MENU_ITEMS_NUMBER <= TEXTMODE_ROWS - 2, "the menu must fit the screen");

static bool menu_from_browser = false;  // the menu was opened by F10 in the browser
static bool menu_relaunch_rom = false;  // Start/Play recording: the cartridge starts again

/* the items that need the running cartridge are grey without it */
static bool menu_item_available(const MenuItem &item, const bool running) {
    if (item.type == NONE) return false;
    if (item.type == RETURN) return running;
    if (item.callback == &save || item.callback == &load || item.type == GAME_INI)
        return running && rom_size;
#if BACKPLANE
    // the picture is around 2x and 3x only; CUSTOM needs an installed file
    if (item.value == &settings.backplane) return settings.screen_scale != GRAPHICS_SCALE_STRETCH;
    if (item.value == &settings.backplane_skin)
        return settings.backplane && settings.screen_scale != GRAPHICS_SCALE_STRETCH;
#endif
#if VGA || HDMI
    if (item.value == &settings.gray_level)
        return settings.gray_lines && settings.screen_scale != GRAPHICS_SCALE_STRETCH;
#endif
    if (item.type == START_RECORD || item.type == PLAY_RECORD)
        return menu_from_browser ? is_rom_filename(fb_location.filename)
                                 : running && rom_size && !rom_image_damaged;
    return true;
}

static void menu_draw_frame() {
    clrScr(0);
    char line[TEXT_BUFFER_COLS + 48]; // cut to the screen width
    snprintf(line, sizeof(line), ":: %s ::", PICO_PROGRAM_NAME);
    line[TEXTMODE_COLS - 1] = '\0';
    draw_text(line, TEXTMODE_COLS / 2 - strlen(line) / 2, 0, 11, 1);
    snprintf(line, sizeof(line), ":: %s build %s %s ::", PICO_PROGRAM_VERSION_STRING, __DATE__,
             __TIME__);
    line[TEXTMODE_COLS - 1] = '\0';
    draw_text(line, TEXTMODE_COLS / 2 - strlen(line) / 2, TEXTMODE_ROWS - 1, 11, 1);
}

static void __noinline menu_message(const char *text) {
    char line[TEXT_BUFFER_COLS + 1];
    snprintf(line, sizeof(line), " %s ", text);
    draw_text(line, 1, TEXTMODE_ROWS - 1, 12, 1);
    sleep_ms(1300);
}

/* The settings: START+SELECT in the game (running), F10 / Menu in the
   browser.  reboot: back to the browser or a new cartridge start. */
static void eeprom_flush();

void __noinline menu(bool running = true) {
    if (running) eeprom_flush(); // the game's EEPROM before anything else
    bool exit = false;
    graphics_set_mode(TEXTMODE_DEFAULT);
    menu_draw_frame();
    /* a launcher started this firmware (/.firmware): Hard Reset returns there */
    const bool return_to_launcher =
#if CH_EMBEDDED_RESIDENT
        !lynx_direct_boot() && // nobody to return to: the marker is a leftover
#endif
        f_stat("/.firmware", &lynx_info) == FR_OK && !(lynx_info.fattrib & AM_DIR);
    const uint8_t palette_before[3] = { settings.palette, (uint8_t)(settings.custom_hue >> 1),
                                        settings.custom_sat };
    unsigned current_item = 0;
    while (!menu_item_available(menu_items[current_item], running))
        current_item = (current_item + 1) % MENU_ITEMS_NUMBER;
    // the START+SELECT that opened the menu does not act in it
    bool wait_release = true;
    uint8_t previous = menu_buttons();
    filebrowser_toggle_requested = false;

    while (!exit) {
        sleep_ms(25);
        if (filebrowser_toggle_requested) { // F10: game -> browser -> settings -> game
            filebrowser_toggle_requested = false;
            break;
        }
        const uint8_t held = menu_buttons();
        uint8_t pressed = held & (uint8_t)~previous;
        previous = held;
        if (wait_release) {
            pressed = 0;
            if (!(held & (MENU_BTN_START | MENU_BTN_SELECT))) wait_release = false;
        }
        const bool activate = (pressed & MENU_BTN_START) && !(held & MENU_BTN_SELECT);
        if (pressed & (MENU_BTN_DOWN | MENU_BTN_UP)) {
            const int dir = (pressed & MENU_BTN_DOWN) ? 1 : -1;
            for (unsigned n = 0; n < MENU_ITEMS_NUMBER; ++n) {
                current_item = (current_item + MENU_ITEMS_NUMBER + dir) % MENU_ITEMS_NUMBER;
                if (menu_item_available(menu_items[current_item], running)) break;
            }
        }
        for (unsigned i = 0; i < MENU_ITEMS_NUMBER; i++) {
            const uint8_t y = i + ((TEXTMODE_ROWS - MENU_ITEMS_NUMBER) >> 1);
            const uint8_t x = TEXTMODE_COLS / 2 - 12;
            uint8_t color = menu_item_available(menu_items[i], running) ? 0xFF : 6;
            uint8_t bg_color = 0x00;
            if (current_item == i) {
                color = 0x01;
                bg_color = 0xFF;
            }
            const MenuItem *item = &menu_items[i];
            if (i == current_item) {
                switch (item->type) {
                    case INT:
                    case ARRAY:
                        if (item->max_value != 0) {
                            auto *value = (uint8_t *) item->value;
#if HDMI
                            // HDMI: the gray lines are horizontal or none (a sample is 2 pixels wide)
                            const uint8_t step = value == &settings.gray_lines ? GRAPHICS_GRAY_HORIZONTAL : 1;
#else
                            const uint8_t step = 1;
#endif
                            if ((pressed & MENU_BTN_RIGHT) && *value + step <= item->max_value) *value += step;
                            if ((pressed & MENU_BTN_LEFT) && *value >= step) *value -= step;
#if BACKPLANE
                            if (value == &settings.backplane_skin && !backplane_custom_available)
                                *value = BACKPLANE_LYNX_BLACK;
#endif
                        }
                        break;
                    case RETURN:
                        if (activate) exit = true;
                        break;
                    case ROM_SELECT:
                        if (activate) {
                            reboot = true;
                            exit = true;
                        }
                        break;
                    case START_RECORD:
                    case PLAY_RECORD:
                        if (activate) {
                            if (menu_from_browser) {
                                // the cartridge under the browser cursor (as R / P)
                                snprintf(pathname, sizeof(pathname), "%s\\%s", fb_location.directory, fb_location.filename);
                                const bool loaded = filebrowser_loadfile(pathname);
                                menu_draw_frame();
                                while (menu_buttons() & MENU_BTN_START) sleep_ms(10);
                                previous = menu_buttons();
                                if (!loaded) break;
                            }
                            replay_start_mode = item->type == START_RECORD ? REPLAY_START_RECORD
                                                                           : REPLAY_START_PLAYBACK;
                            menu_relaunch_rom = true;
                            demo_active = demo_requested = demo_advance_pending = false;
                            reboot = true;
                            exit = true;
                        }
                        break;
                    case START_DEMO:
                        if (activate) {
                            // the directory of the running cartridge, or the browser's one
                            snprintf(demo_dir, sizeof(demo_dir), "%s",
                                     running && !menu_from_browser && rom_size ? rom_dir
                                                                              : fb_location.directory);
                            demo_requested = true;
                            reboot = true;
                            exit = true;
                        }
                        break;
                    case CLOCKS:
                        if (activate) {
                            clocks_menu();
                            menu_draw_frame();
                            previous = menu_buttons();
                        }
                        break;
                    case UNLINK_ALL:
                        if (activate) {
                            char line[TEXT_BUFFER_COLS];
                            snprintf(line, sizeof(line), "Unlinked: %u (to " CONFIG_DIR "/unlinked)",
                                     unlink_all_game_palettes());
                            while (menu_buttons() & MENU_BTN_START) sleep_ms(10);
                            menu_message(line);
                            menu_draw_frame();
                            previous = menu_buttons();
                        }
                        break;
                    case HARD_RESET:
                        if (activate) {
                            // START held during the launcher's boot selects its USB mode
                            while (menu_buttons() & MENU_BTN_START) sleep_ms(10);
                            const FRESULT fr = return_to_launcher ? f_unlink("/.firmware") : FR_OK;
                            if (fr == FR_OK || fr == FR_NO_FILE) {
                                replay_stop();
                                save_config();
                                lynx_safe_reset();
                            }
                            menu_message("Cannot remove /.firmware");
                            menu_draw_frame();
                            previous = menu_buttons();
                        }
                        break;
                    default:
                        break;
                }
                if (nullptr != item->callback && activate) {
                    if (item->type == GAME_INI) item->callback();
                    else exit = item->callback();
                }
            }
            static char result[TEXT_BUFFER_COLS + 1];
            switch (item->type) {
                case INT:
                    snprintf(result, TEXTMODE_COLS, item->text, *(uint8_t *) item->value);
                    break;
                case ARRAY:
                    snprintf(result, TEXTMODE_COLS, item->text, item->value_list[*(uint8_t *) item->value]);
                    break;
                case GAME_INI:
                    snprintf(result, TEXTMODE_COLS, "%s", game_ini_linked ? "Unlink game palette  "
                                                                          : "Link palette to game ");
                    break;
                case HARD_RESET:
                    snprintf(result, TEXTMODE_COLS, "%s", return_to_launcher ? "Return to launcher" : item->text);
                    break;
                default:
                    snprintf(result, TEXTMODE_COLS, "%s", item->text);
            }
            draw_text(result, x, y, color, bg_color);
        }
        if ((pressed & MENU_BTN_BACK) || ((pressed & MENU_BTN_SELECT) && !(held & MENU_BTN_START)))
            exit = true;
    }
    const uint8_t palette_after[3] = { settings.palette, (uint8_t)(settings.custom_hue >> 1),
                                       settings.custom_sat };
    if (memcmp(palette_before, palette_after, sizeof(palette_after)) != 0) {
        palette_temp_active = false;
        // a game's linked palette changed in the menu stays the game's one
        if (palette_from_game && game_ini_linked) write_game_palette_ini();
    }
    save_config();
    palette_apply();
    graphics_set_flashmode(settings.flash_line, settings.flash_frame);
    if (running && !reboot) graphics_game_mode();
}

/* Renderer loop on Pico's second core: the display (the frames in the
   vertical blank), and Common's keyboard, gamepads and USB host */
void __time_critical_func(render_core)() {
    multicore_lockout_victim_init();

    graphics_set_buffer((uint8_t *)frames[frame_front], LYNX_W, LYNX_H);
    graphics_set_textbuffer((uint8_t *)SCREEN);
    graphics_init();
    graphics_set_bgcolor(0x000000);
#if HDMI
    graphics_set_offset((320 - LYNX_W) / 2, (240 - LYNX_H) / 2); // 2x: the window of the backplane
#endif
#if !(VGA || HDMI || SOFTTV)
    graphics_set_palette(OSD_FG, RGB888(255, 255, 255));
    graphics_set_palette(OSD_BG, RGB888(0, 0, 0));
#endif
    graphics_set_flashmode(settings.flash_line, settings.flash_frame);
    graphics_set_mode(TEXTMODE_DEFAULT);
    render_ready = true;
    sem_release(&vga_start_semaphore);

#define frame_tick (16666)
    uint64_t tick = time_us_64();
    uint64_t last_input_tick = tick;
#ifdef TFT
    uint64_t last_renderer_tick = tick;
#else
    uint32_t frame_count = graphics_frame_count;
#endif
    while (true) {
#ifdef TFT
        if (tick >= last_renderer_tick + frame_tick) {
            frame_show();
            refresh_lcd();
            last_renderer_tick = tick;
        }
#else
        if (frame_count != graphics_frame_count) {
            frame_count = graphics_frame_count; // the vertical blank of the display
            frame_show();
        }
#endif
        if (tick >= last_input_tick + frame_tick) {
            nespad_tick();
            last_input_tick = tick;
        }
        tick = time_us_64();
        ch_services_keyboard_poll();
        tight_loop_contents();
    }

    __unreachable();
}

/* ------------------------------------------------------------------------
 * The EEPROM of a cartridge (.lnx header): /.config/lynx/<cartridge>.eep.
 * Loaded at the cartridge's start; written when its contents changed: when
 * the menu or the browser opens and every 5 s, not during the Demo or a
 * replay.
 * ---------------------------------------------------------------------- */
static uint32_t eeprom_saved_hash = 0;

static uint32_t eeprom_hash() {
    CEEPROM *e = lynx ? lynx->mEEPROM : nullptr;
    if (!e || !e->Available()) return 0;
    const uint8_t *p = (const uint8_t *)e->Data();
    uint32_t h = 2166136261u;
    for (int i = 0; i < e->Size(); ++i) h = (h ^ p[i]) * 16777619u;
    return h;
}

static void eeprom_path(char *path, size_t size) {
    snprintf(path, size, CONFIG_DIR "/%s.eep", filename);
}

static void eeprom_load() {
    CEEPROM *e = lynx ? lynx->mEEPROM : nullptr;
    if (e && e->Available() && filename[0]) {
        static FIL f;
        char path[sizeof(filename) + 24];
        eeprom_path(path, sizeof(path));
        if (f_open(&f, path, FA_READ) == FR_OK) {
            UINT rb;
            f_read(&f, e->Data(), (UINT)e->Size(), &rb);
            f_close(&f);
        }
    }
    eeprom_saved_hash = eeprom_hash();
}

static void eeprom_flush() {
    CEEPROM *e = lynx ? lynx->mEEPROM : nullptr;
    if (!rom_size || !e || !e->Available() || demo_active || replay_mode == REPLAY_PLAYBACK) return;
    const uint32_t hash = eeprom_hash();
    if (hash == eeprom_saved_hash) return;
    config_mkdirs();
    static FIL f;
    char path[sizeof(filename) + 24];
    eeprom_path(path, sizeof(path));
    if (f_open(&f, path, FA_CREATE_ALWAYS | FA_WRITE) != FR_OK) return;
    UINT wb;
    const FRESULT fr = f_write(&f, e->Data(), (UINT)e->Size(), &wb);
    if (f_close(&f) == FR_OK && fr == FR_OK && wb == (UINT)e->Size())
        eeprom_saved_hash = hash;
}

alignas(4) static int16_t audio_buffer[AUDIO_BUFFER_LENGTH];

/* After the menu, the browser and a cartridge start: a START held there is
   not a press in the game */
static bool start_hold = false;
static void pause_input_resync() {
    start_hold = gamepad1_bits.start;
}

/* The buttons of one frame (core0, before UpdateFrame): recorded or replayed;
   quick save / load.  START is OPTION 2, SELECT OPTION 1, P PAUSE. */
static void frame_input() {
    input_bits_t pad = gamepad1_bits;
    if (!pad.start) start_hold = false;
    if (start_hold) pad.start = false;
    quick_save_load(pad);
    uint16_t buttons = 0;
    if (pad.left) buttons |= BUTTON_LEFT;
    if (pad.right) buttons |= BUTTON_RIGHT;
    if (pad.up) buttons |= BUTTON_UP;
    if (pad.down) buttons |= BUTTON_DOWN;
    if (pad.a) buttons |= BUTTON_A;
    if (pad.b) buttons |= BUTTON_B;
    if (pad.start && !pad.select) buttons |= BUTTON_OPT2;
    if (pad.select && !pad.start) buttons |= BUTTON_OPT1;
    if (keyboard_pause) buttons |= BUTTON_PAUSE;
    replay_frame_input(buttons);
    lynx->SetButtonData(buttons);
}

static bool __noinline start_game() {
    if (!rom_size || rom_image_damaged) return false;
    delete lynx;
    lynx = nullptr;
    // the frames of the old game are dropped: an empty one on the screen
    memset(SCREEN_2, 0, sizeof SCREEN_2);
    frame_banks[1].banks = frame_banks[2].banks = 0;
    critical_section_enter_blocking(&frame_lock);
    frame_pending = -1;
    frame_front = 1;
    frame_back = 2;
    critical_section_exit(&frame_lock);
    graphics_set_buffer((uint8_t *)frames[1], LYNX_W, LYNX_H);
    gPrimaryFrameBuffer = (UBYTE *)frames[frame_back];
    lynx = new CSystem((UBYTE *)rom, rom_size, MIKIE_PIXEL_FORMAT_16BPP_565, HANDY_AUDIO_SAMPLE_FREQ);
    eeprom_load();
    apply_game_palette_on_load();
    // R/P, Start/Play recording: the movie starts with the cartridge's reset
    if (replay_start_mode == REPLAY_START_RECORD) replay_start_recording();
    else if (replay_start_mode == REPLAY_START_PLAYBACK) replay_start_playback();
    else replay_stop();
    replay_start_mode = REPLAY_START_NONE;
    osd_set(nullptr);
    pause_input_resync();
    graphics_game_mode();
    return true;
}

/* One frame of the Lynx: drawn into the back buffer, then handed to the
   render core with its colour banks; the sound of the frame to the DAC */
static void run_frame() {
    lynx->UpdateFrame(true);
    frame_banks_t &fb = frame_banks[frame_back];
    const CMikie *mikie = lynx->mMikie;
    fb.banks = mikie->mBanks;
    memcpy(fb.colour, mikie->mBankColour, sizeof fb.colour);
#if !(VGA || HDMI || SOFTTV)
    osd_draw(frames[frame_back]);
#endif
    frame_complete();
    gPrimaryFrameBuffer = (UBYTE *)frames[frame_back];

    static int16_t dma_buffer[AUDIO_BUFFER_LENGTH];
    memcpy(dma_buffer, audio_buffer, sizeof dma_buffer);
    i2s_dma_write(&i2s_config, dma_buffer);
}

#if PICO_RP2350
/* flash_config_init() failed: XIP is 03h serial now.  The boot read mode had
 * no continuous read, so its registers bring it back as it was. */
static void __no_inline_not_in_flash_func(flash_boot_mode_restore)(const uint32_t timing, const uint32_t rfmt,
                                                                   const uint32_t rcmd) {
    const uint32_t ints = save_and_disable_interrupts();
    qmi_hw->m[0].timing = timing;
    qmi_hw->m[0].rfmt = rfmt;
    qmi_hw->m[0].rcmd = rcmd;
    __asm volatile ("dsb; isb" ::: "memory");
    restore_interrupts(ints);
}

/* The flash setup of pico-386 (drivers/flash-config), as pico-gameboy: the
 * bootrom found a working read mode at boot (no embedded boot2); keep its
 * timing as the reference, then set QE (31h, the other SR2 bits kept) and
 * switch XIP to EBh quad without continuous read.  When QE cannot be set the
 * boot read mode comes back as it was.  Runs before any clock change, core 1
 * or DMA. */
static void flash_setup() {
    const uint32_t timing = qmi_hw->m[0].timing;
    const uint32_t rfmt = qmi_hw->m[0].rfmt;
    const uint32_t rcmd = qmi_hw->m[0].rcmd;
    clocks_flash_boot_profile(timing, clock_get_hz(clk_sys));
    if (!flash_config_init())
        flash_boot_mode_restore(timing, rfmt, rcmd);
}
#endif

int main() {
    activity_led_init(); // the LED: SD card and flash erase/program only
    launcher_owner = ch_launcher_take_owner((uint32_t)(uintptr_t)&__flash_binary_start);
#if CH_EMBEDDED_RESIDENT
    lynx_run_install_order();
#endif
    const bool clocks_reset = clocks_reset_magic == CLOCKS_RESET_MAGIC;
    clocks_reset_magic = 0;
#if PICO_RP2350
    flash_setup();
#endif
    detect_flash_size(); // before the clocks change and core 1 starts
    if (!clocks_set(clocks_default.cpu, clocks_default.flash, clocks_default.voltage))
        clocks_now.cpu = (uint16_t)(clock_get_hz(clk_sys) / MHZ);
    strcpy(rom_dir, HOME_DIR);
    strcpy(demo_dir, HOME_DIR);
    strcpy(fb_location.directory, HOME_DIR);

    /* Common's keyboard, gamepads (NES, I2C, USB) and USB host: polled on
       core1 (render_core), initialized here, before the other PIO users
       claim their machines */
    ch_keyboard_set_report_hook(process_kbd_report);
    ch_services_input_use_core1();
    ch_services_input_init();

    if (sd_mount() == FR_OK) {
        f_mkdir(HOME_DIR);
        load_config();
#if CH_EMBEDDED_RESIDENT
        if (launcher_install_failed) f_unlink(CH_HANDOFF_REQUEST_FILE); // the order was not done
#endif
    }
    if (load_cached_rom())
        snprintf(fb_location.filename, sizeof(fb_location.filename), "%.255s", filename);

    critical_section_init(&frame_lock);
    sem_init(&vga_start_semaphore, 0, 1);
    multicore_launch_core1(render_core);
    sem_acquire_blocking(&vga_start_semaphore);

    // Give the input poller time to sample SELECT on startup.
    sleep_ms(100);
    if (clocks_reset || gamepad1_bits.select) {
        clocks_save_config(); // Ctrl+Home / Select at power-on: the firmware's clocks
    } else {
        clock_settings_t saved;
        if (clocks_load_config(saved) && !(saved == clocks_now))
            clocks_apply(saved);
    }

    i2s_config = i2s_get_default_config();
    i2s_config.sample_freq = AUDIO_SAMPLE_RATE;
    i2s_config.dma_trans_count = AUDIO_SAMPLE_RATE / 60;
    i2s_volume(&i2s_config, 0);
    i2s_init(&i2s_config);

    gAudioBuffer = (UWORD *)audio_buffer;
    gAudioEnabled = TRUE;

    bool need_browser = true;
    while (true) {
        if (need_browser) {
            graphics_set_mode(TEXTMODE_DEFAULT);
            /* The file browser is always a manual, non-demo state. */
            demo_active = demo_requested = demo_advance_pending = false;
            replay_stop();
            osd_set(nullptr);
            filebrowser(false);
            if (browser_f10_menu) {
                browser_f10_menu = false;
                menu_from_browser = true;
                menu(false);
                menu_from_browser = false;
                reboot = false;
                if (menu_relaunch_rom) menu_relaunch_rom = false; // Start/Play recording
                else if (!demo_requested) continue;               // back to the browser
            }
            if (demo_requested) {
                demo_requested = false;
                demo_active = true;
                demo_current_name[0] = '\0';
                if (!demo_load_next_rom(nullptr)) {
                    demo_active = false;
                    continue;
                }
            }
            if (!start_game()) continue;
            need_browser = false;
        }

        bool direct_start = false; // the next cartridge starts without the browser
        unsigned eeprom_frames = 0;
        while (!reboot) {
            handle_palette_hotkeys();
            if (filebrowser_toggle_requested) { // F10: the browser over the game
                filebrowser_toggle_requested = false;
                const uint32_t generation = game_load_generation;
                const uint64_t browser_started_at = time_us_64();
                replay_stop(); // the browser remounts FatFs: the movie is finished first
                eeprom_flush();
                filebrowser(true);
                if (fb_action == FB_DEMO) {
                    demo_requested = false;
                    demo_active = true;
                    demo_current_name[0] = '\0';
                    if (demo_load_next_rom(nullptr)) {
                        direct_start = true;
                        reboot = true;
                        continue;
                    }
                    demo_active = false;
                }
                if (rom_image_damaged || !rom_size) { // a failed load overwrote the game
                    reboot = true;
                    continue;
                }
                if (game_load_generation != generation) { // a new cartridge
                    demo_active = false;
                    direct_start = true;
                    reboot = true;
                    continue;
                }
                if (browser_f10_menu) {
                    browser_f10_menu = false;
                    menu_from_browser = true;
                    menu(true);
                    menu_from_browser = false;
                    if (reboot) {
                        direct_start = menu_relaunch_rom; // Start Demo: demo_requested
                        continue;
                    }
                }
                if (demo_active && demo_game_started_at) {
                    const uint64_t pause = time_us_64() - browser_started_at;
                    demo_game_started_at += pause;
                    demo_title_until += pause;
                }
                palette_apply();
                graphics_game_mode();
                pause_input_resync();
            }

            const uint8_t fx = fxPressedV;
            if (fx) {
                fxPressedV = 0;
                settings.save_slot = fx;
                if (altPressed) load();
                else if (ctrlPressed) save();
            }

            frame_input();
            run_frame();
            if (++eeprom_frames >= 300) { // the EEPROM every 5 s, when it changed
                eeprom_frames = 0;
                eeprom_flush();
            }

            if (gamepad1_bits.start && gamepad1_bits.select) {
                const uint64_t menu_started_at = time_us_64();
                menu(true);
                pause_input_resync();
                if (reboot) {
                    direct_start = menu_relaunch_rom; // Start Demo: demo_requested
                    continue;
                }
                if (demo_active && demo_game_started_at) { // the menu does not eat the Demo time
                    const uint64_t pause = time_us_64() - menu_started_at;
                    demo_game_started_at += pause;
                    demo_title_until += pause;
                }
            }
            if (demo_active && demo_game_started_at) {
                const uint8_t idx = settings.demo_duration < count_of(demo_seconds) ? settings.demo_duration : 0;
                if (time_us_64() - demo_game_started_at >= (uint64_t)demo_seconds[idx] * 1000000ull) {
                    demo_advance_pending = true;
                    reboot = true;
                    continue;
                }
            }
            osd_update();
            tight_loop_contents();
        }
        reboot = false;
        eeprom_flush();

        if (demo_active && demo_advance_pending) { // the next cartridge of Demo
            demo_advance_pending = false;
            replay_stop();
            if (demo_load_next_rom(demo_current_name) && start_game()) continue;
            demo_active = false;
        }
        if (demo_requested) { // Start Demo in the menu
            demo_requested = false;
            demo_active = true;
            demo_current_name[0] = '\0';
            replay_stop();
            if (demo_load_next_rom(nullptr) && start_game()) continue;
            demo_active = false;
        }
        if (direct_start) {
            menu_relaunch_rom = false;
            if (start_game()) continue;
        }
        need_browser = true;
    }
    __unreachable();
}
