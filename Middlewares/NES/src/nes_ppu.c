/**
 * @file    nes_ppu.c
 * @brief   Portable NES Emulator - Picture Processing Unit (PPU) Implementation
 * @note    Hardware-independent scanline renderer; streams pixels via nes_port_draw_scanline().
 */

#include <string.h>
#include "nes_ppu.h"

#if NES_RGB565_BYTESWAP
#define NES_RGB565_VAL(c)   ((uint16_t)((((uint16_t)(c)) >> 8) | (((uint16_t)(c)) << 8)))
#else
#define NES_RGB565_VAL(c)   ((uint16_t)(c))
#endif

/* 64-entry NES master palette in RGB565 format */
const uint16_t NES_Palette[64] =
{
    NES_RGB565_VAL(0x73AE), NES_RGB565_VAL(0x20D1), NES_RGB565_VAL(0x0015), NES_RGB565_VAL(0x4013),
    NES_RGB565_VAL(0x880E), NES_RGB565_VAL(0xA802), NES_RGB565_VAL(0xA000), NES_RGB565_VAL(0x7840),
    NES_RGB565_VAL(0x4160), NES_RGB565_VAL(0x0220), NES_RGB565_VAL(0x0280), NES_RGB565_VAL(0x01E2),
    NES_RGB565_VAL(0x19EB), NES_RGB565_VAL(0x0000), NES_RGB565_VAL(0x0000), NES_RGB565_VAL(0x0000),

    NES_RGB565_VAL(0xBDF7), NES_RGB565_VAL(0x039D), NES_RGB565_VAL(0x21DD), NES_RGB565_VAL(0x801E),
    NES_RGB565_VAL(0xB817), NES_RGB565_VAL(0xE00B), NES_RGB565_VAL(0xD940), NES_RGB565_VAL(0xCA61),
    NES_RGB565_VAL(0x8B80), NES_RGB565_VAL(0x04A0), NES_RGB565_VAL(0x0540), NES_RGB565_VAL(0x0487),
    NES_RGB565_VAL(0x0411), NES_RGB565_VAL(0x0000), NES_RGB565_VAL(0x0000), NES_RGB565_VAL(0x0000),

    NES_RGB565_VAL(0xF79E), NES_RGB565_VAL(0x3DFF), NES_RGB565_VAL(0x5CBF), NES_RGB565_VAL(0xA45F),
    NES_RGB565_VAL(0xF3DF), NES_RGB565_VAL(0xFBB6), NES_RGB565_VAL(0xFBAC), NES_RGB565_VAL(0xFCC7),
    NES_RGB565_VAL(0xF5E7), NES_RGB565_VAL(0x8682), NES_RGB565_VAL(0x4EE9), NES_RGB565_VAL(0x5FD3),
    NES_RGB565_VAL(0x075B), NES_RGB565_VAL(0x0000), NES_RGB565_VAL(0x0000), NES_RGB565_VAL(0x0000),

    NES_RGB565_VAL(0xF79E), NES_RGB565_VAL(0xAF3F), NES_RGB565_VAL(0xC6BF), NES_RGB565_VAL(0xD65F),
    NES_RGB565_VAL(0xFE3F), NES_RGB565_VAL(0xFE3B), NES_RGB565_VAL(0xFDF6), NES_RGB565_VAL(0xFED5),
    NES_RGB565_VAL(0xFF34), NES_RGB565_VAL(0xE7F4), NES_RGB565_VAL(0xAF97), NES_RGB565_VAL(0xB7F9),
    NES_RGB565_VAL(0x9FFE), NES_RGB565_VAL(0x0000), NES_RGB565_VAL(0x0000), NES_RGB565_VAL(0x0000)
};

uint8_t *PPU_patterntables;

