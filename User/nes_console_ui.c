/**
 * @file    nes_console_ui.c
 * @brief   Standalone FC/NES Game Console Launcher UI & Dual-Drive (SD + SPI Flash) File Manager
 * @details Supports:
 *          - Full recursive .nes ROM discovery (up to 3 directory levels) across BOTH:
 *              * 1: Onboard W25Q128 16MB SPI Flash (12MB FatFs partition, any subfolder)
 *              * 0: SDIO TF/SD Card (any subfolder)
 *          - Color-coded [FLS] (Cyan) & [SD] (Green) badges + Tap-on-Status-Bar drive filter
 *            ([ALL 全部] / [FLASH 板载1:] / [SD卡 0:])
 *          - One-click Touchscreen [拷入FLS / TO-FLS] to install .nes games from SD Card (0:)
 *            into Onboard SPI Flash (1:/NES/) for standalone zero-SD offline play, plus two-tap
 *            confirmed [删FLS / DEL-FLS] to free SPI Flash space
 *          - Built-in zero-storage interactive 6502 Audio/Video/Gamepad Self-Test ROM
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
#include "./BSP/NORFLASH/norflash.h"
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
#define COL_BTN_FLASH       0x1A68U     /* Copy-to-Flash steel blue      */
#define COL_BTN_DEL_WARN    0x9100U     /* Delete confirm warning amber  */
#define COL_BTN_START       0x04A0U     /* Start button emerald green    */
#define COL_BTN_BORDER      0x5ACBU     /* Button border steel gray      */
#define COL_TEXT_MAIN       0xFFFFU     /* Crisp white                   */
#define COL_TEXT_GOLD       0xFFE0U     /* Famicom gold                  */
#define COL_TEXT_DIM        0xAD55U     /* Muted silver                  */
#define COL_TEXT_OK         0x07E0U     /* Bright green (SD badge)       */
#define COL_TEXT_CYAN       0x07FFU     /* Bright cyan (SPI Flash badge) */

/* =========================================================================================
 * ROM Catalog Data Structures (Allocated in SRAMIN so SRAMEX stays 100% contiguous for ROMs)
 * ========================================================================================= */
#define MAX_ROM_ENTRIES     128
#define MAX_PATH_LEN        96
#define MAX_NAME_LEN        52
#define MAX_SCAN_DEPTH      3U

#define DRIVE_FILTER_ALL    0U          /* Show both 1: SPI Flash and 0: SD Card */
#define DRIVE_FILTER_FLASH  1U          /* Show only 1: Onboard SPI Flash        */
#define DRIVE_FILTER_SD     2U          /* Show only 0: TF/SD Card               */

typedef struct
{
    char     full_path[MAX_PATH_LEN];
    char     disp_name[MAX_NAME_LEN];
    uint32_t size_kb;
    uint8_t  is_flash;                  /* 1 = 1: Onboard SPI Flash, 0 = 0: SD Card */
} nes_rom_item_t;

static nes_rom_item_t *s_rom_list          = NULL;
static uint16_t        s_rom_count         = 0;
static uint16_t        s_flash_rom_cnt     = 0;
static uint16_t        s_sd_rom_cnt        = 0;
static int16_t         s_sel_idx           = 0;
static int16_t         s_top_idx           = 0;
static uint8_t         s_drive_filter      = DRIVE_FILTER_ALL;
static uint8_t         s_del_confirm_armed = 0;

uint8_t  g_nes_font_avail    = 0;
uint8_t  g_nes_tpad_avail    = 0;
uint8_t  g_nes_sd_mounted    = 0;
uint8_t  g_nes_flash_mounted = 0;
uint32_t g_nes_flash_free_kb = 0;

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
 * Built-in Zero-Storage Interactive 6502 Test ROM (Controllable Sprite + APU Chiptune!)
 * ========================================================================================= */
