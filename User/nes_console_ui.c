/**
 * @file    nes_console_ui.c
 * @brief   Standalone FC/NES Game Console Launcher UI & Built-in Interactive Test ROM
 * @details Supports:
 *          - Automatic .nes ROM discovery across 0:/NES, 0:/GAME, 0:/, 1:/NES, 1:/
 *          - Adaptive resolution UI (240x320, 320x480, 480x800) with GBK Chinese & ASCII fallback
 *          - Triple control modes in menu: Touchscreen, USB Gamepad/Keyboard, On-board KEY0/1/2/WK_UP
 *          - Built-in zero-SD interactive 6502 Audio/Video/Gamepad Self-Test ROM
 */

#include <stdio.h>
#include <string.h>
#include "nes_console_ui.h"
#include "nes_emu.h"

#include "./SYSTEM/delay/delay.h"
#include "./MALLOC/malloc.h"
#include "./FATFS/source/ff.h"
#include "./FATFS/exfuns/exfuns.h"
#include "./BSP/LED/led.h"
#include "./BSP/KEY/key.h"
#include "./BSP/LCD/lcd.h"
#include "./BSP/TOUCH/touch.h"
#include "./BSP/SDIO/sdio_sdcard.h"
#include "./BSP/ES8388/es8388.h"
#include "./TEXT/text.h"
#include "usb_app.h"

/* =========================================================================================
 * UI Color Palette (Retro Dark Arcade Theme - RGB565)
 * ========================================================================================= */
#define COL_BG              0x0861U     /* Deep charcoal-navy background */
#define COL_HEADER_BG       0xC800U     /* Famicom crimson red header    */
#define COL_STATUS_BG       0x18E3U     /* Dark slate status strip       */
#define COL_ROW_EVEN        0x10A2U     /* Even list row                 */
#define COL_ROW_ODD         0x0861U     /* Odd list row                  */
#define COL_ROW_SEL         0x0318U     /* Highlighted selection blue    */
#define COL_BTN_BG          0x2124U     /* Bottom button background      */
#define COL_BTN_START       0x04A0U     /* Start button emerald green    */
#define COL_BTN_BORDER      0x5ACB     /* Button border steel gray      */
#define COL_TEXT_MAIN       0xFFFFU     /* Crisp white                   */
#define COL_TEXT_GOLD       0xFFE0U     /* Famicom gold                  */
#define COL_TEXT_DIM        0xAD55U     /* Muted silver                  */
#define COL_TEXT_OK         0x07E0U     /* Bright green                  */

/* =========================================================================================
 * ROM Catalog Data Structures (Allocated in SRAMIN so SRAMEX stays 100% contiguous for ROMs)
 * ========================================================================================= */
#define MAX_ROM_ENTRIES     128
#define MAX_PATH_LEN        92
#define MAX_NAME_LEN        48

typedef struct
{
    char     full_path[MAX_PATH_LEN];
    char     disp_name[MAX_NAME_LEN];
    uint32_t size_kb;
} nes_rom_item_t;

static nes_rom_item_t *s_rom_list = NULL;
static uint16_t        s_rom_count = 0;
static int16_t         s_sel_idx   = 0;
static int16_t         s_top_idx   = 0;

uint8_t g_nes_font_avail    = 0;
uint8_t g_nes_tpad_avail    = 0;
uint8_t g_nes_sd_mounted    = 0;
uint8_t g_nes_flash_mounted = 0;

/* =========================================================================================
 * Helper: Dual-Mode Text Renderer (GBK Chinese via W25Q128 or Built-in ASCII Fallback)
 * ========================================================================================= */
static void ui_draw_text(uint16_t x, uint16_t y, uint16_t max_w, uint8_t fsize, const char *str, uint16_t color)
{
    if (g_nes_font_avail)
    {
        text_show_string(x, y, max_w, fsize, (char *)str, fsize, 1, color);
    }
    else
    {
        lcd_show_string(x, y, max_w, fsize, fsize, (char *)str, color);
    }
}

/* =========================================================================================
 * Built-in Zero-SD Interactive 6502 Test ROM ( Controllable Sprite + APU Chiptune Audio! )
 * ========================================================================================= */