void set_tile_banks(uint8_t *bank0, uint8_t *bank1, uint8_t *bank2, uint8_t *bank3,
                    uint8_t *bank4, uint8_t *bank5, uint8_t *bank6, uint8_t *bank7)
{
    ppu->PPU_tile_banks[0] = bank0;
    ppu->PPU_tile_banks[1] = bank1;
    ppu->PPU_tile_banks[2] = bank2;
    ppu->PPU_tile_banks[3] = bank3;
    ppu->PPU_tile_banks[4] = bank4;
    ppu->PPU_tile_banks[5] = bank5;
    ppu->PPU_tile_banks[6] = bank6;
    ppu->PPU_tile_banks[7] = bank7;
}

void set_tile_bank(int i, uint8_t *bank)
{
    ppu->PPU_tile_banks[i] = bank;
}

void set_name_table(uint8_t bank, int bank_num)
{
    ppu->PPU_VRAM_banks[bank] = ppu->PPU_nametables + ((bank_num & 0x03) << 10);
}

/* $2000 flags */
uint32_t NMI_enabled(void)          { return ppu->LowRegs[0] & 0x80U; }
static uint32_t sprites_8x16(void)  { return ppu->LowRegs[0] & 0x20U; }

/* $2001 flags */
uint32_t spr_enabled(void)          { return ppu->LowRegs[1] & 0x10U; }
uint32_t bg_enabled(void)           { return ppu->LowRegs[1] & 0x08U; }
static uint32_t spr_clip_left8(void){ return !(ppu->LowRegs[1] & 0x04U); }

/* $2002 flags */
static uint32_t sprite0_hit(void)   { return ppu->LowRegs[2] & 0x40U; }

#define EXTRACT_4_PIXELS() \
    col = 0; \
    if (pattern_lo & pattern_mask) col |= (0x01U << 6); \
    if (pattern_hi & pattern_mask) col |= (0x02U << 6); \
    pattern_mask >>= 1; \
    if (pattern_lo & pattern_mask) col |= (0x01U << 4); \
    if (pattern_hi & pattern_mask) col |= (0x02U << 4); \
    pattern_mask >>= 1; \
    if (pattern_lo & pattern_mask) col |= (0x01U << 2); \
    if (pattern_hi & pattern_mask) col |= (0x02U << 2); \
    pattern_mask >>= 1; \
    if (pattern_lo & pattern_mask) col |= (0x01U << 0); \
    if (pattern_hi & pattern_mask) col |= (0x02U << 0); \
    *p++ = col;

void compile(int count, const uint8_t *src, uint8_t *dest)
{
    uint8_t destemp[16];
    uint8_t *p = destemp;
    uint8_t col;
    uint8_t pattern_lo;
    uint8_t pattern_hi;
    int i, line, pattern_mask;
    uint8_t j;

    for (i = 0; i < count; i++)
    {
        for (line = 0; line < 8; line++)
        {
            pattern_lo = *src;
            pattern_hi = *(src + 8);
            pattern_mask = 0x80;
            EXTRACT_4_PIXELS();
            pattern_mask >>= 1;
            EXTRACT_4_PIXELS();
            src++;
        }

        p = destemp;
        for (j = 0; j < 16; j++)
        {
            *dest++ = destemp[j];
        }
        src += 8;
    }
}

#define VRAM(addr)          (ppu->PPU_VRAM_banks[(addr) >> 10][(addr) & 0x3FFU])
#define TILE(addr)          (ppu->PPU_tile_banks[(addr) >> 10] + (((addr) & 0x3FFU) / 16U) * 16U)
#define TILE_OFFSET(line)   ((line) * 2)

#define LOOPY_SCANLINE_START(v, t) \
    do { \
        (v) = (uint16_t)(((v) & 0xFBE0U) | ((t) & 0x041FU)); \
    } while (0)

#define LOOPY_NEXT_LINE(v) \
    do { \
        if (((v) & 0x7000U) == 0x7000U) \
        { \
            (v) &= 0x8FFFU; \
            if (((v) & 0x03E0U) == 0x03A0U) \
            { \
                (v) ^= 0x0800U; \
                (v) &= 0xFC1FU; \
            } \
            else if (((v) & 0x03E0U) == 0x03E0U) \
            { \
                (v) &= 0xFC1FU; \
            } \
            else \
            { \
                (v) = (uint16_t)((v) + 0x0020U); \
            } \
        } \
        else \
        { \
            (v) = (uint16_t)((v) + 0x1000U); \
        } \
    } while (0)

