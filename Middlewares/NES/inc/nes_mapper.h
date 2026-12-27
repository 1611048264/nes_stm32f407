/**
 * @file    nes_mapper.h
 * @brief   Portable NES Emulator - Cartridge Mapper Interface (46 Mappers Supported)
 * @note    Fixed critical bug where num_8k_ROM_banks was erroneously aliased to VROM_8K_SIZE.
 */

#ifndef NES_MAPPER_H
#define NES_MAPPER_H

#include "nes_emu.h"
#include "nes_ppu.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Fixed: num_8k_ROM_banks MUST reflect 8KB PRG-ROM count, NOT VROM_8K_SIZE! */
#define num_8k_ROM_banks    ROM_8K_SIZE
#define num_1k_VROM_banks   VROM_1K_SIZE

typedef struct
{
    void  (*Reset)(void);
    void  (*Write)(uint16 addr, uint8 data);
    void  (*Read)(uint8 data, uint16 addr);
    uint8 (*ReadLow)(uint16 addr);
    void  (*WriteLow)(uint16 addr, uint8 data);
    void  (*HSync)(int scanline);
    void  (*VSync)(void);
} MAPPER;

typedef enum
{
    MMC1_SMALL,
    MMC1_512K,
    MMC1_1024K
} MMC1_Size_t;

typedef struct
{
    uint32      write_count;
    uint8       bits;
    uint8       regs[4];
    uint32      last_write_addr;

    MMC1_Size_t MMC1_Size;
    uint32      MMC1_256K_base;
    uint32      MMC1_swap;

    uint32      MMC1_bank1;
    uint32      MMC1_bank2;
    uint32      MMC1_bank3;
    uint32      MMC1_bank4;

    uint32      MMC1_HI1;
    uint32      MMC1_HI2;
} Mapper1Res;

typedef struct
{
    uint8  patch;
    uint8  regs[11];

    uint32 prg0, prg1;
    uint32 chr01, chr23, chr4, chr5, chr6, chr7;

    uint8  irq_enabled;
    uint32 irq_counter;
    uint32 irq_latch;
} MapperCommRes;

extern uint32         VROM_mask;
extern const int      MapTab[];
extern MAPPER        *NES_Mapper;
extern Mapper1Res    *MAP1;
extern MapperCommRes *MAPx;

void  Mapper_Init(void);
void  asm_Mapper_Write(uint8 byData, uint16 wAddr);
uint8 asm_Mapper_ReadLow(uint16 wAddr);     /* Fixed return type from void to uint8 */
void  asm_Mapper_WriteLow(uint8 byData, uint16 wAddr);

/* CPU PRG bank switching hooks (implemented by 6502 CPU backend; int supports >=1MB ROMs) */
void  map67_(int page);
void  map89_(int page);
void  mapAB_(int page);
void  mapCD_(int page);
void  mapEF_(int page);

void  set_CPU_bank3(int page);
void  set_CPU_bank4(int page);
void  set_CPU_bank5(int page);
void  set_CPU_bank6(int page);
void  set_CPU_bank7(int page);
void  set_CPU_banks(int bank0_num, int bank1_num, int bank2_num, int bank3_num);

void  set_PPU_banks(uint32 bank0_num, uint32 bank1_num,
                    uint32 bank2_num, uint32 bank3_num,
                    uint32 bank4_num, uint32 bank5_num,
                    uint32 bank6_num, uint32 bank7_num);
void  set_PPU_bank0(uint32 bank_num);
void  set_PPU_bank1(uint32 bank_num);
void  set_PPU_bank2(uint32 bank_num);
void  set_PPU_bank3(uint32 bank_num);
void  set_PPU_bank4(uint32 bank_num);
void  set_PPU_bank5(uint32 bank_num);
void  set_PPU_bank6(uint32 bank_num);
void  set_PPU_bank7(uint32 bank_num);
void  set_PPU_bank8(uint32 bank_num);
void  set_PPU_bank9(uint32 bank_num);
void  set_PPU_bank10(uint32 bank_num);
void  set_PPU_bank11(uint32 bank_num);
void  set_VRAM_bank(uint8 bank, uint32 bank_num);

#ifdef __cplusplus
}
#endif

#endif /* NES_MAPPER_H */