static void nes_run_builtin_self_test_rom(void)
{
    /*
     * Dynamically construct a valid 24KB NROM (16KB PRG + 8KB CHR) interactive test cartridge
     * in SRAMEX, execute it on the real 6502 Thumb-2 assembly core, then free it on exit.
     */
    const uint32_t rom_sz = 16U + 16384U + 8192U;
    uint8_t *rom = (uint8_t *)mymalloc(SRAMEX, rom_sz);
    uint8_t *prg;
    uint8_t *chr;
    int i;

    /* 8x8 Player Spaceship / Mushroom Sprite Tile (#2) */
    static const uint8_t tile_player[16] = {
        0x18, 0x3C, 0x7E, 0xDB, 0xFF, 0x24, 0x5A, 0xA5,
        0x00, 0x18, 0x3C, 0x24, 0x3C, 0x00, 0x24, 0x00
    };
    /* 8x8 Background Checker/Brick Tile (#1) */
    static const uint8_t tile_brick[16] = {
        0xFF, 0x81, 0x81, 0xFF, 0xFF, 0x18, 0x18, 0xFF,
        0x00, 0x7E, 0x7E, 0x00, 0x00, 0xE7, 0xE7, 0x00
    };

    /*
     * Authentic 6502 machine code program ($C000, mirrored at $8000):
     * - Initializes BG & Sprite palettes ($3F00..$3F1F)
     * - Draws decorative border tiles on NameTable 0 ($2000)
     * - Places 4x 8x8 sprites at ($78, $80) in $0200..$020F
     * - Enables APU Square1 + Triangle, plays startup chime
     * - Enables VBlank NMI ($2000=$80) & BG+Sprites ($2001=$1E)
     * - NMI Handler ($C100): Performs $4014 OAM DMA from page $02, reads $4016 controller:
     *     Up/Down/Left/Right -> Moves sprite smoothly across screen!
     *     Button A           -> Plays high chiptune note (C5) on Square 1!
     *     Button B           -> Plays bass note (G3) on Square 2!
     */
    static const uint8_t prg_boot[] = {
        0x78,                         /* C000: SEI */
        0xD8,                         /* C001: CLD */
        0xA2, 0xFF, 0x9A,             /* C002: LDX #$FF; TXS */
        0xA9, 0x00, 0x8D, 0x00, 0x20, /* C005: LDA #$00; STA $2000 */
        0x8D, 0x01, 0x20,             /* C00A: STA $2001 */
        /* Load Palette $3F00 (8 bytes BG + 8 bytes SPR) */
        0xA9, 0x3F, 0x8D, 0x06, 0x20, /* C00D: LDA #$3F; STA $2006 */
        0xA9, 0x00, 0x8D, 0x06, 0x20, /* C012: LDA #$00; STA $2006 */
        0xA9, 0x0F, 0x8D, 0x07, 0x20, /* BG0: Black */
        0xA9, 0x11, 0x8D, 0x07, 0x20, /* BG1: Blue */
        0xA9, 0x21, 0x8D, 0x07, 0x20, /* BG2: Cyan */
        0xA9, 0x30, 0x8D, 0x07, 0x20, /* BG3: White */
        0xA9, 0x3F, 0x8D, 0x06, 0x20,
        0xA9, 0x10, 0x8D, 0x06, 0x20,
        0xA9, 0x0F, 0x8D, 0x07, 0x20, /* SPR0: Black */
        0xA9, 0x16, 0x8D, 0x07, 0x20, /* SPR1: Red-Orange */
        0xA9, 0x28, 0x8D, 0x07, 0x20, /* SPR2: Yellow */
        0xA9, 0x30, 0x8D, 0x07, 0x20, /* SPR3: White */
        /* Draw top & middle brick bands on NameTable $2040 (row 2) and $2300 (row 24) */
        0xA9, 0x20, 0x8D, 0x06, 0x20,
        0xA9, 0x40, 0x8D, 0x06, 0x20,
        0xA2, 0x40,                   /* 64 bricks */
        0xA9, 0x01, 0x8D, 0x07, 0x20, /* loop1: LDA #$01; STA $2007 */
        0xCA, 0xD0, 0xF8,             /* DEX; BNE loop1 */
        0xA9, 0x23, 0x8D, 0x06, 0x20,
        0xA9, 0x20, 0x8D, 0x06, 0x20,
        0xA2, 0x40,
        0xA9, 0x01, 0x8D, 0x07, 0x20, /* loop2: LDA #$01; STA $2007 */
        0xCA, 0xD0, 0xF8,
        /* Init Sprite 0 at ($78, $74) in OAM shadow $0200..$0203 */
        0xA9, 0x74, 0x85, 0x00, 0x8D, 0x00, 0x02, /* ZP $00 = Y = 116 */
        0xA9, 0x02, 0x8D, 0x01, 0x02,             /* Tile #2 */
        0xA9, 0x00, 0x8D, 0x02, 0x02,             /* Palette 0 */
        0xA9, 0x7C, 0x85, 0x01, 0x8D, 0x03, 0x02, /* ZP $01 = X = 124 */
        /* Enable APU channels & play welcome tone */
        0xA9, 0x03, 0x8D, 0x15, 0x40, /* STA $4015 (Pulse 1 & 2) */
        0xA9, 0x8A, 0x8D, 0x00, 0x40, /* Duty 50%, decay */
        0xA9, 0xD5, 0x8D, 0x02, 0x40,
        0xA9, 0x20, 0x8D, 0x03, 0x40,
        /* Reset scroll & turn on NMI + Display */
        0xA9, 0x00, 0x8D, 0x05, 0x20,
        0x8D, 0x05, 0x20,
        0xA9, 0x80, 0x8D, 0x00, 0x20,
        0xA9, 0x1E, 0x8D, 0x01, 0x20,
        /* Infinite idle loop: JMP $C08E (relative self-jump: 4C 8E C0 -> use BNE/BEQ or CLV+BVC -2!) */
        0xB8, 0x50, 0xFD              /* CLV; BVC -3 (position-independent infinite loop!) */
    };

    static const uint8_t prg_nmi[] = {
        0x48, 0x8A, 0x48,             /* PHA; TXA; PHA */
        /* OAM Sprite DMA from $0200 */
        0xA9, 0x02, 0x8D, 0x14, 0x40,
        /* Strobe controller $4016 and shift all 8 buttons into ZP $02
         * Bit7=A, Bit6=B, Bit5=Sel, Bit4=Start, Bit3=Up, Bit2=Down, Bit1=Left, Bit0=Right */
        0xA9, 0x01, 0x8D, 0x16, 0x40,
        0xA9, 0x00, 0x8D, 0x16, 0x40,
        0x85, 0x02,
        0xA2, 0x08,
        0xAD, 0x16, 0x40,             /* read_pad: LDA $4016 */
        0x4A,                         /* LSR A (button -> Carry) */
        0x26, 0x02,                   /* ROL $02 */
        0xCA, 0xD0, 0xF7,             /* DEX; BNE read_pad */
        /* Check Button A (bit 7) -> trigger C5 note if newly pressed */
        0xA5, 0x02, 0x29, 0x80, 0xF0, 0x0F,
        0xA9, 0x88, 0x8D, 0x00, 0x40,
        0xA9, 0xAB, 0x8D, 0x02, 0x40,
        0xA9, 0x08, 0x8D, 0x03, 0x40,
        /* Check Button B (bit 6) -> trigger G4 note on Pulse 2 */
        0xA5, 0x02, 0x29, 0x40, 0xF0, 0x0F,
        0xA9, 0x48, 0x8D, 0x04, 0x40,
        0xA9, 0xE2, 0x8D, 0x06, 0x40,
        0xA9, 0x08, 0x8D, 0x07, 0x40,
        /* Check Up (bit 3) */
        0xA5, 0x02, 0x29, 0x08, 0xF0, 0x04, 0xC6, 0x00, 0xC6, 0x00,
        /* Check Down (bit 2) */
        0xA5, 0x02, 0x29, 0x04, 0xF0, 0x04, 0xE6, 0x00, 0xE6, 0x00,
        /* Check Left (bit 1) */
        0xA5, 0x02, 0x29, 0x02, 0xF0, 0x04, 0xC6, 0x01, 0xC6, 0x01,
        /* Check Right (bit 0) */
        0xA5, 0x02, 0x29, 0x01, 0xF0, 0x04, 0xE6, 0x01, 0xE6, 0x01,
        /* Write updated Y ($00) and X ($01) into OAM $0200, $0203 */
        0xA5, 0x00, 0x8D, 0x00, 0x02,
        0xA5, 0x01, 0x8D, 0x03, 0x02,
        /* Keep PPU scroll anchored at (0,0) */
        0xAD, 0x02, 0x20,
        0xA9, 0x00, 0x8D, 0x05, 0x20, 0x8D, 0x05, 0x20,
        0x68, 0xAA, 0x68, 0x40        /* PLA; TAX; PLA; RTI */
    };

    if (!rom) return;
    memset(rom, 0, rom_sz);

    /* 16-byte iNES Header: 1 x 16KB PRG, 1 x 8KB CHR, Mapper 0 */
    rom[0] = 'N'; rom[1] = 'E'; rom[2] = 'S'; rom[3] = 0x1A;
    rom[4] = 1;
    rom[5] = 1;
    rom[6] = 0;

    prg = rom + 16U;
    chr = prg + 16384U;

    memcpy(prg + 0x0000U, prg_boot, sizeof(prg_boot));
    memcpy(prg + 0x0100U, prg_nmi,  sizeof(prg_nmi));

    /* Interrupt vectors at $FFFA..$FFFF (offset 0x3FFA..0x3FFF in 16KB PRG) */
    prg[0x3FFA] = 0x00; prg[0x3FFB] = 0xC1; /* NMI   -> $C100 */
    prg[0x3FFC] = 0x00; prg[0x3FFD] = 0xC0; /* RESET -> $C000 */
    prg[0x3FFE] = 0x00; prg[0x3FFF] = 0xC1; /* IRQ   -> $C100 */

    for (i = 0; i < 16; i++)
    {
        chr[16 + i] = tile_brick[i];
        chr[32 + i] = tile_player[i];
    }

    nes_emu_run_memory(rom, rom_sz);
    myfree(SRAMEX, rom);
}