void PPU_reset(void)
{
    int i;
    PPU_patterntables = VROM_banks;

    for (i = 0; i < 8; i++)
    {
        ppu->PPU_VRAM_banks[i] = PPU_patterntables + (i * 0x400);
    }

    ppu->PPU_VRAM_banks[0x08] = ppu->PPU_nametables;
    ppu->PPU_VRAM_banks[0x09] = ppu->PPU_nametables;
    ppu->PPU_VRAM_banks[0x0A] = ppu->PPU_nametables;
    ppu->PPU_VRAM_banks[0x0B] = ppu->PPU_nametables;

    ppu->PPU_tile_tables = VROM_tiles;
    for (i = 0; i < 8; i++)
    {
        ppu->PPU_tile_banks[i] = ppu->PPU_tile_tables + (i * 0x400);
    }

    ppu->read_2007_buffer       = 0x00;
    ppu->in_vblank              = 0;
    ppu->bg_pattern_table_addr  = 0;
    ppu->spr_pattern_table_addr = 0;
    ppu->ppu_addr_inc           = 1;
    ppu->loopy_v                = 0;
    ppu->loopy_t                = 0;
    ppu->loopy_x                = 0;
    ppu->toggle_2005_2006       = 0;
    ppu->spr_ram_rw_ptr         = 0;
    ppu->current_frame_line     = 0;

    if (RomHeader->flags_1 & 0x01U)
    {
        set_mirroring(0, 1, 0, 1); /* Vertical mirroring */
    }
    else
    {
        set_mirroring(0, 0, 1, 1); /* Horizontal mirroring */
    }
}

void set_mirroring(uint32_t nt0, uint32_t nt1, uint32_t nt2, uint32_t nt3)
{
    ppu->PPU_VRAM_banks[0x08] = ppu->PPU_nametables + (nt0 << 10);
    ppu->PPU_VRAM_banks[0x09] = ppu->PPU_nametables + (nt1 << 10);
    ppu->PPU_VRAM_banks[0x0A] = ppu->PPU_nametables + (nt2 << 10);
    ppu->PPU_VRAM_banks[0x0B] = ppu->PPU_nametables + (nt3 << 10);
}

void PPU_start_frame(void)
{
    ppu->current_frame_line = 0;
    if (spr_enabled() || bg_enabled())
    {
        ppu->loopy_v = ppu->loopy_t;
    }
}

void do_scanline_and_draw(uint8_t *buf)
{
    uint16_t i;

    if (!bg_enabled())
    {
        for (i = 0; i < NES_BACKBUF_WIDTH; i++)
        {
            buf[i] = ppu->bg_pal[0];
        }
    }

    if (spr_enabled() || bg_enabled())
    {
        LOOPY_SCANLINE_START(ppu->loopy_v, ppu->loopy_t);

        if (bg_enabled())
        {
            render_bg(buf);
        }
        else
        {
            memset(ppu->solid_buf, 0x00, sizeof(ppu->solid_buf));
        }

        if (spr_enabled())
        {
            render_spr(buf);
        }

        LOOPY_NEXT_LINE(ppu->loopy_v);
    }

    ppu->current_frame_line++;
}

void scanline_draw(int LineNo)
{
    do_scanline_and_draw(ppu->dummy_buffer);
    nes_port_draw_scanline((uint16_t)LineNo, &ppu->dummy_buffer[SIDE_MARGIN], NES_Palette);
}

void do_scanline_and_dont_draw(int LineNo)
{
    (void)LineNo;

    /* Even on skipped frames, render the scanline if Sprite 0 overlaps it and hit flag is not yet set */
    if ((!sprite0_hit()) &&
        (ppu->current_frame_line >= ((uint32_t)(spr_ram[0] + 1U))) &&
        (ppu->current_frame_line <  ((uint32_t)(spr_ram[0] + 1U + (sprites_8x16() ? 16U : 8U)))))
    {
        do_scanline_and_draw(ppu->dummy_buffer);
    }
    else
    {
        if (spr_enabled() || bg_enabled())
        {
            LOOPY_SCANLINE_START(ppu->loopy_v, ppu->loopy_t);
            LOOPY_NEXT_LINE(ppu->loopy_v);
        }
        ppu->current_frame_line++;
    }
}

