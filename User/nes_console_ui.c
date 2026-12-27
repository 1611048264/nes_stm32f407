/**
 * @file    nes_console_ui.c
 * @brief   Standalone FC/NES Game Console Launcher UI & Interactive SD/Flash File Browser Dialog
 * @details Supports:
 *          - Interactive Modal File Browser Dialog ([浏览 / BROWSE]) to navigate arbitrary
 *            folder hierarchies on 0: (TF/SD Card) and 1: (Onboard W25Q128 SPI Flash), open/play
 *            any .nes file, or copy any SD .nes file into 1:/NES/
 *          - Automatic Dual-Drive recursive .nes catalog (1: SPI Flash + 0: SD Card) with
 *            [FLS] / [SD] badges and Tap-on-Status-Bar drive filter
 *          - Transparent-overlay button typography matching every button background cleanly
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
#include "./BSP/TPAD/tpad.h"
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
#define COL_DLG_HDR_BG      0x1993U     /* File dialog royal blue header */
#define COL_STATUS_BG       0x18E3U     /* Dark slate status strip       */
#define COL_ROW_EVEN        0x10A2U     /* Even list row                 */
#define COL_ROW_ODD         0x0861U     /* Odd list row                  */
#define COL_ROW_SEL         0x0318U     /* Highlighted selection blue    */
#define COL_BTN_BG          0x2124U     /* Bottom button background      */
#define COL_BTN_BROWSE      0x2A69U     /* File browser teal-blue button */
#define COL_BTN_FLASH       0x1A68U     /* Copy-to-Flash steel blue      */
#define COL_BTN_DEL_WARN    0x9100U     /* Delete confirm warning amber  */
#define COL_BTN_CLOSE       0x9002U     /* Dialog close crimson button   */
#define COL_BTN_START       0x04A0U     /* Start button emerald green    */
#define COL_BTN_BORDER      0x5ACBU     /* Button border steel gray      */
#define COL_TEXT_MAIN       0xFFFFU     /* Crisp white                   */
#define COL_TEXT_GOLD       0xFFE0U     /* Famicom gold                  */
#define COL_TEXT_ORANGE     0xFD20U     /* Folder badge warm orange      */
#define COL_TEXT_DIM        0xAD55U     /* Muted silver                  */
#define COL_TEXT_OK         0x07E0U     /* Bright green (SD / NES badge) */
#define COL_TEXT_CYAN       0x07FFU     /* Bright cyan (SPI Flash badge) */

/* =========================================================================================
 * ROM Catalog Data Structures (Allocated in SRAMIN so SRAMEX stays 100% contiguous for ROMs)
 * ========================================================================================= */
#define MAX_ROM_ENTRIES     128
#define MAX_PATH_LEN        128
#define MAX_NAME_LEN        56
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
 * Helper: Transparent-Background Dual-Mode Text Renderer (GBK Chinese or ASCII Fallback)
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