static void nes_run_builtin_self_test_rom(void)
{
    const uint32_t rom_sz = 16U + 16384U + 8192U;
    uint8_t *rom = (uint8_t *)mymalloc(SRAMEX, rom_sz);
    uint8_t *prg;
    uint8_t *chr;
    int i;

    static const uint8_t tile_player[16] = {
        0x18, 0x3C, 0x7E, 0xDB, 0xFF, 0x24, 0x5A, 0xA5,
        0x00, 0x18, 0x3C, 0x24, 0x3C, 0x00, 0x24, 0x00
    };
    static const uint8_t tile_brick[16] = {
        0xFF, 0x81, 0x81, 0xFF, 0xFF, 0x18, 0x18, 0xFF,
        0x00, 0x7E, 0x7E, 0x00, 0x00, 0xE7, 0xE7, 0x00
    };

    static const uint8_t prg_boot[] = {
        0x78,                         /* C000: SEI */
        0xD8,                         /* C001: CLD */
        0xA2, 0xFF, 0x9A,             /* C002: LDX #$FF; TXS */
        0xA9, 0x00, 0x8D, 0x00, 0x20, /* C005: LDA #$00; STA $2000 */
        0x8D, 0x01, 0x20,             /* C00A: STA $2001 */
        0xA9, 0x3F, 0x8D, 0x06, 0x20,
        0xA9, 0x00, 0x8D, 0x06, 0x20,
        0xA9, 0x0F, 0x8D, 0x07, 0x20,
        0xA9, 0x11, 0x8D, 0x07, 0x20,
        0xA9, 0x21, 0x8D, 0x07, 0x20,
        0xA9, 0x30, 0x8D, 0x07, 0x20,
        0xA9, 0x3F, 0x8D, 0x06, 0x20,
        0xA9, 0x10, 0x8D, 0x06, 0x20,
        0xA9, 0x0F, 0x8D, 0x07, 0x20,
        0xA9, 0x16, 0x8D, 0x07, 0x20,
        0xA9, 0x28, 0x8D, 0x07, 0x20,
        0xA9, 0x30, 0x8D, 0x07, 0x20,
        0xA9, 0x20, 0x8D, 0x06, 0x20,
        0xA9, 0x40, 0x8D, 0x06, 0x20,
        0xA2, 0x40,
        0xA9, 0x01, 0x8D, 0x07, 0x20,
        0xCA, 0xD0, 0xF8,
        0xA9, 0x23, 0x8D, 0x06, 0x20,
        0xA9, 0x20, 0x8D, 0x06, 0x20,
        0xA2, 0x40,
        0xA9, 0x01, 0x8D, 0x07, 0x20,
        0xCA, 0xD0, 0xF8,
        0xA9, 0x74, 0x85, 0x00, 0x8D, 0x00, 0x02,
        0xA9, 0x02, 0x8D, 0x01, 0x02,
        0xA9, 0x00, 0x8D, 0x02, 0x02,
        0xA9, 0x7C, 0x85, 0x01, 0x8D, 0x03, 0x02,
        0xA9, 0x03, 0x8D, 0x15, 0x40,
        0xA9, 0x8A, 0x8D, 0x00, 0x40,
        0xA9, 0xD5, 0x8D, 0x02, 0x40,
        0xA9, 0x20, 0x8D, 0x03, 0x40,
        0xA9, 0x00, 0x8D, 0x05, 0x20,
        0x8D, 0x05, 0x20,
        0xA9, 0x80, 0x8D, 0x00, 0x20,
        0xA9, 0x1E, 0x8D, 0x01, 0x20,
        0xB8, 0x50, 0xFD
    };

    static const uint8_t prg_nmi[] = {
        0x48, 0x8A, 0x48,
        0xA9, 0x02, 0x8D, 0x14, 0x40,
        0xA9, 0x01, 0x8D, 0x16, 0x40,
        0xA9, 0x00, 0x8D, 0x16, 0x40,
        0x85, 0x02,
        0xA2, 0x08,
        0xAD, 0x16, 0x40,
        0x4A,
        0x26, 0x02,
        0xCA, 0xD0, 0xF7,
        0xA5, 0x02, 0x29, 0x80, 0xF0, 0x0F,
        0xA9, 0x88, 0x8D, 0x00, 0x40,
        0xA9, 0xAB, 0x8D, 0x02, 0x40,
        0xA9, 0x08, 0x8D, 0x03, 0x40,
        0xA5, 0x02, 0x29, 0x40, 0xF0, 0x0F,
        0xA9, 0x48, 0x8D, 0x04, 0x40,
        0xA9, 0xE2, 0x8D, 0x06, 0x40,
        0xA9, 0x08, 0x8D, 0x07, 0x40,
        0xA5, 0x02, 0x29, 0x08, 0xF0, 0x04, 0xC6, 0x00, 0xC6, 0x00,
        0xA5, 0x02, 0x29, 0x04, 0xF0, 0x04, 0xE6, 0x00, 0xE6, 0x00,
        0xA5, 0x02, 0x29, 0x02, 0xF0, 0x04, 0xC6, 0x01, 0xC6, 0x01,
        0xA5, 0x02, 0x29, 0x01, 0xF0, 0x04, 0xE6, 0x01, 0xE6, 0x01,
        0xA5, 0x00, 0x8D, 0x00, 0x02,
        0xA5, 0x01, 0x8D, 0x03, 0x02,
        0xAD, 0x02, 0x20,
        0xA9, 0x00, 0x8D, 0x05, 0x20, 0x8D, 0x05, 0x20,
        0x68, 0xAA, 0x68, 0x40
    };

    if (!rom) return;
    memset(rom, 0, rom_sz);

    rom[0] = 'N'; rom[1] = 'E'; rom[2] = 'S'; rom[3] = 0x1A;
    rom[4] = 1;
    rom[5] = 1;
    rom[6] = 0;

    prg = rom + 16U;
    chr = prg + 16384U;

    memcpy(prg + 0x0000U, prg_boot, sizeof(prg_boot));
    memcpy(prg + 0x0100U, prg_nmi,  sizeof(prg_nmi));

    prg[0x3FFA] = 0x00; prg[0x3FFB] = 0xC1;
    prg[0x3FFC] = 0x00; prg[0x3FFD] = 0xC0;
    prg[0x3FFE] = 0x00; prg[0x3FFF] = 0xC1;

    for (i = 0; i < 16; i++)
    {
        chr[16 + i] = tile_brick[i];
        chr[32 + i] = tile_player[i];
    }

    nes_emu_run_memory(rom, rom_sz);
    myfree(SRAMEX, rom);
}

