#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LYNX_PSRAM_BASE ((uintptr_t)0x11000000u)
#define LYNX_PSRAM_UNCACHED_BASE ((uintptr_t)0x15000000u)
#define LYNX_PSRAM_MAX_SIZE (16u * 1024u * 1024u)
#define LYNX_PSRAM_DEFAULT_MHZ 133u

#ifdef __cplusplus
extern "C" {
#endif

bool lynx_psram_init(void);
bool lynx_psram_available(void);
size_t lynx_psram_size(void);
int lynx_psram_cs1_gpio(void);
void lynx_psram_prepare_reset(void);
void lynx_psram_reclock(void);
void lynx_psram_set_max_mhz(uint32_t mhz);
uint32_t lynx_psram_clock_hz(void);

#ifdef __cplusplus
}
#endif
