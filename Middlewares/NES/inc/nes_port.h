/**
 * @file    nes_port.h
 * @brief   Portable NES Emulator - Hardware Abstraction Layer (PAL / Porting Interface)
 * @note    Implement the functions declared in this header in a single board-specific file
 *          (see port/nes_port_template.c or port/nes_port_stm32f407_atk.c).
 *          The NES core itself contains ZERO MCU, RTOS, LCD, Audio, or FileSystem headers.
 */

#ifndef NES_PORT_H
#define NES_PORT_H

#include <stdint.h>
#include <stddef.h>
#include "nes_cfg.h"

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================================
 * 1. Controller Button Bitmask Definitions (Standard NES $4016/$4017 Serial Order)
 * ========================================================================================= */
#define NES_PAD_A               (1U << 0)   /* Bit 0: Button A      */
#define NES_PAD_B               (1U << 1)   /* Bit 1: Button B      */
#define NES_PAD_SELECT          (1U << 2)   /* Bit 2: Select        */
#define NES_PAD_START           (1U << 3)   /* Bit 3: Start         */
#define NES_PAD_UP              (1U << 4)   /* Bit 4: D-Pad Up      */
#define NES_PAD_DOWN            (1U << 5)   /* Bit 5: D-Pad Down    */
#define NES_PAD_LEFT            (1U << 6)   /* Bit 6: D-Pad Left    */
#define NES_PAD_RIGHT           (1U << 7)   /* Bit 7: D-Pad Right   */

/* =========================================================================================
 * 2. Memory Allocation Interface
 * ========================================================================================= */

/**
 * @brief Memory pool hint for multi-tier MCU memory architectures.
 */
typedef enum
{
    NES_MEM_FAST = 0,   /**< Internal low-latency SRAM (~29 KB total: CPU RAM, WRAM, PPU, OAM, APU, Mapper).
                             Note: The core handles 1024-byte alignment internally; standard 4/8-byte aligned malloc is sufficient. */
    NES_MEM_SLOW = 1    /**< Large external SRAM / PSRAM / SDRAM (used for ROM image copy and pre-decoded VROM_tiles).
                             On MCUs with unified RAM, route both pools to standard malloc(). */
} nes_mem_pool_t;

/**
 * @brief  Allocate memory from the specified pool.
 * @param  size : Number of bytes to allocate.
 * @param  pool : Memory tier hint (NES_MEM_FAST or NES_MEM_SLOW).
 * @return Pointer to allocated block, or NULL on failure.
 */
void *nes_port_malloc(size_t size, nes_mem_pool_t pool);

/**
 * @brief  Free memory previously allocated by nes_port_malloc().
 * @param  ptr  : Pointer to free (NULL-safe).
 * @param  pool : Same pool hint passed during allocation.
 */
void nes_port_free(void *ptr, nes_mem_pool_t pool);

/* =========================================================================================
 * 3. Video Display Interface (Zero-Framebuffer Scanline Streaming)
 * ========================================================================================= */

/**
 * @brief  Initialize display window / framebuffer for NES output (native 256 x 240).
 * @param  nes_width  : Native NES horizontal resolution (256).
 * @param  nes_height : Native NES vertical resolution (240).
 * @return 0 on success, non-zero on error.
 */
int nes_port_video_init(uint16_t nes_width, uint16_t nes_height);

/**
 * @brief  Notification called at the start of each rendered frame (before scanline 0).
 *         Useful for resetting LCD GRAM window cursor (e.g., SSD1963) or acquiring an LCD mutex.
 */
void nes_port_video_start_frame(void);

/**
 * @brief  Output a single rendered visible scanline (0 .. 239).
 * @param  line               : Scanline Y index (0 .. 239).
 * @param  indexed_pixels_256 : Array of 256 6-bit NES color indices (each value in 0x00 .. 0x3F).
 * @param  palette_rgb565     : Lookup table of 64 RGB565 colors; pixel RGB565 = palette_rgb565[indexed_pixels_256[x]].
 */