/* =========================================================================================
 * Multi-Directory .nes File Scanner
 * ========================================================================================= */
static uint8_t is_nes_extension(const char *fname)
{
    size_t len = strlen(fname);
    if (len < 5) return 0;
    const char *ext = fname + len - 4;
    return (ext[0] == '.' &&
            (ext[1] == 'n' || ext[1] == 'N') &&
            (ext[2] == 'e' || ext[2] == 'E') &&
            (ext[3] == 's' || ext[3] == 'S')) ? 1U : 0U;
}

static void scan_single_folder(const char *dir_path)
{
    DIR dir_obj;
    FILINFO *finfo;

    if (s_rom_count >= MAX_ROM_ENTRIES) return;

    finfo = (FILINFO *)mymalloc(SRAMIN, sizeof(FILINFO));
    if (!finfo) return;

    if (f_opendir(&dir_obj, dir_path) == FR_OK)
    {
        while (s_rom_count < MAX_ROM_ENTRIES)
        {
            if (f_readdir(&dir_obj, finfo) != FR_OK || finfo->fname[0] == 0)
            {
                break;
            }
            if (finfo->fattrib & AM_DIR)
            {
                continue;
            }
            if (is_nes_extension(finfo->fname))
            {
                nes_rom_item_t *item = &s_rom_list[s_rom_count];
                size_t dlen = strlen(dir_path);

                if (dir_path[dlen - 1] == '/' || dir_path[dlen - 1] == ':')
                {
                    snprintf(item->full_path, MAX_PATH_LEN, "%s%s", dir_path, finfo->fname);
                }
                else
                {
                    snprintf(item->full_path, MAX_PATH_LEN, "%s/%s", dir_path, finfo->fname);
                }

                strncpy(item->disp_name, finfo->fname, MAX_NAME_LEN - 1);
                item->disp_name[MAX_NAME_LEN - 1] = '\0';
                item->size_kb = (uint32_t)((finfo->fsize + 1023U) / 1024U);
                s_rom_count++;
            }
        }
        f_closedir(&dir_obj); /* Properly close directory handle */
    }

    myfree(SRAMIN, finfo);
}