static void ui_show_popup(const ui_layout_t *ly, const char *msg_zh_gbk, const char *msg_en, uint16_t border_col)
{
    uint16_t bw = (lcddev.width >= 480) ? 340 : ((lcddev.width >= 320) ? 240 : 210);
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
        0x78, 0xD8, 0xA2, 0xFF, 0x9A,
        0xA9, 0x00, 0x8D, 0x00, 0x20, 0x8D, 0x01, 0x20,
        0xA9, 0x3F, 0x8D, 0x06, 0x20, 0xA9, 0x00, 0x8D, 0x06, 0x20,
        0xA9, 0x0F, 0x8D, 0x07, 0x20, 0xA9, 0x11, 0x8D, 0x07, 0x20,
        0xA9, 0x21, 0x8D, 0x07, 0x20, 0xA9, 0x30, 0x8D, 0x07, 0x20,
        0xA9, 0x3F, 0x8D, 0x06, 0x20, 0xA9, 0x10, 0x8D, 0x06, 0x20,
        0xA9, 0x0F, 0x8D, 0x07, 0x20, 0xA9, 0x16, 0x8D, 0x07, 0x20,
        0xA9, 0x28, 0x8D, 0x07, 0x20, 0xA9, 0x30, 0x8D, 0x07, 0x20,
        0xA9, 0x20, 0x8D, 0x06, 0x20, 0xA9, 0x40, 0x8D, 0x06, 0x20,
        0xA2, 0x40, 0xA9, 0x01, 0x8D, 0x07, 0x20, 0xCA, 0xD0, 0xF8,
        0xA9, 0x23, 0x8D, 0x06, 0x20, 0xA9, 0x20, 0x8D, 0x06, 0x20,
        0xA2, 0x40, 0xA9, 0x01, 0x8D, 0x07, 0x20, 0xCA, 0xD0, 0xF8,
        0xA9, 0x74, 0x85, 0x00, 0x8D, 0x00, 0x02,
        0xA9, 0x02, 0x8D, 0x01, 0x02,
        0xA9, 0x00, 0x8D, 0x02, 0x02,
        0xA9, 0x7C, 0x85, 0x01, 0x8D, 0x03, 0x02,
        0xA9, 0x03, 0x8D, 0x15, 0x40,
        0xA9, 0x8A, 0x8D, 0x00, 0x40,
        0xA9, 0xD5, 0x8D, 0x02, 0x40,
        0xA9, 0x20, 0x8D, 0x03, 0x40,
        0xA9, 0x00, 0x8D, 0x05, 0x20, 0x8D, 0x05, 0x20,
        0xA9, 0x80, 0x8D, 0x00, 0x20,
        0xA9, 0x1E, 0x8D, 0x01, 0x20,
        0xB8, 0x50, 0xFD
    };

    static const uint8_t prg_nmi[] = {
        0x48, 0x8A, 0x48,
        0xA9, 0x02, 0x8D, 0x14, 0x40,
        0xA9, 0x01, 0x8D, 0x16, 0x40,
        0xA9, 0x00, 0x8D, 0x16, 0x40,
        0x85, 0x02, 0xA2, 0x08,
        0xAD, 0x16, 0x40, 0x4A, 0x26, 0x02, 0xCA, 0xD0, 0xF7,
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
    rom[4] = 1; rom[5] = 1; rom[6] = 0;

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
 * Storage Utilities, ROM Runner & SD -> SPI Flash File Copier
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

static void refresh_sd_mount(void)
{
    if (sd_init() == 0 && f_mount(fs[0], "0:", 1) == FR_OK)
    {
        g_nes_sd_mounted = 1;
    }
    else
    {
        g_nes_sd_mounted = 0;
    }
}

static void ui_run_rom_by_path(const ui_layout_t *ly, const char *full_path)
{
    nes_err_t err;
    uint8_t is_fls = (full_path[0] == '1') ? 1U : 0U;

    ui_wait_touch_release();
    if (is_fls)
    {
        ui_show_popup(ly, "\xD5\xFD\xD4\xDA\xB4\xD3SPI Flash\xBC\xD3\xD4\xD8...", "Loading from SPI Flash (1:)...", COL_TEXT_CYAN);
    }
    else
    {
        ui_show_popup(ly, "\xD5\xFD\xD4\xDA\xB4\xD3SD\xBF\xA8\xBC\xD3\xD4\xD8...", "Loading from SD Card (0:)...", COL_TEXT_OK);
    }

    err = nes_emu_run_file(full_path);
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
}

/**
 * @brief   Copy any .nes file from SD Card (0:) into Onboard SPI Flash (1:/NES/<fname>)
 * @retval  1 on success, 0 on failure
 */
static uint8_t ui_copy_file_to_spiflash(const ui_layout_t *ly, const char *src_path, const char *fname,
                                        uint32_t size_kb, char *out_dst_path)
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

    refresh_flash_free_space();
    if (!g_nes_flash_mounted)
    {
        ui_show_popup(ly, "SPI Flash\xCE\xB4\xB9\xD2\xD4\xD8!", "SPI Flash Not Mounted!", RED);
        delay_ms(1000);
        return 0;
    }

    if (g_nes_flash_free_kb < size_kb + 16U)
    {
        ui_show_popup(ly, "Flash\xBF\xD5\xBC\xE4\xB2\xBB\xD7\xE3!", "Not Enough SPI Flash Space!", RED);
        delay_ms(1100);
        return 0;
    }

    f_mkdir("1:/NES");
    snprintf(dst_path, sizeof(dst_path), "1:/NES/%s", fname);
    if (out_dst_path != NULL)
    {
        strncpy(out_dst_path, dst_path, MAX_PATH_LEN - 1);
        out_dst_path[MAX_PATH_LEN - 1] = '\0';
    }

    fsrc = (FIL *)    mymalloc(SRAMIN, sizeof(FIL));
    fdst = (FIL *)    mymalloc(SRAMIN, sizeof(FIL));
    buf  = (uint8_t *)mymalloc(SRAMEX, 4096U);

    if (fsrc && fdst && buf && f_open(fsrc, src_path, FA_READ) == FR_OK)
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

                if (f_read(fsrc, buf, 4096U, &br) != FR_OK || br == 0U) { ok = 0; break; }
                if (f_write(fdst, buf, br, &bw) != FR_OK || bw != br)   { ok = 0; break; }
                copied += bw;
            }
            f_close(fdst);
            if (!ok) f_unlink(dst_path);
        }
        f_close(fsrc);
    }

    myfree(SRAMEX, buf);
    myfree(SRAMIN, fdst);
    myfree(SRAMIN, fsrc);
    refresh_flash_free_space();

    if (ok)
    {
        ui_show_popup(ly, "\xD2\xD1\xB4\xE6\xC8\xEB 1:/NES !", "Saved to 1:/NES on SPI Flash!", COL_TEXT_OK);
    }
    else
    {
        ui_show_popup(ly, "\xBF\xBD\xB1\xB4\xCA\xA7\xB0\xDC!", "Copy to SPI Flash Failed!", RED);
    }
    delay_ms(900);
    return ok;
}

/* =========================================================================================
 * Dual-Drive Recursive .nes File Scanner (1: Onboard W25Q128 SPI Flash + 0: SD Card)
 * ========================================================================================= */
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

    refresh_flash_free_space();
    if (g_nes_flash_mounted && s_drive_filter != DRIVE_FILTER_SD)
    {
        scan_dir_tree("1:/NES", 1U, 1U);
        scan_dir_tree("1:/",    1U, 0U);
    }

    refresh_sd_mount();
    if (g_nes_sd_mounted && s_drive_filter != DRIVE_FILTER_FLASH)
    {
        scan_dir_tree("0:/NES",  0U, 1U);
        scan_dir_tree("0:/GAME", 0U, 1U);
        scan_dir_tree("0:/",     0U, 0U);
    }
}

/* =========================================================================================
 * Interactive Folder-by-Folder File Browser Dialog (SD Card 0: & Onboard SPI Flash 1:)
 * ========================================================================================= */
#define MAX_DLG_ENTRIES     128
#define DLG_ITEM_PARENT     0U  /* .. [Parent Directory] */
#define DLG_ITEM_SWITCH_DRV 1U  /* Switch between 0:/ (SD) and 1:/ (SPI Flash) */
#define DLG_ITEM_DIR        2U  /* Subfolder */
#define DLG_ITEM_NES        3U  /* .nes Game File */

typedef struct
{
    char     name[MAX_NAME_LEN];
    uint32_t size_kb;
    uint8_t  type;
} dlg_entry_t;

typedef struct
{
    uint16_t x0, y0, x1, y1;
    uint16_t hdr_h;
    uint16_t path_h;
    uint16_t ftr_h;
    uint16_t row_h;
    uint16_t list_y;
    uint16_t rows_vis;
    uint16_t close_x0;
    uint8_t  fsize;
} dlg_geom_t;

static uint8_t dlg_is_root_path(const char *path)
{
    size_t len = strlen(path);
    return (len <= 3U) ? 1U : 0U; /* "0:/" or "1:/" */
}

static void dlg_step_parent_dir(char *path)
{
    size_t len = strlen(path);
    if (len <= 3U) return;
    if (path[len - 1U] == '/')
    {
        path[len - 1U] = '\0';
        len--;
    }
    while (len > 3U && path[len - 1U] != '/')
    {
        len--;
    }
    if (len <= 3U)
    {
        path[2] = '/';
        path[3] = '\0';
    }
    else
    {
        path[len - 1U] = '\0';
    }
}