void nes_port_draw_scanline(uint16_t line, const uint8_t *indexed_pixels_256, const uint16_t *palette_rgb565);

/**
 * @brief  Notification called after scanline 239 of a rendered frame has been submitted.
 *         Useful for flushing DMA, swapping double framebuffers, or releasing an LCD mutex.
 */
void nes_port_video_end_frame(void);

/**
 * @brief  Restore display state when exiting the emulator.
 */
void nes_port_video_deinit(void);

/* =========================================================================================
 * 4. Audio Output & 60Hz Frame Pacing Interface
 * ========================================================================================= */

#if NES_ENABLE_SOUND
/**
 * @brief  Open audio playback peripheral (e.g., I2S/SAI/PWM/DAC DMA at sample_rate Hz).
 * @param  sample_rate       : PCM sample rate in Hz (e.g., 22050).
 * @param  samples_per_frame : Number of mono 16-bit samples generated per 60Hz frame (e.g., 367).
 * @return 0 on success, non-zero on error (emulation continues silently if non-zero).
 */
int nes_port_audio_init(uint32_t sample_rate, uint16_t samples_per_frame);

/**
 * @brief  Submit one frame of synthesized 16-bit signed mono PCM samples.
 * @note   If backed by a double-buffered I2S/SAI DMA semaphore (recommended), blocking here until
 *         a DMA buffer becomes free naturally locks the emulator to exact 60Hz NTSC real time!
 * @param  mono_samples : Pointer to `count` signed 16-bit PCM samples.
 * @param  count        : Number of samples (NES_APU_SAMPLE_RATE / 60).
 */
void nes_port_audio_output(const int16_t *mono_samples, uint16_t count);

/**
 * @brief  Stop and close audio playback peripheral.
 */
void nes_port_audio_deinit(void);
#endif /* NES_ENABLE_SOUND */

/**
 * @brief  Per-frame timing synchronization hook (called at the end of every emulated frame, 60Hz).
 * @note   - If nes_port_audio_output() already blocks on 60Hz I2S DMA completion, leave this empty.
 *         - If sound is disabled (NES_ENABLE_SOUND == 0) or audio hardware is absent, sleep until
 *           16.67 ms has elapsed since the previous frame to maintain accurate 60Hz game speed.
 */
void nes_port_frame_sync(void);

/* =========================================================================================
 * 5. Gamepad Input & Lifecycle Control Interface
 * ========================================================================================= */

/**
 * @brief  Poll Player 1 & Player 2 controller states and check for emulator exit request.
 * @param  pad1     : [out] Bitmask of Player 1 buttons (combination of NES_PAD_*).
 * @param  pad2     : [out] Bitmask of Player 2 buttons (combination of NES_PAD_*).
 * @param  exit_req : [out] Set *exit_req = 1 to cleanly terminate emulation and free resources.
 */
void nes_port_input_poll(uint8_t *pad1, uint8_t *pad2, uint8_t *exit_req);

/* =========================================================================================
 * 6. Optional File System & Logging Hooks
 * ========================================================================================= */

#if NES_ENABLE_FILESYSTEM
/**
 * @brief  Load an entire .nes file into memory allocated from NES_MEM_SLOW.
 * @param  path     : Null-terminated file path (e.g., "0:/NES/mario.nes").
 * @param  out_data : [out] Receives pointer to allocated buffer containing file bytes.
 * @param  out_size : [out] Receives file size in bytes.
 * @return 0 on success, 1 on out-of-memory, 2 on file I/O error.
 */
int nes_port_file_load(const char *path, uint8_t **out_data, uint32_t *out_size);

/**
 * @brief  Unload buffer previously returned by nes_port_file_load().
 */
void nes_port_file_unload(uint8_t *data);
#endif /* NES_ENABLE_FILESYSTEM */

/**
 * @brief  Formatted debug log output (printf-compatible; may be stubbed as empty on release builds).
 */
void nes_port_log(const char *fmt, ...);

#ifdef __cplusplus
}
#endif

#endif /* NES_PORT_H */