static void nes_scan_all_roms(void)
{
    s_rom_count = 0;
    s_sel_idx   = 0;
    s_top_idx   = 0;

    /* Try remounting SD card in case user hot-inserted TF card */
    if (sd_init() == 0 && f_mount(fs[0], "0:", 1) == FR_OK)
    {
        g_nes_sd_mounted = 1;
        scan_single_folder("0:/NES");
        scan_single_folder("0:/GAME");
        scan_single_folder("0:/");
    }
    else
    {
        g_nes_sd_mounted = 0;
    }

    if (g_nes_flash_mounted)
    {
        scan_single_folder("1:/NES");
        scan_single_folder("1:/");
    }
}

/* =========================================================================================
 * Adaptive Console UI Layout & Rendering
 * ========================================================================================= */
typedef struct
{
    uint16_t hdr_h;
    uint16_t sta_h;
    uint16_t ftr_h;
    uint16_t row_h;
    uint16_t list_y;
    uint16_t rows_per_page;
    uint8_t  fsize;
    uint8_t  hdr_fsize;
} ui_layout_t;

static void ui_compute_layout(ui_layout_t *ly)
{
    if (lcddev.width >= 700)        /* 800x480 4.3"/7" Capacitive Landscape */
    {
        ly->hdr_h     = 40;
        ly->sta_h     = 26;
        ly->ftr_h     = 52;
        ly->row_h     = 32;
        ly->fsize     = 16;
        ly->hdr_fsize = 24;
    }
    else if (lcddev.width >= 480)   /* 480x320 or 480x800 */
    {
        ly->hdr_h     = 34;
        ly->sta_h     = 22;
        ly->ftr_h     = 44;
        ly->row_h     = 28;
        ly->fsize     = 16;
        ly->hdr_fsize = 16;
    }
    else if (lcddev.width >= 320)
    {
        ly->hdr_h     = 32;
        ly->sta_h     = 22;
        ly->ftr_h     = 42;
        ly->row_h     = 26;
        ly->fsize     = 16;
        ly->hdr_fsize = 16;
    }
    else
    {
        ly->hdr_h     = 26;
        ly->sta_h     = 18;
        ly->ftr_h     = 36;
        ly->row_h     = 20;
        ly->fsize     = 12;
        ly->hdr_fsize = 16;
    }

    ly->list_y = (uint16_t)(ly->hdr_h + ly->sta_h);
    ly->rows_per_page = (uint16_t)((lcddev.height - ly->list_y - ly->ftr_h) / ly->row_h);
    if (ly->rows_per_page == 0) ly->rows_per_page = 1;
}