void start_vblank(void)
{
    ppu->in_vblank = 1;
    ppu->LowRegs[2] |= 0x80U;
}

void end_vblank(void)
{
    ppu->in_vblank = 0;
    ppu->LowRegs[2] &= 0x3FU;
}

static uint8_t read_2007(void)
{
    uint16_t addr;
    uint8_t temp;

    addr = ppu->loopy_v;
    ppu->loopy_v = (uint16_t)(ppu->loopy_v + ppu->ppu_addr_inc);
    addr &= 0x3FFFU;

    if (addr >= 0x3000U)
    {
        if (addr >= 0x3F00U)
        {
            if (0x0000U == (addr & 0x0010U))
            {
                return ppu->bg_pal[addr & 0x000FU];
            }
            else
            {
                return ppu->spr_pal[addr & 0x000FU];
            }
        }
        addr &= 0xEFFFU;
    }

    temp = ppu->read_2007_buffer;
    ppu->read_2007_buffer = VRAM(addr);
    return temp;
}

static void write_2007(uint8_t data)
{
    uint16_t addr;

    addr = ppu->loopy_v;
    ppu->loopy_v = (uint16_t)(ppu->loopy_v + ppu->ppu_addr_inc);
    addr &= 0x3FFFU;

    if (addr >= 0x3000U)
    {
        if (addr >= 0x3F00U)
        {
            data &= 0x3FU;
            if (0x0000U == (addr & 0x000FU))
            {
                ppu->bg_pal[0] = ppu->spr_pal[0] = data;
            }
            else if (0x0000U == (addr & 0x0010U))
            {
                ppu->bg_pal[addr & 0x000FU] = data;
            }
            else
            {
                ppu->spr_pal[addr & 0x000FU] = data;
            }
            return;
        }
        addr &= 0xEFFFU;
    }

    /* Protect XIP Flash CHR-ROM against illegal $2007 writes to pattern tables ($0000-$1FFF) */
    if (addr < 0x2000U && RomHeader->num_8k_vrom_banks > 0)
    {
        return;
    }

    VRAM(addr) = data;

    if (addr < 0x2000U)
    {
#if NES_RAM_SPEED == 1
        *(TILE(addr) + (addr & 0x0FU)) = data;
#else
        update_tile((int)addr, data);
#endif
    }
}

#define UPDATE_4_PIXELS() \
    col = 0; \
    if (data & pattern_mask) col |= (bit << 6); \
    pattern_mask >>= 1; \
    if (data & pattern_mask) col |= (bit << 4); \
    pattern_mask >>= 1; \
    if (data & pattern_mask) col |= (bit << 2); \
    pattern_mask >>= 1; \
    if (data & pattern_mask) col |= (bit << 0); \
    *p++ |= (uint8_t)col;

void update_tile(int byte_offset, uint8_t data)
{
    int line = byte_offset & 0x0F;
    uint8_t *p = TILE((uint32_t)byte_offset) + TILE_OFFSET(line & 0x07);
    uint8_t bit;
    uint8_t pattern_mask;
    int col;

    /* Alignment-safe and endian-neutral bitplane clear */
    if (line < 8)
    {
        bit = 0x01U;
        p[0] &= 0xAAU;
        p[1] &= 0xAAU;
    }
    else
    {
        bit = 0x02U;
        p[0] &= 0x55U;
        p[1] &= 0x55U;
    }

    pattern_mask = 0x80U;
    UPDATE_4_PIXELS();
    pattern_mask >>= 1;
    UPDATE_4_PIXELS();
}

