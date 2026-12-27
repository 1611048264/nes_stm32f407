/**
 * @file    nes_emu.h
 * @brief   Portable NES Emulator - Public API & Core Shared Declarations
 */

#ifndef NES_EMU_H
#define NES_EMU_H

#include <stdint.h>
#include "nes_cfg.h"
#include "nes_port.h"

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================================
 * Legacy Type Aliases (retained for compatibility with 46 NESter Mapper modules)
 * ========================================================================================= */
#ifndef INLINE
#define INLINE      static inline
#endif

typedef signed char     int8;
typedef signed short    int16;
typedef signed int      int32;
typedef unsigned char   uint8;
typedef unsigned short  uint16;
typedef unsigned int    uint32;
typedef uint8_t         boolean;

#ifndef TRUE
#define TRUE            1
#endif
#ifndef FALSE
#define FALSE           0
#endif

/* =========================================================================================
 * Emulator Error Codes
 * ========================================================================================= */
typedef enum
{
    NES_OK              = 0,    /**< Normal exit / success                        */
    NES_ERR_NOMEM       = 1,    /**< Insufficient memory in FAST or SLOW pool     */
    NES_ERR_FILE        = 2,    /**< File open/read failure or invalid .nes magic */
    NES_ERR_UNSUP_MAP   = 3,    /**< Cartridge Mapper number not supported        */
    NES_ERR_VIDEO       = 4     /**< Display initialization failed                */
} nes_err_t;

/* =========================================================================================
 * iNES 16-Byte ROM Header Structure
 * ========================================================================================= */
typedef struct
{
    uint8_t id[3];              /**< Magic 'N', 'E', 'S'                          */
    uint8_t ctrl_z;             /**< Magic 0x1A                                   */
    uint8_t num_16k_rom_banks;  /**< Number of 16KB PRG-ROM banks                 */
    uint8_t num_8k_vrom_banks;  /**< Number of 8KB CHR-ROM (VROM) banks (0=CHRRAM)*/
    uint8_t flags_1;            /**< Mirroring, battery, trainer(bit2), mapper lo */
    uint8_t flags_2;            /**< VS/Playchoice, NES 2.0, mapper hi            */
    uint8_t reserved[8];
} NES_header;

/* =========================================================================================
 * Public High-Level Entry Points
 * ========================================================================================= */

/**
 * @brief  Run a NES game directly from an in-memory or XIP Flash .nes image (Zero-Copy ROM!).
 * @note   `rom_image` is treated as read-only! You can pass a `const uint8_t[]` array stored
 *         directly in MCU internal Flash or QSPI XIP Flash without copying PRG-ROM to RAM!
 * @param  rom_image : Pointer to complete .nes data (starting with "NES\x1A" 16-byte header).
 * @param  rom_size  : Total size of `rom_image` in bytes.
 * @return NES_OK (0) on user exit, or nes_err_t error code.
 */
nes_err_t nes_emu_run_memory(const uint8_t *rom_image, uint32_t rom_size);

#if NES_ENABLE_FILESYSTEM
/**
 * @brief  Load a .nes file via nes_port_file_load() and run the emulator until exit.
 * @param  filepath : File path passed to nes_port_file_load().
 * @return NES_OK (0) on user exit, or nes_err_t error code.
 */
nes_err_t nes_emu_run_file(const char *filepath);
#endif

/**
 * @brief  Dynamically adjust PPU frame skip at runtime (e.g. 0 for 1x 60FPS, 1 for 2x 30FPS).
 * @param  skip_frames : Number of frames to skip per rendered frame (0 = 60FPS, 1 = 30FPS, 2 = 20FPS).
 */
void nes_emu_set_frame_skip(uint8_t skip_frames);

/* =========================================================================================
 * Internal Core Globals Shared Across CPU (6502.s / C), PPU, APU, and Mappers
 * ========================================================================================= */
extern int          MapperNo;           /* Active iNES Mapper ID                          */
extern int          NES_scanline;       /* Current NTSC scanline (0..261)                 */
extern NES_header  *RomHeader;          /* Parsed iNES header                             */
extern int          ROM_8K_SIZE;        /* Total 8KB PRG-ROM banks (num_16k_rom_banks*2)  */
extern int          VROM_1K_SIZE;       /* Total 1KB CHR-ROM banks (num_8k_vrom_banks*8)  */
extern int          VROM_8K_SIZE;       /* Total 8KB CHR-ROM banks                        */
extern uint32_t     NESrom_crc32;       /* CRC32 of PRG+CHR payload                       */

extern uint8_t     *NES_RAM;            /* 2KB internal 6502 RAM (guaranteed 1024B-aligned)*/
extern uint8_t     *NES_SRAM;           /* 8KB cartridge Save/Work RAM ($6000-$7FFF)      */
extern uint8_t     *romfile;            /* Pointer to .nes image base                     */
extern uint8_t     *spr_ram;            /* 256B PPU Sprite OAM RAM                        */
extern uint8_t     *VROM_banks;         /* CHR-ROM or allocated 8KB CHR-RAM               */
extern uint8_t     *VROM_tiles;         /* Pre-decoded CHR tile cache (or VROM_banks)     */

extern uint8_t      PADdata0;           /* Player 1 controller shift latch                */
extern uint8_t      PADdata1;           /* Player 2 controller shift latch                */
extern volatile uint32_t g_nes_framecnt;/* Rendered/emulated frame counter                */

/* 6502 CPU Core Interface (implemented by EITHER 6502_keil_cm3_cm4.s OR nes_cpu6502_c.c) */
extern uint32_t     cpunmi;             /* Pending NMI flag (32-bit for ASM DCD compat)   */
extern uint32_t     cpuirq;             /* Pending IRQ flag (32-bit for ASM DCD compat)   */
extern uint32_t     clocks;             /* Elapsed 6502 cycles within current frame       */

#define CPU_NMI     do { cpunmi = 1; } while (0)
#define CPU_IRQ     do { cpuirq = 1; } while (0)

void     cpu6502_init(void);
void     CPU_reset(void);
void     run6502(uint32_t cycles_x256);
uint8_t  K6502_Read(uint16_t wAddr);
void     debug_6502(uint16_t reg0, uint8_t reg1);

uint32_t nes_get_crc32(const uint8_t *buf, uint32_t len);

#ifdef __cplusplus
}
#endif

#endif /* NES_EMU_H */
