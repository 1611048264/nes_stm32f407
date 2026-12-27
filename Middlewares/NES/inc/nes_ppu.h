/**
 * @file    nes_ppu.h
 * @brief   Portable NES Emulator - Picture Processing Unit (PPU) Interface
 * @note    Completely decoupled from MCU LCD registers; outputs via nes_port_draw_scanline().
 */

#ifndef NES_PPU_H
#define NES_PPU_H

#include "nes_emu.h"

#ifdef __cplusplus
extern "C" {
#endif

extern const uint16_t NES_Palette[64];
extern uint8_t *PPU_patterntables;

enum
{
    NES_SCREEN_WIDTH            = 256,
    NES_SCREEN_HEIGHT           = 240,
    SIDE_MARGIN                 = 8,
    NES_SCREEN_WIDTH_VIEWABLE   = NES_SCREEN_WIDTH,
    NES_BACKBUF_WIDTH           = NES_SCREEN_WIDTH + (2 * SIDE_MARGIN)
};

enum
{
    BG_WRITTEN_FLAG             = 0x01,
    SPR_WRITTEN_FLAG            = 0x02
};

typedef struct
{
    uint32_t in_vblank;
    uint32_t current_frame_line;
    uint16_t bg_pattern_table_addr;
    uint16_t spr_pattern_table_addr;
    uint16_t ppu_addr_inc;
    uint16_t loopy_v;               /* Current VRAM address ($2007 & rendering) */
    uint16_t loopy_t;               /* Temporary VRAM latch ($2000/$2005/$2006) */
    uint8_t  loopy_x;               /* Fine X scroll (3-bit: 0..7)              */
    uint8_t  toggle_2005_2006;      /* First/second write toggle latch          */
    uint8_t  spr_ram_rw_ptr;        /* OAM read/write address ($2003)           */
    uint8_t  read_2007_buffer;      /* Delayed $2007 VRAM read buffer           */
    uint8_t  LowRegs[0x08];         /* Shadow of $2000-$2007                    */
    uint8_t  bg_pal[0x10];          /* Background palette ($3F00-$3F0F)         */
    uint8_t  spr_pal[0x10];         /* Sprite palette ($3F10-$3F1F)             */

    uint8_t  PPU_nametables[4 * 0x400]; /* 4KB internal NameTable VRAM          */
    uint8_t *PPU_VRAM_banks[12];    /* 12 x 1KB PPU address space ($0000-$2FFF) */
    uint8_t *PPU_tile_banks[8];     /* 8 x 1KB pre-decoded tile bank pointers   */
    uint8_t *PPU_tile_tables;
    uint8_t  solid_buf[NES_BACKBUF_WIDTH];      /* Opacity/priority mask per X  */
    uint8_t  dummy_buffer[NES_BACKBUF_WIDTH];   /* 272B scanline color indices  */
} ppu_data;

extern ppu_data *ppu;

uint32_t spr_enabled(void);
uint32_t bg_enabled(void);
void     set_name_table(uint8_t bank, int bank_num);
void     set_tile_bank(int i, uint8_t *bank);
void     compile(int count, const uint8_t *src, uint8_t *dest);
void     set_tile_banks(uint8_t *bank0, uint8_t *bank1, uint8_t *bank2, uint8_t *bank3,
                        uint8_t *bank4, uint8_t *bank5, uint8_t *bank6, uint8_t *bank7);
void     PPU_reset(void);
void     PPU_start_frame(void);
void     set_mirroring(uint32_t nt0, uint32_t nt1, uint32_t nt2, uint32_t nt3);
uint8_t  PPU_ReadFromPort(uint16_t addr);
void     PPU_WriteToPort(uint8_t data, uint16_t addr);
void     scanline_draw(int LineNo);
void     do_scanline_and_draw(uint8_t *buf);
void     do_scanline_and_dont_draw(int LineNo);
uint32_t NMI_enabled(void);
void     start_vblank(void);
void     end_vblank(void);
void     render_bg(uint8_t *buf);
void     render_spr(uint8_t *buf);
void     update_tile(int byte_offset, uint8_t data);

#ifdef __cplusplus
}
#endif

#endif /* NES_PPU_H */