uint8_t PPU_ReadFromPort(uint16_t addr)
{
    uint8_t temp;

    switch (addr & 0x07U)
    {
        case 0x02U:
            ppu->toggle_2005_2006 = 0;
            temp = ppu->LowRegs[2];
            ppu->LowRegs[2] &= 0x7FU;
            return temp;

        case 0x07U:
            return read_2007();

        default:
            break;
    }

    return ppu->LowRegs[addr & 0x07U];
}

void PPU_WriteToPort(uint8_t data, uint16_t addr)
{
    ppu->LowRegs[addr & 0x07U] = data;

    switch (addr & 0x07U)
    {
        case 0U:
            ppu->bg_pattern_table_addr  = (data & 0x10U) ? 0x1000U : 0x0000U;
            ppu->spr_pattern_table_addr = (data & 0x08U) ? 0x1000U : 0x0000U;
            ppu->ppu_addr_inc           = (data & 0x04U) ? 32U : 1U;
            ppu->loopy_t = (uint16_t)((ppu->loopy_t & 0xF3FFU) | (((uint16_t)(data & 0x03U)) << 10));
            break;

        case 3U:
            ppu->spr_ram_rw_ptr = data;
            break;

        case 4U:
            spr_ram[ppu->spr_ram_rw_ptr++] = data;
            break;

        case 5U:
            ppu->toggle_2005_2006 = !ppu->toggle_2005_2006;
            if (ppu->toggle_2005_2006)
            {
                ppu->loopy_t = (uint16_t)((ppu->loopy_t & 0xFFE0U) | (((uint16_t)(data & 0xF8U)) >> 3));
                ppu->loopy_x = data & 0x07U;
            }
            else
            {
                ppu->loopy_t = (uint16_t)((ppu->loopy_t & 0xFC1FU) | (((uint16_t)(data & 0xF8U)) << 2));
                ppu->loopy_t = (uint16_t)((ppu->loopy_t & 0x8FFFU) | (((uint16_t)(data & 0x07U)) << 12));
            }
            break;

        case 6U:
            ppu->toggle_2005_2006 = !ppu->toggle_2005_2006;
            if (ppu->toggle_2005_2006)
            {
                ppu->loopy_t = (uint16_t)((ppu->loopy_t & 0x00FFU) | (((uint16_t)(data & 0x3FU)) << 8));
            }
            else
            {
                ppu->loopy_t = (uint16_t)((ppu->loopy_t & 0xFF00U) | ((uint16_t)data));
                ppu->loopy_v = ppu->loopy_t;
            }
            break;

        case 7U:
            write_2007(data);
            break;

        default:
            break;
    }
}

#define DRAW_BG_PIXEL() \
    col = attrib_bits; \
    if (pattern_lo & pattern_mask) col |= 0x01U; \
    if (pattern_hi & pattern_mask) col |= 0x02U; \
    if (col & 0x03U) \
    { \
        *p = ppu->bg_pal[col]; \
        *solid = BG_WRITTEN_FLAG; \
    } \
    else \
    { \
        *p = ppu->bg_pal[0]; \
        *solid = 0; \
    } \
    solid++; \
    p++;

#define NEW_BG_PIXEL() \
    if (col) \
    { \
        col |= attrib_bits; \
        *solid = BG_WRITTEN_FLAG; \
    } \
    else \
    { \
        col = 0; \
        *solid = 0; \
    } \
    *p = ppu->bg_pal[col]; \
    solid++; \
    p++;

