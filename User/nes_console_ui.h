/**
 * @file    nes_console_ui.h
 * @brief   Standalone FC/NES Game Console Launcher UI & Built-in Hardware Test ROM
 */

#ifndef NES_CONSOLE_UI_H
#define NES_CONSOLE_UI_H

#include <stdint.h>

#define AUDIO_CODEC_NONE    0U
#define AUDIO_CODEC_WM8978  1U
#define AUDIO_CODEC_ES8388  2U

#define NES_SPEED_COUNT     6U  /* 0:0.5x, 1:0.75x, 2:1.0x(default), 3:1.25x, 4:1.5x, 5:2.0x */

extern uint8_t  g_nes_font_avail;    /* 1 if W25Q128 GBK font is valid, 0 for ASCII fallback */
extern uint8_t  g_nes_tpad_avail;    /* 1 if TPAD capacitive button passed init */
extern uint8_t  g_nes_sd_mounted;    /* 1 if 0: SD card mounted successfully */
extern uint8_t  g_nes_flash_mounted; /* 1 if 1: Onboard W25Q128 SPI Flash FatFs mounted */
extern uint8_t  g_audio_codec_type;  /* AUDIO_CODEC_WM8978 (1) or AUDIO_CODEC_ES8388 (2) */
extern uint8_t  g_nes_speed_idx;     /* Active emulation speed preset index (0..5, default 2 = 1.0x) */
extern uint32_t g_nes_flash_free_kb; /* Remaining free KB on 1: Onboard SPI Flash */

void        nes_audio_codec_vol_set(uint8_t vol_0_30);
const char *nes_speed_label_short(uint8_t idx);
uint16_t    nes_speed_percent(uint8_t idx);
void        nes_speed_cycle_next(void);

/**
 * @brief   Enter the standalone NES Game Console main menu loop (never returns).
 */
void nes_console_run(void);

#endif /* NES_CONSOLE_UI_H */
