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

extern uint8_t  g_nes_font_avail;    /* 1 if W25Q128 GBK font is valid, 0 for ASCII fallback */
extern uint8_t  g_nes_tpad_avail;    /* 1 if TPAD capacitive button passed init */
extern uint8_t  g_nes_sd_mounted;    /* 1 if 0: SD card mounted successfully */
extern uint8_t  g_nes_flash_mounted; /* 1 if 1: Onboard W25Q128 SPI Flash FatFs mounted */
extern uint8_t  g_audio_codec_type;  /* AUDIO_CODEC_WM8978 (1) or AUDIO_CODEC_ES8388 (2) */
extern uint32_t g_nes_flash_free_kb; /* Remaining free KB on 1: Onboard SPI Flash */

void nes_audio_codec_vol_set(uint8_t vol_0_30);

/**
 * @brief   Enter the standalone NES Game Console main menu loop (never returns).
 */
void nes_console_run(void);

#endif /* NES_CONSOLE_UI_H */