/* =========================================================================================
 * Dual-Drive Recursive .nes File Scanner (1: Onboard W25Q128 SPI Flash + 0: SD Card)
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

static uint8_t rom_path_already_added(const char *full_path)
{
    uint16_t i;
    for (i = 0; i < s_rom_count; i++)
    {
        if (strcmp(s_rom_list[i].full_path, full_path) == 0)
        {
            return 1U;
        }
    }
    return 0U;
}

static void refresh_flash_free_space(void)
{
    uint32_t tot = 0, fre = 0;
    if (g_norflash_type != 0x0000U && g_norflash_type != 0xFFFFU)
    {
        if (f_mount(fs[1], "1:", 1) == FR_OK && exfuns_get_free((uint8_t *)"1:", &tot, &fre) == 0)
        {
            g_nes_flash_mounted = 1;
            g_nes_flash_free_kb = fre;
            return;
        }
    }
    g_nes_flash_mounted = 0;
    g_nes_flash_free_kb = 0;
}

/**
 * @brief   Recursively scan any directory on 0: (SD) or 1: (SPI Flash) up to MAX_SCAN_DEPTH
 *          Heap-allocates DIR/FILINFO in SRAMIN so MSP stack usage stays tiny!
 */
static void scan_dir_tree(const char *dir_path, uint8_t is_flash, uint8_t depth)
{
    DIR     *dir_obj;
    FILINFO *finfo;
    char    *child_path;

    if (s_rom_count >= MAX_ROM_ENTRIES || depth > MAX_SCAN_DEPTH)
    {
        return;
    }

    dir_obj    = (DIR *)    mymalloc(SRAMIN, sizeof(DIR));
    finfo      = (FILINFO *)mymalloc(SRAMIN, sizeof(FILINFO));
    child_path = (char *)   mymalloc(SRAMIN, MAX_PATH_LEN);
    if (!dir_obj || !finfo || !child_path)
    {
        myfree(SRAMIN, dir_obj);
        myfree(SRAMIN, finfo);
        myfree(SRAMIN, child_path);
        return;
    }

    if (f_opendir(dir_obj, dir_path) == FR_OK)
    {
        /* First pass: collect .nes files in this directory */
        while (s_rom_count < MAX_ROM_ENTRIES)
        {
            size_t dlen;
            if (f_readdir(dir_obj, finfo) != FR_OK || finfo->fname[0] == 0)
            {
                break;
            }
            if (finfo->fname[0] == '.')
            {
                continue;
            }

            dlen = strlen(dir_path);
            if (dir_path[dlen - 1] == '/' || dir_path[dlen - 1] == ':')
            {
                snprintf(child_path, MAX_PATH_LEN, "%s%s", dir_path, finfo->fname);
            }
            else
            {
                snprintf(child_path, MAX_PATH_LEN, "%s/%s", dir_path, finfo->fname);
            }

            if (finfo->fattrib & AM_DIR)
            {
                /* Skip Windows system recycle/volume metadata folders */
                if ((finfo->fattrib & (AM_HID | AM_SYS)) == 0 &&
                    strcmp(finfo->fname, "System Volume Information") != 0 &&
                    depth < MAX_SCAN_DEPTH)
                {
                    scan_dir_tree(child_path, is_flash, (uint8_t)(depth + 1U));
                }
            }
            else if (is_nes_extension(finfo->fname) && !rom_path_already_added(child_path))
            {
                nes_rom_item_t *item = &s_rom_list[s_rom_count];
                strncpy(item->full_path, child_path, MAX_PATH_LEN - 1);
                item->full_path[MAX_PATH_LEN - 1] = '\0';

                strncpy(item->disp_name, finfo->fname, MAX_NAME_LEN - 1);
                item->disp_name[MAX_NAME_LEN - 1] = '\0';

                item->size_kb  = (uint32_t)((finfo->fsize + 1023U) / 1024U);
                item->is_flash = is_flash;
                s_rom_count++;
                if (is_flash) s_flash_rom_cnt++;
                else          s_sd_rom_cnt++;
            }
        }
        f_closedir(dir_obj);
    }

    myfree(SRAMIN, child_path);
    myfree(SRAMIN, finfo);
    myfree(SRAMIN, dir_obj);
}

