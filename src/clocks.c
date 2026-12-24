/* clk_sys, the core voltage and the flash clock together.
 *
 * The flash clock is clk_sys divided by an integer, so a firmware built for
 * 378 MHz and one built for 504 MHz ran the same chip at different clocks,
 * and the overclocking menu moved it further (432 MHz / 3 = 144 MHz) without
 * telling.  RP2350: the flash gets a limit in MHz instead (the murm386 way)
 * and the divisor follows clk_sys.  RP2040: the SSI divider is chosen as is
 * (4 by default, as boot2 always set it).
 * RP2350 with a boot profile (main(), pico-386 flash_config): the flash keeps
 * the rate and timing the bootrom found at boot, the limit can only lower it. */

#include "clocks.h"

#include <pico/stdlib.h>
#include <hardware/clocks.h>
#include <hardware/sync.h>
#include <hardware/vreg.h>
#if PICO_RP2350
#include <hardware/structs/qmi.h>
#else
#include <hardware/structs/ssi.h>
#include <hardware/structs/vreg_and_chip_reset.h>
#endif

static uint32_t flash_setting = CLOCKS_FLASH_DEFAULT;
static uint32_t flash_timing;   /* in use (RP2040: the SSI divider); 0 until clocks_set() */
static uint32_t clk_hz;         /* clk_sys for clocks_flash_restore() (no flash calls there) */

#if PICO_RP2350
#include "flash_timing.h"

/* The QMI window-0 timing the bootrom chose and clk_sys it was chosen for,
 * taken in main() before flash_config_init() (pico-386).  0: none. */
static uint32_t boot_timing, boot_hz;

void clocks_flash_boot_profile(const uint32_t timing, const uint32_t hz) {
    boot_timing = timing;
    boot_hz = hz;
}

/* The divisor for a flash clock of at most flash_setting MHz; up to 1/16
 * above the limit is accepted, as in murm386 (504 / 3 = 168 for 166 MHz). */
static uint32_t divisor_for(const uint32_t clock_hz) {
    const uint32_t max_hz = flash_setting * 1000000u;
    uint32_t d = (clock_hz + max_hz - (max_hz >> 4) - 1u) / max_hz;
    if (d < 2u) d = 2u;
    if (d > 255u) d = 255u;
    return d;
}

/* QMI window-0 timing for clk_sys = clock_hz, computed before the switch
 * (64-bit divisions call into the flash).  As pico-386: the boot flash rate
 * and the boot RXDELAY, chip select setup, hold and deselect times are kept
 * in nanoseconds while flash_setting is at or below the boot rate.
 * Without a boot profile: sample at the falling SCK edge (RXDELAY = the
 * divisor, at most 7) and one more cycle of select setup above 100 MHz. */
static uint32_t timing_for(const uint32_t clock_hz) {
    uint32_t t;
    /* The boot profile keeps the boot flash rate (about 50 MHz: the bootrom's
     * divisor 3 at 150 MHz) and could only lower it, so a limit above that did
     * nothing.  Above the boot rate the divisor follows flash_setting. */
    uint32_t boot_div = (boot_timing & QMI_M0_TIMING_CLKDIV_BITS) >> QMI_M0_TIMING_CLKDIV_LSB;
    if (!boot_div) boot_div = 256u;
    const bool above_boot_rate = boot_hz && flash_setting * 1000000u > boot_hz / boot_div;
    if (boot_hz && !above_boot_rate &&
        flash_timing_for_clock(boot_timing, boot_hz, clock_hz, flash_setting * 1000000u, &t))
        return t;
    const uint32_t d = divisor_for(clock_hz);
    const uint32_t rx = d < 7u ? d : 7u;
    const uint32_t setup = clock_hz / d > 100000000u ? 1u : 0u;
    return 0x60007000u |
           setup << QMI_M0_TIMING_SELECT_SETUP_LSB |
           rx << QMI_M0_TIMING_RXDELAY_LSB |
           d << QMI_M0_TIMING_CLKDIV_LSB;
}

static uint32_t timing_divisor(const uint32_t t) {
    const uint32_t d = (t & QMI_M0_TIMING_CLKDIV_BITS) >> QMI_M0_TIMING_CLKDIV_LSB;
    return d ? d : 256u;
}

/* idle: startup, before core 1 and DMA run.  As pico-386: direct mode stalls
 * new XIP transfers and BUSY waits out the one in flight, so the QMI is idle
 * when the timing changes (the datasheet allows only CLKDIV to change on the
 * fly); the uncached read then runs the new timing once.  Leaving direct mode
 * with DIRECT_CSR = 0 also leaves its divisor at 256 (slow and safe).
 * Later, with core 1 locked out and interrupts off, the timing is written
 * directly, as before: direct mode would bus-fault a DMA read of the flash. */
static void __no_inline_not_in_flash_func(flash_timing_write)(const uint32_t t, const bool idle) {
    if (idle) {
        qmi_hw->direct_csr = QMI_DIRECT_CSR_EN_BITS;
        while (qmi_hw->direct_csr & QMI_DIRECT_CSR_BUSY_BITS) {}
        qmi_hw->m[0].timing = t;
        qmi_hw->direct_csr = 0;
        __asm volatile ("dsb" ::: "memory");
        (void)*(const volatile uint32_t *)XIP_NOCACHE_NOALLOC_BASE;
    } else {
        qmi_hw->m[0].timing = t;
    }
    __asm volatile ("dsb; isb" ::: "memory");
}