static uint16_t dlg_load_dir_entries(const char *cur_dir, dlg_entry_t *entries)
{
    DIR     *dir_obj = (DIR *)    mymalloc(SRAMIN, sizeof(DIR));
    FILINFO *finfo   = (FILINFO *)mymalloc(SRAMIN, sizeof(FILINFO));
    uint16_t cnt     = 0;

    if (!dir_obj || !finfo)
    {
        myfree(SRAMIN, dir_obj);
        myfree(SRAMIN, finfo);
        return 0;
    }

    /* Row 0: Parent directory [..] when inside a subfolder, or quick Drive Switcher at root */
    if (!dlg_is_root_path(cur_dir))
    {
        entries[cnt].type    = DLG_ITEM_PARENT;
        entries[cnt].size_kb = 0;
        strcpy(entries[cnt].name, "..");
        cnt++;
    }
    else
    {
        entries[cnt].type    = DLG_ITEM_SWITCH_DRV;
        entries[cnt].size_kb = 0;
        strcpy(entries[cnt].name, (cur_dir[0] == '0') ? "1:/" : "0:/");
        cnt++;
    }

    if (f_opendir(dir_obj, cur_dir) == FR_OK)
    {
        /* Pass 1: Add all visible subdirectories first */
        while (cnt < MAX_DLG_ENTRIES)
        {
            if (f_readdir(dir_obj, finfo) != FR_OK || finfo->fname[0] == 0) break;
            if (finfo->fname[0] == '.') continue;
            if ((finfo->fattrib & AM_DIR) &&
                (finfo->fattrib & (AM_HID | AM_SYS)) == 0 &&
                strcmp(finfo->fname, "System Volume Information") != 0)
            {
                entries[cnt].type    = DLG_ITEM_DIR;
                entries[cnt].size_kb = 0;
                strncpy(entries[cnt].name, finfo->fname, MAX_NAME_LEN - 1);
                entries[cnt].name[MAX_NAME_LEN - 1] = '\0';
                cnt++;
            }
        }

        /* Pass 2: Rewind directory and add all .nes files */
        f_rewinddir(dir_obj);
        while (cnt < MAX_DLG_ENTRIES)
        {
            if (f_readdir(dir_obj, finfo) != FR_OK || finfo->fname[0] == 0) break;
            if (finfo->fname[0] == '.') continue;
            if ((finfo->fattrib & AM_DIR) == 0 && is_nes_extension(finfo->fname))
            {
                entries[cnt].type    = DLG_ITEM_NES;
                entries[cnt].size_kb = (uint32_t)((finfo->fsize + 1023U) / 1024U);
                strncpy(entries[cnt].name, finfo->fname, MAX_NAME_LEN - 1);
                entries[cnt].name[MAX_NAME_LEN - 1] = '\0';
                cnt++;
            }
        }
        f_closedir(dir_obj);
    }

    myfree(SRAMIN, finfo);
    myfree(SRAMIN, dir_obj);
    return cnt;
}

static void dlg_compute_geom(dlg_geom_t *g)
{
    uint8_t  big = (lcddev.width >= 700U || lcddev.height >= 700U) ? 1U : 0U;
    uint16_t mx  = (lcddev.width >= 700U) ? 16U : ((lcddev.width >= 480U) ? 10U : 4U);
    uint16_t my  = (lcddev.height >= 700U) ? 20U : ((lcddev.height >= 400U) ? 14U : 4U);

    g->x0       = mx;
    g->y0       = my;
    g->x1       = (uint16_t)(lcddev.width - 1U - mx);
    g->y1       = (uint16_t)(lcddev.height - 1U - my);
    g->fsize    = (lcddev.width >= 480U) ? 16U : 12U;
    g->hdr_h    = big ? 38U : 28U;
    g->path_h   = big ? 28U : 20U;
    g->ftr_h    = big ? 50U : 38U;
    g->row_h    = big ? 34U : 24U;
    g->list_y   = (uint16_t)(g->y0 + g->hdr_h + g->path_h);
    g->rows_vis = (uint16_t)((g->y1 - g->list_y - g->ftr_h + 1U) / g->row_h);
    if (g->rows_vis == 0) g->rows_vis = 1;
    g->close_x0 = (uint16_t)(g->x1 - ((lcddev.width >= 480U) ? 74U : 56U));
}