static void ui_draw_status_strip(const ui_layout_t *ly)
{
    char buf[112];
    const char *usb_str;
    const char *tp_str = (tp_dev.touchtype & 0x80U) ? "CTP" : "RTP";

    lcd_fill(0, ly->hdr_h, lcddev.width - 1, ly->hdr_h + ly->sta_h - 1, COL_STATUS_BG);

    if (g_nes_font_avail)
    {
        /* GBK: 手柄 / 键盘 / 触屏虚拟手柄 */
        if (usbx.hdevclass == 4)      usb_str = "USB:\xCA\xD6\xB1\xFA";
        else if (usbx.hdevclass == 3) usb_str = "USB:\xBC\xFC\xC5\xCC";
        else                          usb_str = "\xB4\xA5\xC6\xC1\xCA\xD6\xB1\xFA";
    }
    else
    {
        if (usbx.hdevclass == 4)      usb_str = "USB:PAD";
        else if (usbx.hdevclass == 3) usb_str = "USB:KBD";
        else                          usb_str = "TOUCH-PAD";
    }

    if (lcddev.width >= 480)
    {
        const char *ic_tag = ((tp_dev.touchtype & 0x80U) && tp_dev.scan == gt9xxx_scan) ? g_gt9xxx_pid : tp_str;
        snprintf(buf, sizeof(buf), "LCD:%ux%u(%04X/GT%s)  SD:%s  %s  VOL:%u/30  ROM:%u",
                 (unsigned)lcddev.width, (unsigned)lcddev.height, (unsigned)lcddev.id, ic_tag,
                 g_nes_sd_mounted ? "OK" : "--",
                 usb_str,
                 (unsigned)es8388set.mvol,
                 (unsigned)s_rom_count);
    }
    else
    {
        snprintf(buf, sizeof(buf), "%ux%u %s SD:%s VOL:%u ROM:%u",
                 (unsigned)lcddev.width, (unsigned)lcddev.height, tp_str,
                 g_nes_sd_mounted ? "OK" : "--",
                 (unsigned)es8388set.mvol,
                 (unsigned)s_rom_count);
    }

    ui_draw_text(6, ly->hdr_h + (ly->sta_h - (ly->fsize == 12 ? 12 : 16)) / 2,
                 lcddev.width - 12, (ly->fsize == 12 ? 12 : 16), buf, COL_TEXT_GOLD);
}

static void ui_draw_rom_list(const ui_layout_t *ly)
{
    uint16_t r;
    uint16_t list_bottom = (uint16_t)(lcddev.height - ly->ftr_h - 1);

    if (s_rom_count == 0)
    {
        lcd_fill(0, ly->list_y, lcddev.width - 1, list_bottom, COL_BG);
        if (g_nes_font_avail)
        {
            /* GBK: 未找到.nes游戏! 请将ROM放入SD卡 0:/NES 目录 */
            ui_draw_text(12, ly->list_y + 24, lcddev.width - 24, ly->fsize,
                         "\xCE\xB4\xD5\xD2\xB5\xBD .nes \xD3\xCE\xCF\xB7\xCE\xC4\xBC\xFE!", COL_TEXT_GOLD);
            ui_draw_text(12, ly->list_y + 24 + ly->row_h, lcddev.width - 24, ly->fsize,
                         "\xC7\xEB\xBD\xAB\xD3\xCE\xCF\xB7\xB7\xC5\xC8\xEB TF\xBF\xA8 0:/NES \xC4\xBF\xC2\xBC", COL_TEXT_MAIN);
            ui_draw_text(12, ly->list_y + 24 + ly->row_h * 2, lcddev.width - 24, ly->fsize,
                         "\xBF\xC9\xB5\xE3\xBB\xF7\xCF\xC2\xB7\xBD [DEMO] \xD4\xCB\xD0\xD0\xC4\xDA\xD6\xC3\xD7\xD4\xBC\xEC\xD3\xCE\xCF\xB7", COL_TEXT_OK);
        }
        else
        {
            lcd_show_string(12, ly->list_y + 24, lcddev.width - 24, ly->fsize, ly->fsize,
                            "No .nes files found on SD Card!", COL_TEXT_GOLD);
            lcd_show_string(12, ly->list_y + 24 + ly->row_h, lcddev.width - 24, ly->fsize, ly->fsize,
                            "Put ROMs in 0:/NES or 0:/ and RESCAN.", COL_TEXT_MAIN);
            lcd_show_string(12, ly->list_y + 24 + ly->row_h * 2, lcddev.width - 24, ly->fsize, ly->fsize,
                            "Tap [DEMO] below to run built-in test!", COL_TEXT_OK);
        }
        return;
    }

    if (s_sel_idx < s_top_idx)
    {
        s_top_idx = s_sel_idx;
    }
    else if (s_sel_idx >= s_top_idx + (int16_t)ly->rows_per_page)
    {
        s_top_idx = (int16_t)(s_sel_idx - (int16_t)ly->rows_per_page + 1);
    }

    for (r = 0; r < ly->rows_per_page; r++)
    {
        int16_t  idx = (int16_t)(s_top_idx + (int16_t)r);
        uint16_t y0  = (uint16_t)(ly->list_y + r * ly->row_h);
        uint16_t y1  = (uint16_t)(y0 + ly->row_h - 1);

        if (idx < (int16_t)s_rom_count)
        {
            uint16_t bg = (idx == s_sel_idx) ? COL_ROW_SEL : ((r & 1U) ? COL_ROW_ODD : COL_ROW_EVEN);
            uint16_t fg = (idx == s_sel_idx) ? COL_TEXT_GOLD : COL_TEXT_MAIN;
            uint16_t ty = (uint16_t)(y0 + (ly->row_h - ly->fsize) / 2U);
            char     num_str[12];
            char     sz_str[16];
            uint16_t sz_w = (uint16_t)(6U * (ly->fsize / 2U) + 8U);

            lcd_fill(0, y0, lcddev.width - 1, y1, bg);
            snprintf(num_str, sizeof(num_str), "%02d.", idx + 1);
            lcd_show_string(6, ty, 32, ly->fsize, ly->fsize, num_str, (idx == s_sel_idx) ? COL_TEXT_OK : COL_TEXT_DIM);

            ui_draw_text(34, ty, (uint16_t)(lcddev.width - 38U - sz_w), ly->fsize, s_rom_list[idx].disp_name, fg);

            snprintf(sz_str, sizeof(sz_str), "%4uKB", (unsigned)s_rom_list[idx].size_kb);
            lcd_show_string((uint16_t)(lcddev.width - sz_w), ty, sz_w, ly->fsize, ly->fsize, sz_str, COL_TEXT_DIM);
        }
        else
        {
            lcd_fill(0, y0, lcddev.width - 1, y1, COL_BG);
        }
    }

    /* Clear any leftover pixels between last row and footer */
    if (ly->list_y + ly->rows_per_page * ly->row_h <= list_bottom)
    {
        lcd_fill(0, (uint16_t)(ly->list_y + ly->rows_per_page * ly->row_h), lcddev.width - 1, list_bottom, COL_BG);
    }
}