static int voltage_in_use = -1; /* enum vreg_voltage; -1: not set by us yet (boot 1.10 V) */

static enum vreg_voltage voltage_for(const uint32_t cpu_mhz, const int voltage) {
    if (voltage != CLOCKS_VOLTAGE_AUTO) return (enum vreg_voltage)voltage;
    return cpu_mhz > 378u ? VREG_VOLTAGE_1_70 : VREG_VOLTAGE_1_60;
}

/* mV of an enum vreg_voltage: 0.55 V + 50 mV steps up to 1.30 V, then the table */
static uint32_t voltage_mv(const int v) {
    static const uint16_t high[] = { 1350, 1400, 1500, 1600, 1650, 1700, 1800, 1900, 2000,
                                     2350, 2500, 2650, 2800, 3000, 3150, 3300 };
    if (v < 0) return 1100;
    if (v <= VREG_VOLTAGE_1_30) return 550u + 50u * (uint32_t)v;
    const unsigned i = (unsigned)v - VREG_VOLTAGE_1_30 - 1u;
    return i < sizeof high / sizeof high[0] ? high[i] : 0;
}
#else
/* XIP SSI BAUDR: even values only */
static uint32_t timing_for(const uint32_t clock_hz) {
    (void)clock_hz;
    uint32_t d = flash_setting;
    d += d & 1u;
    if (d < 2u) d = 2u;
    if (d > 254u) d = 254u;
    return d;
}

static uint32_t timing_divisor(const uint32_t t) {
    return t;
}

/* BAUDR can be written only while the SSI is disabled; the XIP setup of
 * boot2 (frame format, continuous read) stays as it is. */
static void __no_inline_not_in_flash_func(flash_timing_write)(const uint32_t d, const bool idle) {
    (void)idle;
    ssi_hw->ssienr = 0;
    ssi_hw->baudr = d;
    ssi_hw->ssienr = 1;
}
#endif

/* Runs from RAM: the flash timing changes under it.  While clk_sys moves the
 * flash keeps the divisor of the higher of the two clocks, which is right
 * (or slower) for both; set_sys_clock_pll() itself may run from the flash. */
static void __no_inline_not_in_flash_func(clocks_switch)(const uint32_t new_hz, const uint32_t vco,
                                                         const uint pd1, const uint pd2,
                                                         const uint32_t t_hi, const uint32_t t_new,
                                                         const bool change) {
    const uint32_t ints = save_and_disable_interrupts();
    const bool idle = flash_timing == 0; /* the first call: startup */
    flash_timing_write(t_hi, idle);
    if (change)
        set_sys_clock_pll(vco, pd1, pd2);
    clk_hz = new_hz;
    flash_timing = t_new;
    flash_timing_write(t_new, idle);
    restore_interrupts(ints);
}

bool clocks_set(const uint32_t cpu_mhz, const uint32_t flash, const int voltage) {
    uint vco, pd1, pd2;
    if (cpu_mhz == 0 || flash == 0 ||
        !check_sys_clock_khz(cpu_mhz * 1000u, &vco, &pd1, &pd2))
        return false;

    const uint32_t old_hz = clock_get_hz(clk_sys);
    const uint32_t new_hz = cpu_mhz * 1000000u;
#if PICO_RP2350
    /* a higher voltage before the clock change, a lower one after it */
    const enum vreg_voltage v = voltage_for(cpu_mhz, voltage);
    const bool v_up = voltage_mv(v) > voltage_mv(voltage_in_use);
    vreg_disable_voltage_limit();
    if (v_up) {
        vreg_set_voltage(v);
        voltage_in_use = v;
        sleep_ms(10);
    }
#else
    (void)voltage;
    hw_set_bits(&vreg_and_chip_reset_hw->vreg, VREG_AND_CHIP_RESET_VREG_VSEL_BITS);
    if (new_hz > old_hz) sleep_ms(33);
#endif

    flash_setting = flash;
    const uint32_t hi = new_hz > old_hz ? new_hz : old_hz;
    clocks_switch(new_hz, vco, pd1, pd2, timing_for(hi), timing_for(new_hz), new_hz != old_hz);

#if PICO_RP2350
    if (!v_up && v != voltage_in_use) {
        vreg_set_voltage(v);
        voltage_in_use = v;
    }
#endif
    return true;
}

uint32_t clocks_flash_hz(void) {
    return flash_timing ? clk_hz / timing_divisor(flash_timing) : 0;
}

uint32_t clocks_voltage_mv(void) {
#if PICO_RP2350
    return voltage_in_use < 0 ? 0 : voltage_mv(voltage_in_use);
#else
    return flash_timing ? 1300u : 0; /* VSEL at its highest */
#endif
}

void __no_inline_not_in_flash_func(clocks_flash_restore)(void) {
    if (flash_timing) flash_timing_write(flash_timing, false);
}