static void dlg_draw_chrome(const dlg_geom_t *g, const char *cur_dir, uint16_t item_cnt)
{
    static const char *const btns_en[6] = { "UP..", "DRV", "PG-", "PG+", "TOFLS", "OPEN" };
    /* GBK: 上级, 切盘, 上页, 下页, 拷FLS, 打开 */
    static const char *const btns_zh[6] = {
        "\xC9\xCF\xBC\xB6", "\xC7\xD0\xC5\xCC", "\xC9\xCF\xD2\xB3",
        "\xCF\xC2\xD2\xB3", "\xBF\xBD" "FLS", "\xB4\xF2\xBF\xAA"
    };
    char path_bar[MAX_PATH_LEN + 24];
    uint16_t dw    = (uint16_t)(g->x1 - g->x0 + 1U);
    uint16_t ftr_y = (uint16_t)(g->y1 - g->ftr_h + 1U);
    uint16_t btn_w = (uint16_t)((dw - 4U) / 6U);
    uint8_t  i;

    /* Outer double border */
    lcd_draw_rectangle(g->x0, g->y0, g->x1, g->y1, COL_TEXT_CYAN);
    lcd_draw_rectangle((uint16_t)(g->x0 + 1U), (uint16_t)(g->y0 + 1U),
                       (uint16_t)(g->x1 - 1U), (uint16_t)(g->y1 - 1U), COL_BTN_BORDER);

    /* Dialog Title Bar + Top-Right [CLOSE] button */
    lcd_fill((uint16_t)(g->x0 + 2U), (uint16_t)(g->y0 + 2U),
             (uint16_t)(g->x1 - 2U), (uint16_t)(g->y0 + g->hdr_h - 1U), COL_DLG_HDR_BG);
    ui_draw_text((uint16_t)(g->x0 + 10U), (uint16_t)(g->y0 + (g->hdr_h - g->fsize) / 2U),
                 (uint16_t)(g->close_x0 - g->x0 - 16U), g->fsize,
                 g_nes_font_avail
                     ? "\xCE\xC4\xBC\xFE\xE4\xAF\xC0\xC0\xB6\xD4\xBB\xB0\xBF\xF2 (SD\xBF\xA8 / \xB0\xE5\xD4\xD8" "Flash)"
                     : "FILE BROWSER (0: SD Card / 1: SPI Flash)",
                 COL_TEXT_MAIN);

    lcd_fill(g->close_x0, (uint16_t)(g->y0 + 5U),
             (uint16_t)(g->x1 - 6U), (uint16_t)(g->y0 + g->hdr_h - 4U), COL_BTN_CLOSE);
    lcd_draw_rectangle(g->close_x0, (uint16_t)(g->y0 + 5U),
                       (uint16_t)(g->x1 - 6U), (uint16_t)(g->y0 + g->hdr_h - 4U), WHITE);
    {
        const char *cls = g_nes_font_avail ? "\xB9\xD8\xB1\xD5" : "CLOSE";
        uint16_t cw = (uint16_t)(strlen(cls) * (g->fsize / 2U));
        uint16_t bw = (uint16_t)(g->x1 - 6U - g->close_x0 + 1U);
        ui_draw_text((uint16_t)(g->close_x0 + (bw > cw ? (bw - cw) / 2U : 2U)),
                     (uint16_t)(g->y0 + (g->hdr_h - g->fsize) / 2U), bw, g->fsize, cls, WHITE);
    }

    /* Current Directory Path Strip */
    lcd_fill((uint16_t)(g->x0 + 2U), (uint16_t)(g->y0 + g->hdr_h),
             (uint16_t)(g->x1 - 2U), (uint16_t)(g->list_y - 1U), COL_STATUS_BG);
    if (g_nes_font_avail)
    {
        snprintf(path_bar, sizeof(path_bar), "\xC2\xB7\xBE\xB6: %s  (%u)", cur_dir, (unsigned)item_cnt);
    }
    else
    {
        snprintf(path_bar, sizeof(path_bar), "PATH: %s  (%u)", cur_dir, (unsigned)item_cnt);
    }
    ui_draw_text((uint16_t)(g->x0 + 10U), (uint16_t)(g->y0 + g->hdr_h + (g->path_h - g->fsize) / 2U),
                 (uint16_t)(dw - 20U), g->fsize, path_bar, COL_TEXT_GOLD);

    /* Dialog Footer 6-Button Toolbar */
    lcd_fill((uint16_t)(g->x0 + 2U), ftr_y, (uint16_t)(g->x1 - 2U), (uint16_t)(g->y1 - 2U), COL_STATUS_BG);
    for (i = 0; i < 6; i++)
    {
        uint16_t bx0 = (uint16_t)(g->x0 + 4U + i * btn_w);
        uint16_t bx1 = (uint16_t)((i == 5) ? (g->x1 - 4U) : (bx0 + btn_w - 5U));
        uint16_t bg  = (i == 5) ? COL_BTN_START : ((i == 4) ? COL_BTN_FLASH : COL_BTN_BG);
        const char *cap = g_nes_font_avail ? btns_zh[i] : btns_en[i];
        uint16_t tw = (uint16_t)(strlen(cap) * (g->fsize / 2U));
        uint16_t tx = (uint16_t)(bx0 + ((bx1 - bx0 + 1U > tw) ? ((bx1 - bx0 + 1U - tw) / 2U) : 2U));
        uint16_t ty = (uint16_t)(ftr_y + (g->ftr_h - g->fsize) / 2U);

        lcd_fill(bx0, (uint16_t)(ftr_y + 4U), bx1, (uint16_t)(g->y1 - 4U), bg);
        lcd_draw_rectangle(bx0, (uint16_t)(ftr_y + 4U), bx1, (uint16_t)(g->y1 - 4U), COL_BTN_BORDER);
        ui_draw_text(tx, ty, (uint16_t)(bx1 - bx0), g->fsize, cap, COL_TEXT_MAIN);
    }
}