static void nes_scan_all_roms(void)
{
    s_rom_count         = 0;
    s_flash_rom_cnt     = 0;
    s_sd_rom_cnt        = 0;
    s_sel_idx           = 0;
    s_top_idx           = 0;
    s_del_confirm_armed = 0;

    /* 1. Refresh Onboard W25Q128 SPI Flash (1:) & scan all directories */
    refresh_flash_free_space();
    if (g_nes_flash_mounted && s_drive_filter != DRIVE_FILTER_SD)
    {
        /* Prioritize 1:/NES first, then full 1:/ directory tree */
        scan_dir_tree("1:/NES", 1U, 1U);
        scan_dir_tree("1:/",    1U, 0U);
    }

    /* 2. Remount TF/SD Card (0:) for hot-plug & scan all directories */
    if (sd_init() == 0 && f_mount(fs[0], "0:", 1) == FR_OK)
    {
        g_nes_sd_mounted = 1;
        if (s_drive_filter != DRIVE_FILTER_FLASH)
        {
            scan_dir_tree("0:/NES",  0U, 1U);
            scan_dir_tree("0:/GAME", 0U, 1U);
            scan_dir_tree("0:/",     0U, 0U);
        }
    }
    else
    {
        g_nes_sd_mounted = 0;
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
    if (lcddev.width >= 700)        /* 800x480 4.3" NT35510 / 7" SSD1963 Capacitive Landscape */
    {
        ly->hdr_h     = 38;
        ly->sta_h     = 28;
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
        ly->hdr_h     = 30;
        ly->sta_h     = 20;
        ly->ftr_h     = 40;
        ly->row_h     = 24;
        ly->fsize     = 12;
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
    char buf[120];
    const char *flt_str;
    const char *usb_str;

    lcd_fill(0, ly->hdr_h, lcddev.width - 1, ly->hdr_h + ly->sta_h - 1, COL_STATUS_BG);

    if (g_nes_font_avail)
    {
        if (s_drive_filter == DRIVE_FILTER_FLASH)   flt_str = "[\xBD\xF6" "Flash]";
        else if (s_drive_filter == DRIVE_FILTER_SD) flt_str = "[\xBD\xF6" "SD\xBF\xA8]";
        else                                        flt_str = "[\xC8\xAB\xB2\xBF]";

        if (usbx.hdevclass == 4)      usb_str = "USB:\xCA\xD6\xB1\xFA";
        else if (usbx.hdevclass == 3) usb_str = "USB:\xBC\xFC\xC5\xCC";
        else                          usb_str = "\xB4\xA5\xC6\xC1";
    }
    else
    {
        if (s_drive_filter == DRIVE_FILTER_FLASH)   flt_str = "[FLASH]";
        else if (s_drive_filter == DRIVE_FILTER_SD) flt_str = "[SD]";
        else                                        flt_str = "[ALL]";

        if (usbx.hdevclass == 4)      usb_str = "USB:PAD";
        else if (usbx.hdevclass == 3) usb_str = "USB:KBD";
        else                          usb_str = "TOUCH";
    }

    if (lcddev.width >= 700)
    {
        char fls_info[24];
        if (g_nes_flash_mounted)
        {
            snprintf(fls_info, sizeof(fls_info), "FLS:%luKB", (unsigned long)g_nes_flash_free_kb);
        }
        else
        {
            snprintf(fls_info, sizeof(fls_info), "FLS:--");
        }
        snprintf(buf, sizeof(buf), "%s  SD:%s  %s  %s  VOL:%u/30  ROM:%u (%04X/GT%s)",
                 flt_str,
                 g_nes_sd_mounted ? "OK" : "--",
                 fls_info,
                 usb_str,
                 (unsigned)es8388set.mvol,
                 (unsigned)s_rom_count,
                 (unsigned)lcddev.id,
                 ((tp_dev.touchtype & 0x80U) && tp_dev.scan == gt9xxx_scan) ? g_gt9xxx_pid : "TP");
    }
    else
    {
        snprintf(buf, sizeof(buf), "%s SD:%s FLS:%s VOL:%u ROM:%u",
                 flt_str,
                 g_nes_sd_mounted ? "OK" : "--",
                 g_nes_flash_mounted ? "OK" : "--",
                 (unsigned)es8388set.mvol,
                 (unsigned)s_rom_count);
    }

    ui_draw_text(6, ly->hdr_h + (ly->sta_h - (ly->fsize == 12 ? 12 : 16)) / 2,
                 lcddev.width - 12, (ly->fsize == 12 ? 12 : 16), buf, COL_TEXT_GOLD);
}

static void ui_draw_footer_buttons(const ui_layout_t *ly)
{
    const char *fls_btn_en;
    const char *fls_btn_zh;
    uint16_t    fls_btn_bg = COL_BTN_FLASH;

    /* Button #3 adapts dynamically to selected ROM's drive (SD -> Copy to Flash; Flash -> Delete from Flash) */
    if (s_rom_count > 0 && s_rom_list[s_sel_idx].is_flash)
    {
        if (s_del_confirm_armed)
        {
            fls_btn_en = "SURE?";
            fls_btn_zh = "\xC8\xB7\xC8\xCF\xC9\xBE?";
            fls_btn_bg = RED;
        }
        else
        {
            fls_btn_en = "DEL-FLS";
            fls_btn_zh = "\xC9\xBE" "FLS";
            fls_btn_bg = COL_BTN_DEL_WARN;
        }
    }
    else
    {
        fls_btn_en = "TO-FLS";
        fls_btn_zh = "\xBF\xBD\xC8\xEB" "FLS";
        fls_btn_bg = COL_BTN_FLASH;
    }

    {
        const char *labels_en[7] = { "PREV", "NEXT", "VOL", fls_btn_en, "SCAN", "DEMO", "PLAY" };
        /* GBK: 上页, 下页, 音量, 拷入FLS/删FLS, 刷新, 自检, 开始 */
        const char *labels_zh[7] = {
            "\xC9\xCF\xD2\xB3", "\xCF\xC2\xD2\xB3", "\xD2\xF4\xC1\xBF",
            fls_btn_zh, "\xCB\xA2\xD0\xC2", "\xD7\xD4\xBC\xEC", "\xBF\xAA\xCA\xBC"
        };
        uint16_t y0    = (uint16_t)(lcddev.height - ly->ftr_h);
        uint16_t btn_w = (uint16_t)(lcddev.width / 7U);
        uint8_t  i;

        lcd_fill(0, y0, lcddev.width - 1, lcddev.height - 1, COL_STATUS_BG);

        for (i = 0; i < 7; i++)
        {
            uint16_t bx0 = (uint16_t)(i * btn_w + 2U);
            uint16_t bx1 = (uint16_t)((i == 6) ? (lcddev.width - 3U) : ((i + 1U) * btn_w - 3U));
            uint16_t bg  = (i == 6) ? COL_BTN_START : ((i == 3) ? fls_btn_bg : COL_BTN_BG);
            const char *cap = g_nes_font_avail ? labels_zh[i] : labels_en[i];
            uint16_t tw  = (uint16_t)(strlen(cap) * (ly->fsize / 2U));
            uint16_t tx  = (uint16_t)(bx0 + ((bx1 - bx0 + 1U > tw) ? ((bx1 - bx0 + 1U - tw) / 2U) : 2U));
            uint16_t ty  = (uint16_t)(y0 + (ly->ftr_h - ly->fsize) / 2U);

            lcd_fill(bx0, (uint16_t)(y0 + 4U), bx1, (uint16_t)(lcddev.height - 5U), bg);
            lcd_draw_rectangle(bx0, (uint16_t)(y0 + 4U), bx1, (uint16_t)(lcddev.height - 5U), COL_BTN_BORDER);
            ui_draw_text(tx, ty, (uint16_t)(bx1 - bx0), ly->fsize, cap, COL_TEXT_MAIN);
        }
    }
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
            /* GBK: 未找到 .nes 游戏文件! 支持TF卡(0:)与板载Flash(1:)任意目录 */
            ui_draw_text(12, ly->list_y + 24, lcddev.width - 24, ly->fsize,
                         "\xCE\xB4\xD5\xD2\xB5\xBD .nes \xD3\xCE\xCF\xB7\xCE\xC4\xBC\xFE!", COL_TEXT_GOLD);
            ui_draw_text(12, ly->list_y + 24 + ly->row_h, lcddev.width - 24, ly->fsize,
                         "\xD6\xA7\xB3\xD6" "TF\xBF\xA8(0:)\xD3\xEB\xB0\xE5\xD4\xD8" "Flash(1:)\xC8\xCE\xD2\xE2\xC4\xBF\xC2\xBC", COL_TEXT_MAIN);
            ui_draw_text(12, ly->list_y + 24 + ly->row_h * 2, lcddev.width - 24, ly->fsize,
                         "\xB5\xE3\xBB\xF7\xB6\xA5\xB2\xBF\xD7\xB4\xCC\xAC\xC0\xB8\xBF\xC9\xC7\xD0\xBB\xBB [\xC8\xAB\xB2\xBF/Flash/SD] \xBB\xF2\xB5\xE3 [\xD7\xD4\xBC\xEC]", COL_TEXT_OK);
        }
        else
        {
            lcd_show_string(12, ly->list_y + 24, lcddev.width - 24, ly->fsize, ly->fsize,
                            "No .nes files found on SD (0:) or SPI Flash (1:)!", COL_TEXT_GOLD);
            lcd_show_string(12, ly->list_y + 24 + ly->row_h, lcddev.width - 24, ly->fsize, ly->fsize,
                            "Supports any folder on 0: (SD) and 1: (W25Q128 Flash).", COL_TEXT_MAIN);
            lcd_show_string(12, ly->list_y + 24 + ly->row_h * 2, lcddev.width - 24, ly->fsize, ly->fsize,
                            "Tap Status Bar to switch filter, or [DEMO] for self-test!", COL_TEXT_OK);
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
            const char *tag_str = s_rom_list[idx].is_flash ? "[FLS]" : "[SD] ";
            uint16_t    tag_col = s_rom_list[idx].is_flash ? COL_TEXT_CYAN : COL_TEXT_OK;
            uint16_t    cw      = (uint16_t)(ly->fsize / 2U);
            uint16_t    tag_x   = (uint16_t)(6U + 4U * cw);
            uint16_t    name_x  = (uint16_t)(tag_x + 6U * cw);
            uint16_t    sz_w    = (uint16_t)(6U * cw + 8U);
            char        num_str[12];
            char        sz_str[16];

            lcd_fill(0, y0, lcddev.width - 1, y1, bg);
            snprintf(num_str, sizeof(num_str), "%02d.", idx + 1);
            lcd_show_string(6, ty, (uint16_t)(4U * cw), ly->fsize, ly->fsize, num_str,
                            (idx == s_sel_idx) ? COL_TEXT_GOLD : COL_TEXT_DIM);

            lcd_show_string(tag_x, ty, (uint16_t)(5U * cw), ly->fsize, ly->fsize, (char *)tag_str, tag_col);

            ui_draw_text(name_x, ty, (uint16_t)(lcddev.width - name_x - sz_w - 4U), ly->fsize,
                         s_rom_list[idx].disp_name, fg);

            snprintf(sz_str, sizeof(sz_str), "%4uKB", (unsigned)s_rom_list[idx].size_kb);
            lcd_show_string((uint16_t)(lcddev.width - sz_w), ty, sz_w, ly->fsize, ly->fsize, sz_str, COL_TEXT_DIM);
        }
        else
        {
            lcd_fill(0, y0, lcddev.width - 1, y1, COL_BG);
        }
    }

    if (ly->list_y + ly->rows_per_page * ly->row_h <= list_bottom)
    {
        lcd_fill(0, (uint16_t)(ly->list_y + ly->rows_per_page * ly->row_h), lcddev.width - 1, list_bottom, COL_BG);
    }
}