static void ui_draw_footer_buttons(const ui_layout_t *ly)
{
    static const char *const labels_en[6] = { "PREV", "NEXT", "VOL", "SCAN", "DEMO", "PLAY" };
    /* GBK labels: 上页, 下页, 音量, 刷新, 自检, 开始 */
    static const char *const labels_zh[6] = {
        "\xC9\xCF\xD2\xB3", "\xCF\xC2\xD2\xB3", "\xD2\xF4\xC1\xBF",
        "\xCB\xA2\xD0\xC2", "\xD7\xD4\xBC\xEC", "\xBF\xAA\xCA\xBC"
    };
    uint16_t y0    = (uint16_t)(lcddev.height - ly->ftr_h);
    uint16_t btn_w = (uint16_t)(lcddev.width / 6U);
    uint8_t  i;

    lcd_fill(0, y0, lcddev.width - 1, lcddev.height - 1, COL_STATUS_BG);

    for (i = 0; i < 6; i++)
    {
        uint16_t bx0 = (uint16_t)(i * btn_w + 2U);
        uint16_t bx1 = (uint16_t)((i == 5) ? (lcddev.width - 3U) : ((i + 1U) * btn_w - 3U));
        uint16_t bg  = (i == 5) ? COL_BTN_START : COL_BTN_BG;
        const char *cap = g_nes_font_avail ? labels_zh[i] : labels_en[i];
        uint16_t tw  = (uint16_t)(strlen(cap) * (ly->fsize / 2U));
        uint16_t tx  = (uint16_t)(bx0 + ((bx1 - bx0 + 1U > tw) ? ((bx1 - bx0 + 1U - tw) / 2U) : 2U));
        uint16_t ty  = (uint16_t)(y0 + (ly->ftr_h - ly->fsize) / 2U);

        lcd_fill(bx0, (uint16_t)(y0 + 4U), bx1, (uint16_t)(lcddev.height - 5U), bg);
        lcd_draw_rectangle(bx0, (uint16_t)(y0 + 4U), bx1, (uint16_t)(lcddev.height - 5U), COL_BTN_BORDER);
        ui_draw_text(tx, ty, (uint16_t)(bx1 - bx0), ly->fsize, cap, COL_TEXT_MAIN);
    }
}

static void ui_draw_full_screen(const ui_layout_t *ly)
{
    const char *title = "STM32F407 FC/NES CONSOLE";
    uint16_t title_w  = (uint16_t)(strlen(title) * (ly->hdr_fsize / 2U));
    uint16_t title_x  = (lcddev.width > title_w) ? (uint16_t)((lcddev.width - title_w) / 2U) : 6U;

    lcd_fill(0, 0, lcddev.width - 1, ly->hdr_h - 1, COL_HEADER_BG);
    lcd_show_string(title_x, (uint16_t)((ly->hdr_h - ly->hdr_fsize) / 2U),
                    lcddev.width - 8, ly->hdr_fsize, ly->hdr_fsize, (char *)title, COL_TEXT_MAIN);

    ui_draw_status_strip(ly);
    ui_draw_rom_list(ly);
    ui_draw_footer_buttons(ly);
}