static void dlg_draw_entries(const dlg_geom_t *g, const dlg_entry_t *entries, uint16_t cnt,
                             int16_t sel_idx, int16_t *io_top_idx)
{
    uint16_t r;
    uint16_t list_end_y = (uint16_t)(g->y1 - g->ftr_h);
    uint16_t cw = (uint16_t)(g->fsize / 2U);

    if (sel_idx < *io_top_idx)
    {
        *io_top_idx = sel_idx;
    }
    else if (sel_idx >= *io_top_idx + (int16_t)g->rows_vis)
    {
        *io_top_idx = (int16_t)(sel_idx - (int16_t)g->rows_vis + 1);
    }

    for (r = 0; r < g->rows_vis; r++)
    {
        int16_t  idx = (int16_t)(*io_top_idx + (int16_t)r);
        uint16_t y0  = (uint16_t)(g->list_y + r * g->row_h);
        uint16_t y1  = (uint16_t)(y0 + g->row_h - 1U);

        if (idx < (int16_t)cnt)
        {
            uint16_t bg = (idx == sel_idx) ? COL_ROW_SEL : ((r & 1U) ? COL_ROW_ODD : COL_ROW_EVEN);
            uint16_t ty = (uint16_t)(y0 + (g->row_h - g->fsize) / 2U);
            uint16_t lx = (uint16_t)(g->x0 + 10U);
            uint16_t name_x = (uint16_t)(lx + 6U * cw);
            uint16_t right_w = (uint16_t)(7U * cw);

            lcd_fill((uint16_t)(g->x0 + 2U), y0, (uint16_t)(g->x1 - 2U), y1, bg);

            if (entries[idx].type == DLG_ITEM_PARENT)
            {
                lcd_show_string(lx, ty, (uint16_t)(5U * cw), g->fsize, g->fsize, "[..]", COL_TEXT_GOLD);
                ui_draw_text(name_x, ty, (uint16_t)(g->x1 - name_x - 8U), g->fsize,
                             g_nes_font_avail
                                 ? ".. [\xB7\xB5\xBB\xD8\xC9\xCF\xD2\xBB\xBC\xB6\xC4\xBF\xC2\xBC]"
                                 : ".. [Parent Directory]",
                             COL_TEXT_GOLD);
            }
            else if (entries[idx].type == DLG_ITEM_SWITCH_DRV)
            {
                const char *sw_txt = (entries[idx].name[0] == '1')
                    ? (g_nes_font_avail ? "[\xC7\xD0\xBB\xBB\xB5\xBD 1: \xB0\xE5\xD4\xD8SPI Flash]" : "[Switch to 1: Onboard SPI Flash]")
                    : (g_nes_font_avail ? "[\xC7\xD0\xBB\xBB\xB5\xBD 0: TF/SD\xB4\xE6\xB4\xA2\xBF\xA8]" : "[Switch to 0: TF/SD Card]");
                lcd_show_string(lx, ty, (uint16_t)(5U * cw), g->fsize, g->fsize, "[DRV]", COL_TEXT_CYAN);
                ui_draw_text(name_x, ty, (uint16_t)(g->x1 - name_x - 8U), g->fsize, sw_txt, COL_TEXT_CYAN);
            }
            else if (entries[idx].type == DLG_ITEM_DIR)
            {
                const char *dtag = g_nes_font_avail ? "<\xC4\xBF\xC2\xBC>" : "<DIR>";
                lcd_show_string(lx, ty, (uint16_t)(5U * cw), g->fsize, g->fsize, "[DIR]", COL_TEXT_ORANGE);
                ui_draw_text(name_x, ty, (uint16_t)(g->x1 - name_x - right_w - 6U), g->fsize,
                             entries[idx].name, (idx == sel_idx) ? COL_TEXT_GOLD : COL_TEXT_MAIN);
                ui_draw_text((uint16_t)(g->x1 - right_w - 4U), ty, right_w, g->fsize, dtag, COL_TEXT_ORANGE);
            }
            else /* DLG_ITEM_NES */
            {
                char sz_str[16];
                lcd_show_string(lx, ty, (uint16_t)(5U * cw), g->fsize, g->fsize, "[NES]", COL_TEXT_OK);
                ui_draw_text(name_x, ty, (uint16_t)(g->x1 - name_x - right_w - 6U), g->fsize,
                             entries[idx].name, (idx == sel_idx) ? COL_TEXT_GOLD : COL_TEXT_MAIN);
                snprintf(sz_str, sizeof(sz_str), "%4uKB", (unsigned)entries[idx].size_kb);
                lcd_show_string((uint16_t)(g->x1 - right_w - 4U), ty, right_w, g->fsize, g->fsize, sz_str, COL_TEXT_DIM);
            }
        }
        else
        {
            lcd_fill((uint16_t)(g->x0 + 2U), y0, (uint16_t)(g->x1 - 2U), y1, COL_BG);
        }
    }

    if (g->list_y + g->rows_vis * g->row_h <= list_end_y)
    {
        lcd_fill((uint16_t)(g->x0 + 2U), (uint16_t)(g->list_y + g->rows_vis * g->row_h),
                 (uint16_t)(g->x1 - 2U), list_end_y, COL_BG);
    }

    if (cnt <= 1U)
    {
        ui_draw_text((uint16_t)(g->x0 + 16U), (uint16_t)(g->list_y + g->row_h + 10U),
                     (uint16_t)(g->x1 - g->x0 - 32U), g->fsize,
                     g_nes_font_avail
                         ? "\xB4\xCB\xC4\xBF\xC2\xBC\xCF\xC2\xC3\xBB\xD3\xD0\xD7\xD3\xCE\xC4\xBC\xFE\xBC\xD0\xBB\xF2 .nes \xCE\xC4\xBC\xFE"
                         : "No subfolders or .nes files in this directory.",
                     COL_TEXT_DIM);
    }
}

