/**
 * @file    nes_cfg.h
 * @brief   Portable NES Emulator - Compile-time Configuration & Feature Tailoring
 * @note    Modify these macros (or override via compiler -D flags) to fit target MCU RAM/Flash/CPU resources.
 */

#ifndef NES_CFG_H
#define NES_CFG_H

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================================
 * 1. 6502 CPU Emulation Backend Selection
 * =========================================================================================
 * - NES_CPU_BACKEND_C (0):
 *     100% portable ANSI C99 core (cpu/nes_cpu6502_c.c).
 *     Supports ALL architectures (ARM Cortex-M0+/M3/M4/M7/M33, RISC-V, Xtensa ESP32, x86/ARM64)
 *     and ALL compilers (GCC, Clang, ARMClang AC6, IAR, Keil AC5, MSVC).
 *
 * - NES_CPU_BACKEND_THUMB2_KEIL (1):
 *     Hand-optimized ARMv7-M Thumb-2 assembly core (cpu/6502_keil_cm3_cm4.s).
 *     Requires Cortex-M3 / M4 / M7 / M33 and Keil MDK ARMASM (armasm).
 */
#define NES_CPU_BACKEND_C               0
#define NES_CPU_BACKEND_THUMB2_KEIL     1

#ifndef NES_CPU_BACKEND
#if defined(__CC_ARM) && !defined(__clang__)
    /* Auto-select Thumb-2 assembly backend under Keil AC5 unless overridden */
    #define NES_CPU_BACKEND             NES_CPU_BACKEND_THUMB2_KEIL
#else
    #define NES_CPU_BACKEND             NES_CPU_BACKEND_C
#endif
#endif

/* =========================================================================================
 * 2. Video & PPU Rendering Options
 * ========================================================================================= */

/**
 * @brief Frame skip count: render 1 frame out of every (NES_SKIP_FRAME + 1) frames.
 *        0 = 60 FPS (recommended for >=240MHz MCUs or SPI/LTDC DMA displays)
 *        1 = 30 FPS
 *        2 = 20 FPS (recommended for 168MHz MCU sharing FSMC bus between SRAM and LCD)
 */
#ifndef NES_SKIP_FRAME
#define NES_SKIP_FRAME                  1
#endif

/**
 * @brief CHR Pattern Table memory-vs-speed trade-off:
 *        0 = Pre-decode CHR bitplanes into VROM_tiles buffer (faster PPU rendering; uses extra CHR-sized RAM)
 *        1 = Decode CHR bitplanes on-the-fly (saves 8KB ~ 512KB RAM; ideal for internal-SRAM-only MCUs + XIP ROM)
 */
#ifndef NES_RAM_SPEED
#define NES_RAM_SPEED                   0
#endif

/**
 * @brief Swap high/low bytes of RGB565 palette entries at compile time.
 *        0 = Native endian RGB565 (for 16-bit FSMC 8080 / LTDC / parallel interfaces)
 *        1 = Byte-swapped Big-Endian RGB565 (for 8-bit SPI DMA TFT-LCDs such as ST7789 / ILI9341)
 */
#ifndef NES_RGB565_BYTESWAP
#define NES_RGB565_BYTESWAP             0
#endif

/* =========================================================================================
 * 3. Audio & APU Synthesis Options
 * ========================================================================================= */

/**
 * @brief Enable 5-channel NES APU sound synthesis.
 *        Set to 0 on silent MCUs to save ~15 KB of fast RAM and ~15% CPU load.
 */
#ifndef NES_ENABLE_SOUND
#define NES_ENABLE_SOUND                1
#endif

/**
 * @brief Output PCM sample rate in Hz (common choices: 11025, 16000, 22050, 44100).
 *        Each 60Hz frame generates (NES_APU_SAMPLE_RATE / 60) mono 16-bit signed samples.
 */
#ifndef NES_APU_SAMPLE_RATE
#define NES_APU_SAMPLE_RATE             22050
#endif

/* =========================================================================================
 * 4. File System & Debug Logging Options
 * ========================================================================================= */

/**
 * @brief Enable file-based ROM loader (nes_emu_run_file) via nes_port_file_* callbacks.
 *        Set to 0 if you only boot XIP / memory-mapped ROM arrays via nes_emu_run_memory().
 */
#ifndef NES_ENABLE_FILESYSTEM
#define NES_ENABLE_FILESYSTEM           1
#endif

/**
 * @brief Enable diagnostic logging via nes_port_log().
 */
#ifndef NES_ENABLE_LOG
#define NES_ENABLE_LOG                  1
#endif

#ifdef __cplusplus
}
#endif

#endif /* NES_CFG_H */