void render_bg(uint8_t *buf)
{
    uint8_t *p;
    uint32_t i;
    uint8_t *solid;
    uint8_t *data;
    uint32_t col;

    uint32_t tile_x;
    uint32_t tile_y;
    uint32_t name_addr;
    uint32_t line;
    uint32_t pattern_addr;
    uint32_t attrib_addr;
    uint32_t attrib_bits;

#if NES_RAM_SPEED == 1
    uint8_t pattern_lo;
    uint8_t pattern_hi;
    uint8_t pattern_mask;
#else
    int col2;
#endif

    tile_x      = (ppu->loopy_v & 0x001FU);
    tile_y      = (ppu->loopy_v & 0x03E0U) >> 5;
    name_addr   = 0x2000U + (ppu->loopy_v & 0x0FFFU);
    attrib_addr = 0x2000U + (ppu->loopy_v & 0x0C00U) + 0x03C0U + ((tile_y & 0xFFFCU) << 1) + (tile_x >> 2);

    if (0x0000U == (tile_y & 0x0002U))
    {
        if (0x0000U == (tile_x & 0x0002U))
            attrib_bits = (uint32_t)((VRAM(attrib_addr) & 0x03U) << 2);
        else
            attrib_bits = (uint32_t)(VRAM(attrib_addr) & 0x0CU);
    }
    else if (0x0000U == (tile_x & 0x0002U))
    {
        attrib_bits = (uint32_t)((VRAM(attrib_addr) & 0x30U) >> 2);
    }
    else
    {
        attrib_bits = (uint32_t)((VRAM(attrib_addr) & 0xC0U) >> 4);
    }

    p     = buf + (SIDE_MARGIN - ppu->loopy_x);
    solid = ppu->solid_buf + (SIDE_MARGIN - ppu->loopy_x);
    line  = (ppu->loopy_v & 0x7000U) >> 12;

    for (i = 33; i; i--)
    {
        pattern_addr = ppu->bg_pattern_table_addr + ((uint32_t)VRAM(name_addr) << 4) + line;

#if NES_RAM_SPEED == 1
        data = TILE(pattern_addr) + line;
        pattern_lo = *data;
        pattern_hi = *(data + 8);
        pattern_mask = 0x80U;

        DRAW_BG_PIXEL(); pattern_mask >>= 1;
        DRAW_BG_PIXEL(); pattern_mask >>= 1;
        DRAW_BG_PIXEL(); pattern_mask >>= 1;
        DRAW_BG_PIXEL(); pattern_mask >>= 1;
        DRAW_BG_PIXEL(); pattern_mask >>= 1;
        DRAW_BG_PIXEL(); pattern_mask >>= 1;
        DRAW_BG_PIXEL(); pattern_mask >>= 1;
        DRAW_BG_PIXEL();
#else
        data = TILE(pattern_addr) + TILE_OFFSET(line);

        col2 = *data++;
        col = (uint32_t)(col2 >> 6);        NEW_BG_PIXEL();
        col = (uint32_t)((col2 >> 4) & 3);  NEW_BG_PIXEL();
        col = (uint32_t)((col2 >> 2) & 3);  NEW_BG_PIXEL();
        col = (uint32_t)(col2 & 3);         NEW_BG_PIXEL();

        col2 = *data++;
        col = (uint32_t)(col2 >> 6);        NEW_BG_PIXEL();
        col = (uint32_t)((col2 >> 4) & 3);  NEW_BG_PIXEL();
        col = (uint32_t)((col2 >> 2) & 3);  NEW_BG_PIXEL();
        col = (uint32_t)(col2 & 3);         NEW_BG_PIXEL();
#endif

        tile_x++;
        name_addr++;

        if (0x0000U == (tile_x & 0x0001U))
        {
            if (0x0000U == (tile_x & 0x0003U))
            {
                if (0x0000U == (tile_x & 0x001FU))
                {
                    name_addr   ^= 0x0400U;
                    attrib_addr ^= 0x0400U;
                    name_addr   -= 0x0020U;
                    attrib_addr -= 0x0008U;
                    tile_x      -= 0x0020U;
                }
                attrib_addr++;
            }

            if (0x0000U == (tile_y & 0x0002U))
            {
                if (0x0000U == (tile_x & 0x0002U))
                    attrib_bits = (uint32_t)((VRAM(attrib_addr) & 0x03U) << 2);
                else
                    attrib_bits = (uint32_t)(VRAM(attrib_addr) & 0x0CU);
            }
            else if (0x0000U == (tile_x & 0x0002U))
            {
                attrib_bits = (uint32_t)((VRAM(attrib_addr) & 0x30U) >> 2);
            }
            else
            {
                attrib_bits = (uint32_t)((VRAM(attrib_addr) & 0xC0U) >> 4);
            }
        }
    }
}