static void ui_open_file_dialog(const ui_layout_t *ly)
{
    dlg_entry_t *entries;
    dlg_geom_t   g;
    char         cur_dir[MAX_PATH_LEN];
    char         full_path[MAX_PATH_LEN];
    uint16_t     cnt = 0;
    int16_t      sel = 0;
    int16_t      top = 0;
    uint8_t      last_pad = 0xFFU;
    uint8_t      touch_down = 1U;
    uint8_t      need_rescan_lobby = 0U;

    entries = (dlg_entry_t *)mymalloc(SRAMIN, sizeof(dlg_entry_t) * MAX_DLG_ENTRIES);
    if (!entries) return;

    refresh_sd_mount();
    refresh_flash_free_space();
    strcpy(cur_dir, g_nes_sd_mounted ? "0:/" : "1:/");

    dlg_compute_geom(&g);
    cnt = dlg_load_dir_entries(cur_dir, entries);
    ui_wait_touch_release();
    dlg_draw_chrome(&g, cur_dir, cnt);
    dlg_draw_entries(&g, entries, cnt, sel, &top);

    while (1)
    {
        uint8_t key;
        uint8_t cur_pad = 0;
        uint8_t new_pad;
        uint8_t do_activate = 0;
        uint8_t do_parent   = 0;
        uint8_t do_sw_drv   = 0;
        uint8_t do_copy_fls = 0;

        while ((usbx.bDeviceState & 0xC0U) == 0x40U) { usbapp_pulling(); }
        usbapp_pulling();

        if (usbx.hdevclass == 4)      cur_pad = fcpad.ctrlval;
        else if (usbx.hdevclass == 3) { KEYBRD_FCPAD_Decode(NULL, 0); cur_pad = (uint8_t)(fcpad.ctrlval | fcpad1.ctrlval); }
        new_pad  = (uint8_t)(cur_pad & (uint8_t)(~last_pad));
        last_pad = cur_pad;

        key = key_scan(0);
        if (g_nes_tpad_avail && tpad_scan(0))
        {
            break;
        }

        if ((key == KEY2_PRES || (new_pad & NES_PAD_UP)) && cnt > 0)
        {
            sel = (sel > 0) ? (int16_t)(sel - 1) : (int16_t)(cnt - 1);
            dlg_draw_entries(&g, entries, cnt, sel, &top);
        }
        else if ((key == KEY1_PRES || (new_pad & NES_PAD_DOWN)) && cnt > 0)
        {
            sel = (sel + 1 < (int16_t)cnt) ? (int16_t)(sel + 1) : 0;
            dlg_draw_entries(&g, entries, cnt, sel, &top);
        }
        else if ((new_pad & NES_PAD_LEFT) && cnt > 0)
        {
            sel -= (int16_t)g.rows_vis;
            if (sel < 0) sel = 0;
            dlg_draw_entries(&g, entries, cnt, sel, &top);
        }
        else if ((new_pad & NES_PAD_RIGHT) && cnt > 0)
        {
            sel += (int16_t)g.rows_vis;
            if (sel >= (int16_t)cnt) sel = (int16_t)(cnt - 1);
            dlg_draw_entries(&g, entries, cnt, sel, &top);
        }
        else if (key == KEY0_PRES || (new_pad & (NES_PAD_A | NES_PAD_START)))
        {
            do_activate = 1;
        }
        else if (new_pad & NES_PAD_B)
        {
            if (dlg_is_root_path(cur_dir)) break;
            do_parent = 1;
        }
        else if (new_pad & NES_PAD_SELECT)
        {
            do_sw_drv = 1;
        }

        /* Touchscreen handling inside File Dialog */
        tp_dev.scan(0);
        if (tp_dev.sta & TP_PRES_DOWN)
        {
            if (!touch_down && tp_dev.x[0] < lcddev.width && tp_dev.y[0] < lcddev.height)
            {
                uint16_t tx = tp_dev.x[0];
                uint16_t ty = tp_dev.y[0];
                touch_down = 1U;

                /* Tap outside modal dialog or on [CLOSE] button closes dialog */
                if (tx < g.x0 || tx > g.x1 || ty < g.y0 || ty > g.y1 ||
                    (ty <= g.y0 + g.hdr_h && tx >= g.close_x0))
                {
                    break;
                }
                else if (ty >= g.y1 - g.ftr_h + 1U)
                {
                    uint16_t dw = (uint16_t)(g.x1 - g.x0 + 1U);
                    uint8_t bidx = (uint8_t)(((tx - g.x0) * 6U) / dw);
                    if (bidx == 0)      do_parent   = 1;
                    else if (bidx == 1) do_sw_drv   = 1;
                    else if (bidx == 2 && cnt > 0)
                    {
                        sel -= (int16_t)g.rows_vis;
                        if (sel < 0) sel = 0;
                        dlg_draw_entries(&g, entries, cnt, sel, &top);
                    }
                    else if (bidx == 3 && cnt > 0)
                    {
                        sel += (int16_t)g.rows_vis;
                        if (sel >= (int16_t)cnt) sel = (int16_t)(cnt - 1);
                        dlg_draw_entries(&g, entries, cnt, sel, &top);
                    }
                    else if (bidx == 4) do_copy_fls = 1;
                    else if (bidx == 5) do_activate = 1;
                }
                else if (ty >= g.list_y && cnt > 0)
                {
                    int16_t tapped = (int16_t)(top + (int16_t)((ty - g.list_y) / g.row_h));
                    if (tapped >= 0 && tapped < (int16_t)cnt)
                    {
                        /* Folders / [..] / [DRV] navigate immediately on single tap! */
                        if (entries[tapped].type != DLG_ITEM_NES)
                        {
                            sel = tapped;
                            do_activate = 1;
                        }
                        else if (tapped == sel)
                        {
                            do_activate = 1;
                        }
                        else
                        {
                            sel = tapped;
                            dlg_draw_entries(&g, entries, cnt, sel, &top);
                        }
                    }
                }
            }
        }
        else
        {
            touch_down = 0U;
        }

        if (do_parent && !dlg_is_root_path(cur_dir))
        {
            dlg_step_parent_dir(cur_dir);
            sel = 0; top = 0;
            cnt = dlg_load_dir_entries(cur_dir, entries);
            dlg_draw_chrome(&g, cur_dir, cnt);
            dlg_draw_entries(&g, entries, cnt, sel, &top);
        }
        else if (do_sw_drv)
        {
            if (cur_dir[0] == '0')
            {
                refresh_flash_free_space();
                strcpy(cur_dir, "1:/");
            }
            else
            {
                refresh_sd_mount();
                strcpy(cur_dir, "0:/");
            }
            sel = 0; top = 0;
            cnt = dlg_load_dir_entries(cur_dir, entries);
            dlg_draw_chrome(&g, cur_dir, cnt);
            dlg_draw_entries(&g, entries, cnt, sel, &top);
        }
        else if (do_copy_fls && cnt > 0 && entries[sel].type == DLG_ITEM_NES && cur_dir[0] == '0')
        {
            size_t dlen = strlen(cur_dir);
            snprintf(full_path, sizeof(full_path),
                     (cur_dir[dlen - 1U] == '/') ? "%s%s" : "%s/%s",
                     cur_dir, entries[sel].name);
            if (ui_copy_file_to_spiflash(ly, full_path, entries[sel].name, entries[sel].size_kb, NULL))
            {
                need_rescan_lobby = 1U;
            }
            dlg_draw_chrome(&g, cur_dir, cnt);
            dlg_draw_entries(&g, entries, cnt, sel, &top);
        }
        else if (do_activate && cnt > 0)
        {
            uint8_t et = entries[sel].type;
            if (et == DLG_ITEM_PARENT)
            {
                dlg_step_parent_dir(cur_dir);
                sel = 0; top = 0;
                cnt = dlg_load_dir_entries(cur_dir, entries);
                dlg_draw_chrome(&g, cur_dir, cnt);
                dlg_draw_entries(&g, entries, cnt, sel, &top);
            }
            else if (et == DLG_ITEM_SWITCH_DRV)
            {
                if (cur_dir[0] == '0') { refresh_flash_free_space(); strcpy(cur_dir, "1:/"); }
                else                   { refresh_sd_mount();         strcpy(cur_dir, "0:/"); }
                sel = 0; top = 0;
                cnt = dlg_load_dir_entries(cur_dir, entries);
                dlg_draw_chrome(&g, cur_dir, cnt);
                dlg_draw_entries(&g, entries, cnt, sel, &top);
            }
            else if (et == DLG_ITEM_DIR)
            {
                size_t dlen = strlen(cur_dir);
                if (dlen + strlen(entries[sel].name) + 2U < MAX_PATH_LEN)
                {
                    if (cur_dir[dlen - 1U] != '/') strcat(cur_dir, "/");
                    strcat(cur_dir, entries[sel].name);
                    sel = 0; top = 0;
                    cnt = dlg_load_dir_entries(cur_dir, entries);
                    dlg_draw_chrome(&g, cur_dir, cnt);
                    dlg_draw_entries(&g, entries, cnt, sel, &top);
                }
            }
            else if (et == DLG_ITEM_NES)
            {
                size_t dlen = strlen(cur_dir);
                snprintf(full_path, sizeof(full_path),
                         (cur_dir[dlen - 1U] == '/') ? "%s%s" : "%s/%s",
                         cur_dir, entries[sel].name);
                ui_run_rom_by_path(ly, full_path);
                last_pad = 0xFFU;
                lcd_clear(COL_BG);
                dlg_draw_chrome(&g, cur_dir, cnt);
                dlg_draw_entries(&g, entries, cnt, sel, &top);
            }
        }

        delay_ms(10);
    }

    ui_wait_touch_release();
    myfree(SRAMIN, entries);
    if (need_rescan_lobby)
    {
        nes_scan_all_roms();
    }
}