static void ui_show_popup(const ui_layout_t *ly, const char *msg_zh_gbk, const char *msg_en, uint16_t border_col)
{
    uint16_t bw = (lcddev.width >= 320) ? 240 : 210;
    uint16_t bh = 72;
    uint16_t bx = (uint16_t)((lcddev.width - bw) / 2U);
    uint16_t by = (uint16_t)((lcddev.height - bh) / 2U);

    lcd_fill(bx, by, (uint16_t)(bx + bw - 1U), (uint16_t)(by + bh - 1U), COL_STATUS_BG);
    lcd_draw_rectangle(bx, by, (uint16_t)(bx + bw - 1U), (uint16_t)(by + bh - 1U), border_col);
    ui_draw_text((uint16_t)(bx + 12U), (uint16_t)(by + (bh - ly->fsize) / 2U),
                 (uint16_t)(bw - 24U), ly->fsize,
                 g_nes_font_avail ? msg_zh_gbk : msg_en, COL_TEXT_GOLD);
}

static void ui_wait_touch_release(void)
{
    uint8_t guard = 0;
    while (guard < 40U)
    {
        tp_dev.scan(0);
        if ((tp_dev.sta & TP_PRES_DOWN) == 0)
        {
            break;
        }
        delay_ms(10);
        guard++;
    }
}

static void ui_cycle_volume(const ui_layout_t *ly)
{
    if (es8388set.mvol == 0)       es8388set.mvol = 6;
    else if (es8388set.mvol < 12)  es8388set.mvol = 12;
    else if (es8388set.mvol < 18)  es8388set.mvol = 18;
    else if (es8388set.mvol < 24)  es8388set.mvol = 24;
    else if (es8388set.mvol < 30)  es8388set.mvol = 30;
    else                           es8388set.mvol = 0;
    ui_draw_status_strip(ly);
}

static void ui_launch_selected_rom(const ui_layout_t *ly)
{
    nes_err_t err;

    ui_wait_touch_release();

    if (s_rom_count == 0)
    {
        nes_run_builtin_self_test_rom();
        ui_wait_touch_release();
        ui_draw_full_screen(ly);
        return;
    }

    /* GBK: 正在加载游戏... */
    ui_show_popup(ly, "\xD5\xFD\xD4\xDA\xBC\xD3\xD4\xD8\xD3\xCE\xCF\xB7...", "Loading NES ROM...", COL_TEXT_OK);

    err = nes_emu_run_file(s_rom_list[s_sel_idx].full_path);
    if (err != NES_OK)
    {
        if (err == NES_ERR_NOMEM)
        {
            /* GBK: 内存不足! */
            ui_show_popup(ly, "\xC4\xDA\xB4\xE6\xB2\xBB\xD7\xE3!", "Out of Memory!", RED);
        }
        else if (err == NES_ERR_UNSUP_MAP)
        {
            /* GBK: 暂不支持该Mapper! */
            ui_show_popup(ly, "\xD4\xDD\xB2\xBB\xD6\xA7\xB3\xD6\xB8\xC3 Mapper!", "Unsupported Mapper!", RED);
        }
        else
        {
            /* GBK: 文件读取或格式错误! */
            ui_show_popup(ly, "\xCE\xC4\xBC\xFE\xB6\xC1\xC8\xA1\xBB\xF2\xB8\xF1\xCA\xBD\xB4\xED\xCe\xF3!", "ROM File Read Error!", RED);
        }
        delay_ms(1200);
    }

    /* Wait until WK_UP and touchscreen are released before returning to menu */
    while (WK_UP == 1)
    {
        delay_ms(10);
    }
    ui_wait_touch_release();
    ui_draw_full_screen(ly);
}

/* =========================================================================================
 * Main Console Menu Event Loop
 * ========================================================================================= */