static void ui_draw_full_screen(const ui_layout_t *ly)
{
    const char *title = "STM32F407 FC/NES CONSOLE (SD + SPI FLASH)";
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
    uint16_t bw = (lcddev.width >= 480) ? 320 : ((lcddev.width >= 320) ? 240 : 210);
    uint16_t bh = 74;
    uint16_t bx = (uint16_t)((lcddev.width - bw) / 2U);
    uint16_t by = (uint16_t)((lcddev.height - bh) / 2U);

    lcd_fill(bx, by, (uint16_t)(bx + bw - 1U), (uint16_t)(by + bh - 1U), COL_STATUS_BG);
    lcd_draw_rectangle(bx, by, (uint16_t)(bx + bw - 1U), (uint16_t)(by + bh - 1U), border_col);
    ui_draw_text((uint16_t)(bx + 12U), (uint16_t)(by + (bh - ly->fsize) / 2U),
                 (uint16_t)(bw - 24U), ly->fsize,
                 g_nes_font_avail ? msg_zh_gbk : msg_en, COL_TEXT_GOLD);
}

/* =========================================================================================
 * One-Click SD (0:) -> Onboard W25Q128 SPI Flash (1:/NES/) ROM Installer & Flash Deleter
 * ========================================================================================= */
static void ui_handle_flash_transfer(const ui_layout_t *ly)
{
    FIL     *fsrc = NULL;
    FIL     *fdst = NULL;
    uint8_t *buf  = NULL;
    char     dst_path[MAX_PATH_LEN];
    char     prog_zh[64];
    char     prog_en[64];
    uint32_t copied = 0;
    uint32_t total  = 0;
    uint8_t  last_pct = 255U;
    UINT     br = 0, bw = 0;
    uint8_t  ok = 0;

    if (s_rom_count == 0)
    {
        return;
    }

    refresh_flash_free_space();
    if (!g_nes_flash_mounted)
    {
        ui_show_popup(ly, "SPI Flash\xCE\xB4\xB9\xD2\xD4\xD8!", "SPI Flash Not Mounted!", RED);
        delay_ms(1000);
        ui_draw_full_screen(ly);
        return;
    }

    /* Case A: Selected ROM is already on 1: SPI Flash -> Two-tap confirmed delete */
    if (s_rom_list[s_sel_idx].is_flash)
    {
        if (!s_del_confirm_armed)
        {
            s_del_confirm_armed = 1;
            ui_draw_footer_buttons(ly);
            return;
        }
        s_del_confirm_armed = 0;
        f_unlink(s_rom_list[s_sel_idx].full_path);
        nes_scan_all_roms();
        ui_show_popup(ly, "\xD2\xD1\xB4\xD3SPI Flash\xC9\xBE\xB3\xFD!", "Deleted from SPI Flash!", COL_TEXT_CYAN);
        delay_ms(700);
        ui_draw_full_screen(ly);
        return;
    }

    /* Case B: Selected ROM is on 0: SD Card -> Copy to 1:/NES/<filename> */
    if (g_nes_flash_free_kb < s_rom_list[s_sel_idx].size_kb + 16U)
    {
        ui_show_popup(ly, "Flash\xBF\xD5\xBC\xE4\xB2\xBB\xD7\xE3!", "Not Enough SPI Flash Space!", RED);
        delay_ms(1100);
        ui_draw_full_screen(ly);
        return;
    }

    f_mkdir("1:/NES");
    snprintf(dst_path, sizeof(dst_path), "1:/NES/%s", s_rom_list[s_sel_idx].disp_name);

    fsrc = (FIL *)    mymalloc(SRAMIN, sizeof(FIL));
    fdst = (FIL *)    mymalloc(SRAMIN, sizeof(FIL));
    buf  = (uint8_t *)mymalloc(SRAMEX, 4096U);

    if (fsrc && fdst && buf && f_open(fsrc, s_rom_list[s_sel_idx].full_path, FA_READ) == FR_OK)
    {
        total = fsrc->obj.objsize;
        if (f_open(fdst, dst_path, FA_WRITE | FA_CREATE_ALWAYS) == FR_OK)
        {
            ok = 1;
            while (copied < total)
            {
                uint8_t pct = (total > 0) ? (uint8_t)((copied * 100UL) / total) : 100U;
                if (pct != last_pct && (pct % 10U == 0U || copied == 0U))
                {
                    last_pct = pct;
                    snprintf(prog_zh, sizeof(prog_zh), "\xD5\xFD\xD4\xDA\xBF\xBD\xC8\xEBSPI Flash... %u%%", (unsigned)pct);
                    snprintf(prog_en, sizeof(prog_en), "Copying to SPI Flash... %u%%", (unsigned)pct);
                    ui_show_popup(ly, prog_zh, prog_en, COL_TEXT_CYAN);
                }

                if (f_read(fsrc, buf, 4096U, &br) != FR_OK || br == 0U)
                {
                    ok = 0;
                    break;
                }
                if (f_write(fdst, buf, br, &bw) != FR_OK || bw != br)
                {
                    ok = 0;
                    break;
                }
                copied += bw;
            }
            f_close(fdst);
            if (!ok)
            {
                f_unlink(dst_path);
            }
        }
        f_close(fsrc);
    }

    myfree(SRAMEX, buf);
    myfree(SRAMIN, fdst);
    myfree(SRAMIN, fsrc);

    nes_scan_all_roms();
    if (ok)
    {
        /* Highlight the newly copied SPI Flash ROM entry */
        uint16_t i;
        for (i = 0; i < s_rom_count; i++)
        {
            if (strcmp(s_rom_list[i].full_path, dst_path) == 0)
            {
                s_sel_idx = (int16_t)i;
                break;
            }
        }
        ui_show_popup(ly, "\xD2\xD1\xB4\xE6\xC8\xEB 1:/NES !", "Saved to 1:/NES on SPI Flash!", COL_TEXT_OK);
    }
    else
    {
        ui_show_popup(ly, "\xBF\xBD\xB1\xB4\xCA\xA7\xB0\xDC!", "Copy to SPI Flash Failed!", RED);
    }
    delay_ms(900);
    ui_draw_full_screen(ly);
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

static void ui_select_rom_index(const ui_layout_t *ly, int16_t new_idx)
{
    s_del_confirm_armed = 0;
    s_sel_idx = new_idx;
    ui_draw_rom_list(ly);
    ui_draw_footer_buttons(ly);
}

static void ui_launch_selected_rom(const ui_layout_t *ly)
{
    nes_err_t err;

    s_del_confirm_armed = 0;
    ui_wait_touch_release();

    if (s_rom_count == 0)
    {
        nes_run_builtin_self_test_rom();
        ui_wait_touch_release();
        ui_draw_full_screen(ly);
        return;
    }

    if (s_rom_list[s_sel_idx].is_flash)
    {
        ui_show_popup(ly, "\xD5\xFD\xD4\xDA\xB4\xD3SPI Flash\xBC\xD3\xD4\xD8...", "Loading from SPI Flash (1:)...", COL_TEXT_CYAN);
    }
    else
    {
        ui_show_popup(ly, "\xD5\xFD\xD4\xDA\xB4\xD3SD\xBF\xA8\xBC\xD3\xD4\xD8...", "Loading from SD Card (0:)...", COL_TEXT_OK);
    }

    err = nes_emu_run_file(s_rom_list[s_sel_idx].full_path);
    if (err != NES_OK)
    {
        if (err == NES_ERR_NOMEM)
        {
            ui_show_popup(ly, "\xC4\xDA\xB4\xE6\xB2\xBB\xD7\xE3!", "Out of Memory!", RED);
        }
        else if (err == NES_ERR_UNSUP_MAP)
        {
            ui_show_popup(ly, "\xD4\xDD\xB2\xBB\xD6\xA7\xB3\xD6\xB8\xC3 Mapper!", "Unsupported Mapper!", RED);
        }
        else
        {
            ui_show_popup(ly, "\xCE\xC4\xBC\xFE\xB6\xC1\xC8\xA1\xBB\xF2\xB8\xF1\xCA\xBD\xB4\xED\xCE\xF3!", "ROM File Read Error!", RED);
        }
        delay_ms(1200);
    }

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
            ui_select_rom_index(&ly, (s_sel_idx > 0) ? (int16_t)(s_sel_idx - 1) : (int16_t)(s_rom_count - 1));
        }
        else if ((key == KEY1_PRES || (new_pad & NES_PAD_DOWN)) && s_rom_count > 0)
        {
            ui_select_rom_index(&ly, (s_sel_idx + 1 < (int16_t)s_rom_count) ? (int16_t)(s_sel_idx + 1) : 0);
        }
        else if ((new_pad & NES_PAD_LEFT) && s_rom_count > 0)
        {
            int16_t ni = (int16_t)(s_sel_idx - (int16_t)ly.rows_per_page);
            ui_select_rom_index(&ly, (ni < 0) ? 0 : ni);
        }
        else if ((new_pad & NES_PAD_RIGHT) && s_rom_count > 0)
        {
            int16_t ni = (int16_t)(s_sel_idx + (int16_t)ly.rows_per_page);
            ui_select_rom_index(&ly, (ni >= (int16_t)s_rom_count) ? (int16_t)(s_rom_count - 1) : ni);
        }
        else if (new_pad & NES_PAD_SELECT)
        {
            /* Gamepad/Keyboard SELECT cycles storage filter: ALL -> SPI FLASH (1:) -> SD (0:) */
            s_drive_filter = (uint8_t)((s_drive_filter + 1U) % 3U);
            nes_scan_all_roms();
            ui_draw_full_screen(&ly);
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
                    /* Footer 7-button toolbar: PREV | NEXT | VOL | TO-FLS/DEL | SCAN | DEMO | PLAY */
                    uint8_t btn_idx = (uint8_t)((tx * 7U) / lcddev.width);
                    if (btn_idx != 3U && s_del_confirm_armed)
                    {
                        s_del_confirm_armed = 0;
                        ui_draw_footer_buttons(&ly);
                    }

                    if (btn_idx == 0 && s_rom_count > 0)        /* PREV PAGE */
                    {
                        int16_t ni = (int16_t)(s_sel_idx - (int16_t)ly.rows_per_page);
                        ui_select_rom_index(&ly, (ni < 0) ? 0 : ni);
                    }
                    else if (btn_idx == 1 && s_rom_count > 0)   /* NEXT PAGE */
                    {
                        int16_t ni = (int16_t)(s_sel_idx + (int16_t)ly.rows_per_page);
                        ui_select_rom_index(&ly, (ni >= (int16_t)s_rom_count) ? (int16_t)(s_rom_count - 1) : ni);
                    }
                    else if (btn_idx == 2)                      /* VOLUME */
                    {
                        ui_cycle_volume(&ly);
                    }
                    else if (btn_idx == 3)                      /* COPY SD -> SPI FLASH / DELETE FROM FLASH */
                    {
                        ui_handle_flash_transfer(&ly);
                    }
                    else if (btn_idx == 4)                      /* RESCAN SD + SPI FLASH */
                    {
                        nes_scan_all_roms();
                        ui_draw_full_screen(&ly);
                    }
                    else if (btn_idx == 5)                      /* BUILT-IN DEMO */
                    {
                        ui_wait_touch_release();
                        nes_run_builtin_self_test_rom();
                        ui_wait_touch_release();
                        ui_draw_full_screen(&ly);
                        last_usb_class = usbx.hdevclass;
                    }
                    else if (btn_idx == 6)                      /* PLAY */
                    {
                        ui_launch_selected_rom(&ly);
                        last_usb_class = usbx.hdevclass;
                    }
                }
                else if (ty >= ly.hdr_h && ty < ly.list_y)
                {
                    /* Tap on Status Strip -> Cycle drive filter: ALL -> SPI FLASH (1:) -> SD (0:) */
                    s_drive_filter = (uint8_t)((s_drive_filter + 1U) % 3U);
                    nes_scan_all_roms();
                    ui_draw_full_screen(&ly);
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
                            ui_select_rom_index(&ly, tapped);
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