/* =========================================================================================
 * Adaptive Main Console Lobby Layout & Rendering
 * ========================================================================================= */
static void ui_compute_layout(ui_layout_t *ly)
{
    if (lcddev.width >= 700 || lcddev.height >= 700) /* 480x800 Portrait or 800x480 Landscape */
    {
        ly->hdr_h     = 42;
        ly->sta_h     = 28;
        ly->ftr_h     = 54;
        ly->row_h     = 36;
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

    if (lcddev.width >= 480)
    {
        char fls_info[24];
        const char *aud_str = (g_audio_codec_type == AUDIO_CODEC_WM8978) ? "WM8978"
                            : ((g_audio_codec_type == AUDIO_CODEC_ES8388) ? "ES8388" : "NO-AUD");
        if (g_nes_flash_mounted)
        {
            snprintf(fls_info, sizeof(fls_info), "FLS:%luK", (unsigned long)g_nes_flash_free_kb);
        }
        else
        {
            snprintf(fls_info, sizeof(fls_info), "FLS:--");
        }
        snprintf(buf, sizeof(buf), "%s SD:%s %s %s %s:%u ROM:%u",
                 flt_str,
                 g_nes_sd_mounted ? "OK" : "--",
                 fls_info,
                 usb_str,
                 aud_str,
                 (unsigned)es8388set.mvol,
                 (unsigned)s_rom_count);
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
        fls_btn_en = "TOFLS";
        fls_btn_zh = "\xBF\xBD" "FLS";
        fls_btn_bg = COL_BTN_FLASH;
    }

    {
        const char *labels_en[7] = { "BROWSE", "PREV", "NEXT", "VOL", fls_btn_en, "DEMO", "PLAY" };
        /* GBK: 浏览, 上页, 下页, 音量, 拷入FLS/删FLS, 自检, 开始 */
        const char *labels_zh[7] = {
            "\xE4\xAF\xC0\xC0", "\xC9\xCF\xD2\xB3", "\xCF\xC2\xD2\xB3",
            "\xD2\xF4\xC1\xBF", fls_btn_zh, "\xD7\xD4\xBC\xEC", "\xBF\xAA\xCA\xBC"
        };
        uint16_t y0    = (uint16_t)(lcddev.height - ly->ftr_h);
        uint16_t btn_w = (uint16_t)(lcddev.width / 7U);
        uint8_t  i;

        lcd_fill(0, y0, lcddev.width - 1, lcddev.height - 1, COL_STATUS_BG);

        for (i = 0; i < 7; i++)
        {
            uint16_t bx0 = (uint16_t)(i * btn_w + 2U);
            uint16_t bx1 = (uint16_t)((i == 6) ? (lcddev.width - 3U) : ((i + 1U) * btn_w - 3U));
            uint16_t bg  = (i == 6) ? COL_BTN_START
                         : ((i == 0) ? COL_BTN_BROWSE
                         : ((i == 4) ? fls_btn_bg : COL_BTN_BG));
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
            ui_draw_text(12, ly->list_y + 24, lcddev.width - 24, ly->fsize,
                         "\xCE\xB4\xD5\xD2\xB5\xBD .nes \xD3\xCE\xCF\xB7\xCE\xC4\xBC\xFE!", COL_TEXT_GOLD);
            ui_draw_text(12, ly->list_y + 24 + ly->row_h, lcddev.width - 24, ly->fsize,
                         "\xBF\xC9\xB5\xE3\xBB\xF7\xD7\xF3\xCF\xC2\xBD\xC7 [\xE4\xAF\xC0\xC0] \xB4\xF2\xBF\xAA\xCE\xC4\xBC\xFE\xB6\xD4\xBB\xB0\xBF\xF2\xB2\xE9\xD5\xD2\xCE\xC4\xBC\xFE", COL_TEXT_CYAN);
            ui_draw_text(12, ly->list_y + 24 + ly->row_h * 2, lcddev.width - 24, ly->fsize,
                         "\xBB\xF2\xB5\xE3\xBB\xF7\xB6\xA5\xB2\xBF\xD7\xB4\xCC\xAC\xC0\xB8\xC7\xD0\xBB\xBB\xB7\xD6\xC7\xF8 / \xB5\xE3 [\xD7\xD4\xBC\xEC] \xD4\xCB\xD0\xD0\xC4\xDA\xD6\xC3\xD3\xCE\xCF\xB7", COL_TEXT_OK);
        }
        else
        {
            lcd_show_string(12, ly->list_y + 24, lcddev.width - 24, ly->fsize, ly->fsize,
                            "No .nes files found in current filter!", COL_TEXT_GOLD);
            lcd_show_string(12, ly->list_y + 24 + ly->row_h, lcddev.width - 24, ly->fsize, ly->fsize,
                            "Tap [BROWSE] at bottom-left to browse SD / Flash folders!", COL_TEXT_CYAN);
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

static void ui_draw_header_bar(const ui_layout_t *ly)
{
    const char *title = (lcddev.width >= 700U)
                      ? "STM32F407 FC/NES CONSOLE (SD + SPI FLASH)"
                      : ((lcddev.width >= 480U) ? "STM32F407 NES CONSOLE" : "F407 NES CONSOLE");
    uint16_t spd_w  = (lcddev.width >= 480U) ? 108U : 74U;
    uint16_t bx0    = (uint16_t)(lcddev.width - spd_w - 6U);
    uint16_t bx1    = (uint16_t)(lcddev.width - 6U);
    uint16_t by0    = 5U;
    uint16_t by1    = (uint16_t)(ly->hdr_h - 6U);
    uint8_t  bfsize = (lcddev.width >= 480U) ? 16U : 12U;
    uint16_t bbg    = (g_nes_speed_idx > 2U) ? 0x3140U : ((g_nes_speed_idx < 2U) ? 0x1206U : COL_BTN_BG);
    uint16_t bbdr   = (g_nes_speed_idx > 2U) ? 0xFD20U : ((g_nes_speed_idx < 2U) ? 0x06FFU : COL_TEXT_CYAN);
    uint16_t bfg    = (g_nes_speed_idx > 2U) ? 0xFFE0U : ((g_nes_speed_idx < 2U) ? 0x7FFFU : COL_TEXT_MAIN);
    char     spd_str[24];
    uint16_t tw, tx, ty;

    lcd_fill(0, 0, lcddev.width - 1, ly->hdr_h - 1, COL_HEADER_BG);
    lcd_show_string(10, (uint16_t)((ly->hdr_h - ly->hdr_fsize) / 2U),
                    (uint16_t)(bx0 - 14U), ly->hdr_fsize, ly->hdr_fsize, (char *)title, COL_TEXT_MAIN);

    /* Top-Right Live Game Speed Selector Pill: [速度:1.0x] / [SPD:1.0x] */
    if (g_nes_font_avail && bfsize == 16U)
    {
        snprintf(spd_str, sizeof(spd_str), "\xCB\xD9\xB6\xC8:%s", nes_speed_label_short(g_nes_speed_idx));
    }
    else
    {
        snprintf(spd_str, sizeof(spd_str), "SPD:%s", nes_speed_label_short(g_nes_speed_idx));
    }

    tw = (uint16_t)(strlen(spd_str) * (bfsize / 2U));
    tx = (uint16_t)(bx0 + ((spd_w > tw) ? ((spd_w - tw) / 2U) : 2U));
    ty = (uint16_t)(by0 + ((by1 - by0 + 1U > bfsize) ? ((by1 - by0 + 1U - bfsize) / 2U) : 0U));

    lcd_fill(bx0, by0, bx1, by1, bbg);
    lcd_draw_rectangle(bx0, by0, bx1, by1, bbdr);
    ui_draw_text(tx, ty, spd_w, bfsize, spd_str, bfg);
}

static void ui_draw_full_screen(const ui_layout_t *ly)
{
    ui_draw_header_bar(ly);
    ui_draw_status_strip(ly);
    ui_draw_rom_list(ly);
    ui_draw_footer_buttons(ly);
}

static void ui_handle_flash_transfer(const ui_layout_t *ly)
{
    char dst_path[MAX_PATH_LEN];

    if (s_rom_count == 0)
    {
        return;
    }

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

    if (ui_copy_file_to_spiflash(ly, s_rom_list[s_sel_idx].full_path,
                                 s_rom_list[s_sel_idx].disp_name, s_rom_list[s_sel_idx].size_kb, dst_path))
    {
        uint16_t i;
        nes_scan_all_roms();
        for (i = 0; i < s_rom_count; i++)
        {
            if (strcmp(s_rom_list[i].full_path, dst_path) == 0)
            {
                s_sel_idx = (int16_t)i;
                break;
            }
        }
    }
    ui_draw_full_screen(ly);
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
    s_del_confirm_armed = 0;
    if (s_rom_count == 0)
    {
        ui_wait_touch_release();
        nes_run_builtin_self_test_rom();
        ui_wait_touch_release();
        ui_draw_full_screen(ly);
        return;
    }

    ui_run_rom_by_path(ly, s_rom_list[s_sel_idx].full_path);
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

        /* 2. Poll physical board buttons & TPAD */
        key = key_scan(0);
        if (g_nes_tpad_avail && tpad_scan(0))
        {
            nes_scan_all_roms();
            ui_draw_full_screen(&ly);
        }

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
        else if (new_pad & NES_PAD_B)
        {
            /* Gamepad B opens the interactive folder-by-folder File Browser Dialog */
            ui_open_file_dialog(&ly);
            ui_draw_full_screen(&ly);
            last_pad = 0xFFU;
        }
        else if (new_pad & NES_PAD_SELECT)
        {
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
                    /* Footer 7-button toolbar: BROWSE | PREV | NEXT | VOL | TO-FLS/DEL | DEMO | PLAY */
                    uint8_t btn_idx = (uint8_t)((tx * 7U) / lcddev.width);
                    if (btn_idx != 4U && s_del_confirm_armed)
                    {
                        s_del_confirm_armed = 0;
                        ui_draw_footer_buttons(&ly);
                    }

                    if (btn_idx == 0)                           /* FILE BROWSER DIALOG */
                    {
                        ui_open_file_dialog(&ly);
                        ui_draw_full_screen(&ly);
                        last_usb_class = usbx.hdevclass;
                    }
                    else if (btn_idx == 1 && s_rom_count > 0)   /* PREV PAGE */
                    {
                        int16_t ni = (int16_t)(s_sel_idx - (int16_t)ly.rows_per_page);
                        ui_select_rom_index(&ly, (ni < 0) ? 0 : ni);
                    }
                    else if (btn_idx == 2 && s_rom_count > 0)   /* NEXT PAGE */
                    {
                        int16_t ni = (int16_t)(s_sel_idx + (int16_t)ly.rows_per_page);
                        ui_select_rom_index(&ly, (ni >= (int16_t)s_rom_count) ? (int16_t)(s_rom_count - 1) : ni);
                    }
                    else if (btn_idx == 3)                      /* VOLUME */
                    {
                        ui_cycle_volume(&ly);
                    }
                    else if (btn_idx == 4)                      /* COPY SD -> SPI FLASH / DELETE FROM FLASH */
                    {
                        ui_handle_flash_transfer(&ly);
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
                else if (ty < ly.hdr_h && tx >= (uint16_t)(lcddev.width - ((lcddev.width >= 480U) ? 120U : 82U)))
                {
                    /* Tap on Top-Right [速度:1.0x / SPD:1.0x] Pill -> Cycle 0.5x..2.0x Game Speed */
                    nes_speed_cycle_next();
                    ui_draw_header_bar(&ly);
                }
                else if (ty >= ly.hdr_h && ty < ly.list_y)
                {
                    /* Tap on Status Strip -> Rescan & Cycle drive filter: ALL -> SPI FLASH (1:) -> SD (0:) */
                    s_drive_filter = (uint8_t)((s_drive_filter + 1U) % 3U);
                    nes_scan_all_roms();
                    ui_draw_full_screen(&ly);
                }
                else if (ty >= ly.list_y && s_rom_count > 0)
                {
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