void render_spr(uint8_t *buf)
{
    int32_t  s;
    int32_t  spr_x;
    uint32_t spr_y;
    uint8_t *spr;
    uint8_t *p;
    int      line;
    uint8_t *solid;
    uint32_t priority;
    uint32_t tile_addr;
    int32_t  inc_x;
    int32_t  start_x, end_x;
    int32_t  x, y;
    uint32_t col;
    uint32_t num_sprites = 0;
    uint8_t *t;
    uint32_t spr_height;

#if NES_RAM_SPEED == 1
    uint8_t  pattern_lo;
    uint8_t  pattern_hi;
#else
    uint32_t pattern;
#endif

    spr_height = sprites_8x16() ? 16U : 8U;

    for (s = 0, spr = spr_ram; s < 64; s++, spr += 4)
    {
        spr_y = (uint32_t)spr[0] + 1U;

        if ((spr_y > ppu->current_frame_line) || ((spr_y + spr_height) <= ppu->current_frame_line))
        {
            continue;
        }

        num_sprites++;
        if (num_sprites > 8U)
        {
            break;
        }

        spr_x   = spr[3];
        start_x = 0;
        end_x   = 8;

        if ((spr_x + 7) > 255)
        {
            end_x -= ((spr_x + 7) - 255);
        }

        if ((spr_x < 8) && spr_clip_left8())
        {
            if (0 == spr_x)
            {
                continue;
            }
            start_x += (8 - spr_x);
        }

        y = (int32_t)ppu->current_frame_line - (int32_t)spr_y;

        p     = &buf[SIDE_MARGIN + spr_x + start_x];
        solid = &ppu->solid_buf[SIDE_MARGIN + spr_x + start_x];

        if (spr[2] & 0x40U)
        {
            inc_x   = -1;
            start_x = (8 - 1) - start_x;
            end_x   = (8 - 1) - end_x;
        }
        else
        {
            inc_x = 1;
        }

        if (spr[2] & 0x80U)
        {
            y = ((int32_t)spr_height - 1) - y;
        }

        line      = y & 7;
        priority  = spr[2] & 0x20U;
        tile_addr = (uint32_t)spr[1] << 4;

        if (sprites_8x16())
        {
            if (spr[1] & 0x01U)
            {
                tile_addr += 0x1000U;
                if (y < 8) tile_addr -= 16U;
            }
            else
            {
                if (y >= 8) tile_addr += 16U;
            }
        }
        else
        {
            tile_addr += ppu->spr_pattern_table_addr;
        }

#if NES_RAM_SPEED == 1
        t = TILE(tile_addr) + line;
        pattern_lo = *t;
        pattern_hi = *(t + 8);
#else
        t = TILE(tile_addr) + TILE_OFFSET(line);
        pattern = ((uint32_t)(*t) << 8) | (uint32_t)(*(t + 1));
#endif

        for (x = start_x; x != end_x; x += inc_x)
        {
            if (!((*solid) & SPR_WRITTEN_FLAG))
            {
#if NES_RAM_SPEED == 1
                col = (((uint32_t)(pattern_hi >> (7 - x)) << 1) & 2U) | ((uint32_t)(pattern_lo >> (7 - x)) & 1U);
#else
                col = pattern >> ((7 - (x & 7)) * 2);
#endif
                col &= 0x03U;

                if (col)
                {
                    col |= (uint32_t)(spr[2] & 0x03U) << 2;

                    if (!s && ((*solid) & BG_WRITTEN_FLAG))
                    {
                        ppu->LowRegs[2] |= 0x40U;
                    }

                    (*solid) |= SPR_WRITTEN_FLAG;

                    if (priority)
                    {
                        if (!((*solid) & BG_WRITTEN_FLAG))
                        {
                            *p = ppu->spr_pal[col];
                        }
                    }
                    else
                    {
                        *p = ppu->spr_pal[col];
                    }
                }
            }
            p++;
            solid++;
        }
    }

    if (num_sprites >= 8U)
    {
        ppu->LowRegs[2] |= 0x20U;
    }
    else
    {
        ppu->LowRegs[2] &= 0xDFU;
    }
}