void nes_console_run(void)
{
    ui_layout_t ly;
    uint8_t     last_usb_class = 0xFFU;
    uint8_t     last_pad       = 0;
    uint8_t     touch_was_down = 0;
    uint16_t    led_tick       = 0;

    s_rom_list = (nes_rom_item_t *)mymalloc(SRAMIN, sizeof(nes_rom_item_t) * MAX_ROM_ENTRIES);
    ui_compute_layout(&ly);
    nes_scan_all_roms();
    ui_draw_full_screen(&ly);
    last_usb_class = usbx.hdevclass;

    while (1)
    {
        uint8_t key;
        uint8_t cur_pad = 0;
        uint8_t new_pad;

        /* 1. Poll USB HID hot-plug & controller input */
        while ((usbx.bDeviceState & 0xC0U) == 0x40U)
        {
            usbapp_pulling();
        }
        usbapp_pulling();

        if (usbx.hdevclass != last_usb_class)
        {
            last_usb_class = usbx.hdevclass;
            ui_draw_status_strip(&ly);
        }

        if (usbx.hdevclass == 4)
        {
            cur_pad = fcpad.ctrlval;
        }
        else if (usbx.hdevclass == 3)
        {
            KEYBRD_FCPAD_Decode(NULL, 0);
            cur_pad = (uint8_t)(fcpad.ctrlval | fcpad1.ctrlval);
        }
        new_pad  = (uint8_t)(cur_pad & (uint8_t)(~last_pad));
        last_pad = cur_pad;

        /* 2. Poll physical board buttons */
        key = key_scan(0);

        if ((key == KEY2_PRES || (new_pad & NES_PAD_UP)) && s_rom_count > 0)
        {
            s_sel_idx = (s_sel_idx > 0) ? (int16_t)(s_sel_idx - 1) : (int16_t)(s_rom_count - 1);
            ui_draw_rom_list(&ly);
        }
        else if ((key == KEY1_PRES || (new_pad & NES_PAD_DOWN)) && s_rom_count > 0)
        {
            s_sel_idx = (s_sel_idx + 1 < (int16_t)s_rom_count) ? (int16_t)(s_sel_idx + 1) : 0;
            ui_draw_rom_list(&ly);
        }
        else if ((new_pad & NES_PAD_LEFT) && s_rom_count > 0)
        {
            s_sel_idx -= (int16_t)ly.rows_per_page;
            if (s_sel_idx < 0) s_sel_idx = 0;
            ui_draw_rom_list(&ly);
        }
        else if ((new_pad & NES_PAD_RIGHT) && s_rom_count > 0)
        {
            s_sel_idx += (int16_t)ly.rows_per_page;
            if (s_sel_idx >= (int16_t)s_rom_count) s_sel_idx = (int16_t)(s_rom_count - 1);
            ui_draw_rom_list(&ly);
        }
        else if (key == WKUP_PRES)
        {
            ui_cycle_volume(&ly);
        }
        else if (key == KEY0_PRES || (new_pad & (NES_PAD_START | NES_PAD_A)))
        {
            ui_launch_selected_rom(&ly);
            last_usb_class = usbx.hdevclass;
            last_pad       = 0xFFU;
        }

        /* 3. Poll Touchscreen */
        tp_dev.scan(0);
        if (tp_dev.sta & TP_PRES_DOWN)
        {
            if (!touch_was_down && tp_dev.x[0] < lcddev.width && tp_dev.y[0] < lcddev.height)
            {
                uint16_t tx = tp_dev.x[0];
                uint16_t ty = tp_dev.y[0];
                touch_was_down = 1;

                if (ty >= lcddev.height - ly.ftr_h)
                {
                    /* Footer 6-button toolbar: PREV | NEXT | VOL | SCAN | DEMO | PLAY */
                    uint8_t btn_idx = (uint8_t)((tx * 6U) / lcddev.width);
                    if (btn_idx == 0 && s_rom_count > 0)        /* PREV PAGE */
                    {
                        s_sel_idx -= (int16_t)ly.rows_per_page;
                        if (s_sel_idx < 0) s_sel_idx = 0;
                        ui_draw_rom_list(&ly);
                    }
                    else if (btn_idx == 1 && s_rom_count > 0)   /* NEXT PAGE */
                    {
                        s_sel_idx += (int16_t)ly.rows_per_page;
                        if (s_sel_idx >= (int16_t)s_rom_count) s_sel_idx = (int16_t)(s_rom_count - 1);
                        ui_draw_rom_list(&ly);
                    }
                    else if (btn_idx == 2)                      /* VOLUME */
                    {
                        ui_cycle_volume(&ly);
                    }
                    else if (btn_idx == 3)                      /* RESCAN SD */
                    {
                        nes_scan_all_roms();
                        ui_draw_status_strip(&ly);
                        ui_draw_rom_list(&ly);
                    }
                    else if (btn_idx == 4)                      /* BUILT-IN DEMO */
                    {
                        ui_wait_touch_release();
                        nes_run_builtin_self_test_rom();
                        ui_wait_touch_release();
                        ui_draw_full_screen(&ly);
                        last_usb_class = usbx.hdevclass;
                    }
                    else if (btn_idx == 5)                      /* PLAY */
                    {
                        ui_launch_selected_rom(&ly);
                        last_usb_class = usbx.hdevclass;
                    }
                }
                else if (ty >= ly.list_y && s_rom_count > 0)
                {
                    /* Tap on a ROM row: first tap selects, tapping already-selected row launches! */
                    int16_t tapped = (int16_t)(s_top_idx + (int16_t)((ty - ly.list_y) / ly.row_h));
                    if (tapped >= 0 && tapped < (int16_t)s_rom_count)
                    {
                        if (tapped == s_sel_idx)
                        {
                            ui_launch_selected_rom(&ly);
                            last_usb_class = usbx.hdevclass;
                        }
                        else
                        {
                            s_sel_idx = tapped;
                            ui_draw_rom_list(&ly);
                        }
                    }
                }
            }
        }
        else
        {
            touch_was_down = 0;
        }

        delay_ms(10);
        led_tick++;
        if (led_tick >= 50)
        {
            led_tick = 0;
            LED0_TOGGLE();
        }
    }
}
