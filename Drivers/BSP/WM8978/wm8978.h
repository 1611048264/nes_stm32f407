/**
 * @file    wm8978.h
 * @brief   Wolfson WM8978 / WM8978G Stereo Audio Codec Driver for STM32F407 Explorer
 */

#ifndef __WM8978_H
#define __WM8978_H

#include "./SYSTEM/sys/sys.h"

#define WM8978_ADDR     0x1AU   /* WM8978 7-bit I2C slave address (0x34 write) */

uint8_t  wm8978_init(void);
uint8_t  wm8978_write_reg(uint8_t reg, uint16_t val);
uint16_t wm8978_read_reg(uint8_t reg);

void wm8978_adda_cfg(uint8_t dacen, uint8_t adcen);
void wm8978_input_cfg(uint8_t micen, uint8_t lineinen, uint8_t auxen);
void wm8978_output_cfg(uint8_t dacen, uint8_t bpsen);
void wm8978_i2s_cfg(uint8_t fmt, uint8_t len);

void wm8978_hpvol_set(uint8_t voll, uint8_t volr);
void wm8978_spkvol_set(uint8_t volx);
void wm8978_vol_set_0_30(uint8_t vol_0_30);

#endif /* __WM8978_H */
