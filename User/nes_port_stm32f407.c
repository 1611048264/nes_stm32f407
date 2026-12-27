/**
 * @file    nes_port_stm32f407.c
 * @brief   Bare-Metal High-Performance NES Port Layer for ALIENTEK STM32F407ZGT6
 * @details - Display : 800x480 Landscape Handheld Mode (Full 256x240 -> 512x480 2x integer center viewport)
 *                      with adaptive fallback for 480x320 and 320x240 screens
 *          - Touch   : 60Hz zero-blocking 5-point Capacitive Multi-Touch Virtual Gamepad (GT9xxx / FT5206)
 *                      featuring 8-way sliding D-Pad, A, B, Turbo-A, Turbo-B, A+B Combo, SELECT, START, VOL, EXIT
 *                      with delta-only tactile button highlight feedback
 *          - Audio   : ES8388 + I2S2 PLLI2S 22050Hz double-buffered DMA with WFI sub-microsecond sync
 *          - Input   : Simultaneous Multi-Touch Virtual Pad + USB HID Gamepad/2P Keyboard + Board Keys/TPAD
 *          - Memory  : SRAMIN (100KB internal) + SRAMEX (963KB FSMC external SRAM, 100% dedicated to NES)
 */

#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include "nes_port.h"
#include "nes_emu.h"
#include "nes_apu.h"

#include "./SYSTEM/sys/sys.h"
#include "./SYSTEM/delay/delay.h"
#include "./SYSTEM/usart/usart.h"
#include "./MALLOC/malloc.h"
#include "./FATFS/source/ff.h"
#include "./BSP/LED/led.h"
#include "./BSP/KEY/key.h"
#include "./BSP/LCD/lcd.h"
#include "./BSP/TOUCH/touch.h"
#include "./BSP/TPAD/tpad.h"
#include "./BSP/I2S/i2s.h"
#include "./BSP/WM8978/wm8978.h"
#include "./BSP/ES8388/es8388.h"
#include "./TEXT/text.h"
#include "usb_app.h"
#include "nes_console_ui.h"

/* =========================================================================================
 * Module State & 1Hz Hardware FPS Counter (TIM3)
 * ========================================================================================= */
static uint16_t         s_nes_xoff      = 0;    /* Horizontal crop inside 256px NES line */
static uint16_t         s_scr_xoff      = 192;  /* X offset of game viewport on physical LCD */
static uint16_t         s_nes_yoff      = 0;    /* Y offset of game viewport on physical LCD */
static uint16_t         s_win_w         = 448;
static uint16_t         s_win_h         = 480;
static uint8_t          s_scale_mode    = 2;    /* 0: 1x, 1: 2x (512w), 2: 1.75x_H x 2x_V (448x480 uncropped) */
static volatile uint8_t s_dma_tx_done   = 0;
static volatile uint8_t s_dma_free_idx  = 0;
static int16_t         *s_i2s_buf0      = NULL;
static int16_t         *s_i2s_buf1      = NULL;
static uint32_t         s_last_framecnt = 0;
volatile uint16_t       g_nes_fps       = 0;

void TIM3_IRQHandler(void)
{
    if (TIM3->SR & 0x01U)
    {
        uint32_t cur = g_nes_framecnt;
        g_nes_fps = (uint16_t)(cur - s_last_framecnt);
        s_last_framecnt = cur;
        LED0_TOGGLE();
        printf("[NES] Logic FPS: %u | Vol: %u/30\r\n", (unsigned)g_nes_fps, (unsigned)es8388set.mvol);
    }
    TIM3->SR &= ~(1UL << 0);
}

static void nes_fps_timer_start(void)
{
    s_last_framecnt = g_nes_framecnt;
    g_nes_fps       = 0;

    RCC->APB1ENR |= (1UL << 1);     /* TIM3 clock (84MHz APB1 timer clock) */
    TIM3->CR1     = 0;
    TIM3->CNT     = 0;
    TIM3->PSC     = 8400 - 1;       /* 10kHz */
    TIM3->ARR     = 10000 - 1;      /* 1.0s */
    TIM3->SR      = 0;
    TIM3->DIER    = (1UL << 0);
    sys_nvic_init(2, 2, TIM3_IRQn, 2);
    TIM3->CR1    |= 0x01U;
}

static void nes_fps_timer_stop(void)
{
    TIM3->CR1  &= ~(1UL << 0);
    TIM3->DIER &= ~(1UL << 0);
}

/* =========================================================================================
 * Non-Blocking Frame-Interleaved TPAD Touch Return Detector (< 20 us per frame)
 * ========================================================================================= */
static uint8_t nes_tpad_fast_poll(void)
{
    static uint8_t phase    = 0;
    static uint8_t hit_cnt  = 0;
    static uint8_t released = 1;

    if (!g_nes_tpad_avail || g_tpad_default_val == 0)
    {
        return 0;
    }

    if (phase == 0)
    {
        sys_gpio_set(TPAD_GPIO_PORT, TPAD_GPIO_PIN,
                     SYS_GPIO_MODE_OUT, SYS_GPIO_OTYPE_PP, SYS_GPIO_SPEED_MID, SYS_GPIO_PUPD_PU);
        sys_gpio_pin_set(TPAD_GPIO_PORT, TPAD_GPIO_PIN, 0);
        delay_us(20);
        TPAD_TIMX_CAP->SR  = 0;
        TPAD_TIMX_CAP->CNT = 0;
        sys_gpio_set(TPAD_GPIO_PORT, TPAD_GPIO_PIN,
                     SYS_GPIO_MODE_AF, SYS_GPIO_OTYPE_PP, SYS_GPIO_SPEED_MID, SYS_GPIO_PUPD_NONE);
        phase = 1;
        return 0;
    }
    else
    {
        uint16_t val = (TPAD_TIMX_CAP->SR & (1UL << TPAD_TIMX_CAP_CHY))
                     ? (uint16_t)TPAD_TIMX_CAP_CHY_CCRX
                     : (uint16_t)TPAD_TIMX_CAP->CNT;
        phase = 0;
        if (val > (uint16_t)((g_tpad_default_val * 3U) / 2U))
        {
            if (hit_cnt < 10) hit_cnt++;
            if (hit_cnt >= 3 && released)
            {
                released = 0;
                return 1;
            }
        }
        else
        {
            hit_cnt  = 0;
            released = 1;
        }
        return 0;
    }
}

/* =========================================================================================
 * Capacitive Multi-Touch Virtual Gamepad (800x480 Primary + 480x320 / 320x240 Adaptive)
 * ========================================================================================= */

/* Virtual button visual state bitmask */
#define VBTN_UP         (1U << 0)
#define VBTN_DOWN       (1U << 1)
#define VBTN_LEFT       (1U << 2)
#define VBTN_RIGHT      (1U << 3)
#define VBTN_A          (1U << 4)
#define VBTN_B          (1U << 5)
#define VBTN_TA         (1U << 6)
#define VBTN_TB         (1U << 7)
#define VBTN_AB         (1U << 8)
#define VBTN_SELECT     (1U << 9)
#define VBTN_START      (1U << 10)
#define VBTN_VOL        (1U << 11)
#define VBTN_EXIT       (1U << 12)
#define VBTN_DMODE      (1U << 13)

/* Eye-comfort low-glare matte console grip theme (RGB565) */
#define VPAD_COL_GRIP_BG    0x1082  /* Warm low-glare dark charcoal deck */
#define VPAD_COL_DIVIDER    0x3186  /* Soft non-dazzling bezel line */
#define VPAD_COL_DPAD_IDLE  0x2124  /* Matte dark D-Pad body */
#define VPAD_COL_DPAD_ACT   0x055B  /* Soft cyan highlight when pressed */
#define VPAD_COL_DPAD_BDR   0x4A69  /* Muted steel D-Pad outline */
#define VPAD_COL_BTN_IDLE   0x18E3  /* Utility pill button fill */
#define VPAD_COL_BTN_BDR    0x4A69  /* Utility pill button border */
#define VPAD_COL_A_IDLE     0x7802  /* Matte FC crimson A button */
#define VPAD_COL_A_ACT      0xD8E4  /* Lit crimson A (non-glare) */
#define VPAD_COL_B_IDLE     0x7140  /* Matte FC warm amber B button */
#define VPAD_COL_B_ACT      0xE4C0  /* Lit warm gold B */
#define VPAD_COL_TURBO_IDLE 0x19E6  /* Deep muted steel-blue Turbo button */
#define VPAD_COL_TURBO_ACT  0x0660  /* Soft emerald active Turbo */
#define VPAD_COL_AB_IDLE    0x30C6  /* Muted plum-slate A+B combo button */
#define VPAD_COL_AB_ACT     0xDF00  /* Soft gold active A+B */
#define VPAD_COL_EXIT_IDLE  0x4001  /* Subtle dark maroon EXIT button */
#define VPAD_COL_TEXT_SOFT  0xDEFB  /* Warm off-white label (avoids harsh pure-white glare) */

typedef struct
{
    uint16_t x0, y0, x1, y1;
} vrect_t;

typedef struct
{
    uint8_t  enabled;
    uint8_t  portrait_deck; /* 1: Bottom 480x300 GameBoy deck (Portrait), 0: Left/Right side grips (Landscape) */
    uint16_t deck_y;        /* Top Y of bottom controller deck in Portrait mode */
    uint16_t left_w;        /* Left grip/zone width */
    uint16_t right_x;       /* Right grip/zone start X */
    int16_t  dpad_cx;       /* 8-way D-Pad center X */
    int16_t  dpad_cy;       /* 8-way D-Pad center Y */
    int16_t  dpad_arm;      /* Half-thickness of cross arm */
    int16_t  dpad_len;      /* Reach from center to outer edge */
    int16_t  dpad_dead;     /* Deadzone threshold around center */
    int16_t  dpad_hit_r;    /* Extended thumb tracking radius */
    vrect_t  rc_exit;
    vrect_t  rc_vol;
    vrect_t  rc_dmode;
    vrect_t  rc_select;
    vrect_t  rc_start;
    vrect_t  rc_tb;
    vrect_t  rc_ta;
    vrect_t  rc_b;
    vrect_t  rc_a;
    vrect_t  rc_ab;
    uint8_t  fsize;
} vpad_geom_t;

typedef struct
{
    uint16_t x;
    uint16_t y;
} vpoint_t;

static vpad_geom_t s_vp;
static uint16_t    s_vpad_vis_mask = 0;
static uint8_t     s_dpad_4way     = 0; /* 0: Strict anti-mispress 8-Way, 1: Pure locked 4-Way */
static vpoint_t    s_cached_pts[5];
static uint8_t     s_cached_npts   = 0;

static void vpad_draw_text(uint16_t x, uint16_t y, uint16_t max_w, uint8_t fsize, const char *str, uint16_t fg)
{
    if (g_nes_font_avail)
    {
        text_show_string(x, y, max_w, fsize, (char *)str, fsize, 1, fg);
    }
    else
    {
        lcd_show_string(x, y, max_w, fsize, fsize, (char *)str, fg);
    }
}

static uint8_t vrect_hit(const vrect_t *r, uint16_t x, uint16_t y, uint16_t pad)
{
    uint16_t x0 = (r->x0 > pad) ? (uint16_t)(r->x0 - pad) : 0U;
    uint16_t y0 = (r->y0 > pad) ? (uint16_t)(r->y0 - pad) : 0U;
    uint16_t x1 = (uint16_t)(r->x1 + pad);
    uint16_t y1 = (uint16_t)(r->y1 + pad);
    return (x >= x0 && x <= x1 && y >= y0 && y <= y1) ? 1U : 0U;
}

static void vpad_draw_box_btn(const vrect_t *r, const char *label, uint16_t bg, uint16_t bdr, uint16_t fg, uint8_t fsize)
{
    uint16_t bw = (uint16_t)(r->x1 - r->x0 + 1U);
    uint16_t bh = (uint16_t)(r->y1 - r->y0 + 1U);
    uint16_t tw = (uint16_t)(strlen(label) * (fsize / 2U));
    uint16_t tx = (bw > tw) ? (uint16_t)(r->x0 + (bw - tw) / 2U) : (uint16_t)(r->x0 + 2U);
    uint16_t ty = (bh > fsize) ? (uint16_t)(r->y0 + (bh - fsize) / 2U) : r->y0;

    lcd_fill(r->x0, r->y0, r->x1, r->y1, bg);
    lcd_draw_rectangle(r->x0, r->y0, r->x1, r->y1, bdr);
    if (bw >= 44U && bh >= 36U)
    {
        lcd_draw_rectangle((uint16_t)(r->x0 + 1U), (uint16_t)(r->y0 + 1U),
                           (uint16_t)(r->x1 - 1U), (uint16_t)(r->y1 - 1U), bdr);
    }
    vpad_draw_text(tx, ty, bw, fsize, label, fg);
}

static void vpad_draw_dpad_corner_marks(void)
{
    /* Draw or erase subtle outer-corner diagonal pocket guides when 8-Way vs 4-Way changes */
    uint16_t col = s_dpad_4way ? VPAD_COL_GRIP_BG : 0x4228U;
    int16_t  cx  = s_vp.dpad_cx;
    int16_t  cy  = s_vp.dpad_cy;
    int16_t  in  = (int16_t)(s_vp.dpad_arm + 12);
    int16_t  out = (int16_t)(s_vp.dpad_arm + 26);

    if (!s_vp.enabled || s_vp.dpad_arm < 24) return;

    /* Top-Left corner pocket */
    lcd_draw_line((uint16_t)(cx - out), (uint16_t)(cy - out), (uint16_t)(cx - in),  (uint16_t)(cy - out), col);
    lcd_draw_line((uint16_t)(cx - out), (uint16_t)(cy - out), (uint16_t)(cx - out), (uint16_t)(cy - in),  col);
    /* Top-Right corner pocket */
    lcd_draw_line((uint16_t)(cx + in),  (uint16_t)(cy - out), (uint16_t)(cx + out), (uint16_t)(cy - out), col);
    lcd_draw_line((uint16_t)(cx + out), (uint16_t)(cy - out), (uint16_t)(cx + out), (uint16_t)(cy - in),  col);
    /* Bottom-Left corner pocket */
    lcd_draw_line((uint16_t)(cx - out), (uint16_t)(cy + in),  (uint16_t)(cx - out), (uint16_t)(cy + out), col);
    lcd_draw_line((uint16_t)(cx - out), (uint16_t)(cy + out), (uint16_t)(cx - in),  (uint16_t)(cy + out), col);
    /* Bottom-Right corner pocket */
    lcd_draw_line((uint16_t)(cx + out), (uint16_t)(cy + in),  (uint16_t)(cx + out), (uint16_t)(cy + out), col);
    lcd_draw_line((uint16_t)(cx + in),  (uint16_t)(cy + out), (uint16_t)(cx + out), (uint16_t)(cy + out), col);
}

static void vpad_draw_dmode_btn(uint8_t active)
{
    const char *lbl;
    if (!s_vp.enabled) return;
    if (g_nes_font_avail && s_vp.fsize == 16U)
    {
        lbl = s_dpad_4way ? "\xCA\xAE\xD7\xD6:4\xCF\xF2" : "\xCA\xAE\xD7\xD6:8\xCF\xF2";
    }
    else
    {
        lbl = s_dpad_4way ? "DPAD:4W" : "DPAD:8W";
    }
    vpad_draw_box_btn(&s_vp.rc_dmode, lbl,
                      active ? VPAD_COL_DPAD_ACT : (s_dpad_4way ? 0x2204U : VPAD_COL_BTN_IDLE),
                      active ? WHITE : (s_dpad_4way ? 0x07E0U : VPAD_COL_BTN_BDR),
                      active ? BLACK : (s_dpad_4way ? 0x07E0U : 0x07FFU),
                      s_vp.fsize);
}

static void vpad_draw_vol_btn(uint8_t active)
{
    char vstr[16];
    if (!s_vp.enabled) return;
    if (s_vp.left_w >= 100U)
    {
        snprintf(vstr, sizeof(vstr), "VOL:%u", (unsigned)es8388set.mvol);
    }
    else
    {
        snprintf(vstr, sizeof(vstr), "V%u", (unsigned)es8388set.mvol);
    }
    vpad_draw_box_btn(&s_vp.rc_vol, vstr,
                      active ? VPAD_COL_DPAD_ACT : VPAD_COL_BTN_IDLE,
                      active ? WHITE : VPAD_COL_BTN_BDR,
                      active ? BLACK : 0xFFE0, s_vp.fsize);
}

static void vpad_draw_dpad_arm(uint16_t dir_bit, uint8_t active)
{
    uint16_t bg  = active ? VPAD_COL_DPAD_ACT : VPAD_COL_DPAD_IDLE;
    uint16_t bdr = active ? VPAD_COL_TEXT_SOFT : VPAD_COL_DPAD_BDR;
    uint16_t fg  = active ? BLACK : VPAD_COL_TEXT_SOFT;
    int16_t  cx  = s_vp.dpad_cx;
    int16_t  cy  = s_vp.dpad_cy;
    int16_t  a   = s_vp.dpad_arm;
    int16_t  l   = s_vp.dpad_len;
    vrect_t  rc;
    const char *sym = "";

    if (!s_vp.enabled) return;

    if (dir_bit == VBTN_UP)
    {
        rc.x0 = (uint16_t)(cx - a); rc.y0 = (uint16_t)(cy - l);
        rc.x1 = (uint16_t)(cx + a); rc.y1 = (uint16_t)(cy - a);
        sym = "^";
    }
    else if (dir_bit == VBTN_DOWN)
    {
        rc.x0 = (uint16_t)(cx - a); rc.y0 = (uint16_t)(cy + a);
        rc.x1 = (uint16_t)(cx + a); rc.y1 = (uint16_t)(cy + l);
        sym = "v";
    }
    else if (dir_bit == VBTN_LEFT)
    {
        rc.x0 = (uint16_t)(cx - l); rc.y0 = (uint16_t)(cy - a);
        rc.x1 = (uint16_t)(cx - a); rc.y1 = (uint16_t)(cy + a);
        sym = "<";
    }
    else
    {
        rc.x0 = (uint16_t)(cx + a); rc.y0 = (uint16_t)(cy - a);
        rc.x1 = (uint16_t)(cx + l); rc.y1 = (uint16_t)(cy + a);
        sym = ">";
    }
    vpad_draw_box_btn(&rc, sym, bg, bdr, fg, (s_vp.dpad_arm >= 26) ? 24U : 16U);
}

static void vpad_draw_round_btn(const vrect_t *r, const char *label, uint16_t bg, uint16_t bdr, uint16_t fg, uint8_t fsize)
{
    uint16_t cx = (uint16_t)((r->x0 + r->x1) / 2U);
    uint16_t cy = (uint16_t)((r->y0 + r->y1) / 2U);
    uint16_t rad = (uint16_t)((r->x1 - r->x0) / 2U);
    uint16_t tw = (uint16_t)(strlen(label) * (fsize / 2U));

    lcd_fill_circle(cx, cy, rad, bg);
    lcd_draw_circle(cx, cy, (uint8_t)rad, bdr);
    if (rad > 16U)
    {
        lcd_draw_circle(cx, cy, (uint8_t)(rad - 1U), bdr);
    }
    lcd_show_string((uint16_t)(cx - tw / 2U), (uint16_t)(cy - fsize / 2U),
                    (uint16_t)(tw + 4U), fsize, fsize, (char *)label, fg);
}

static void vpad_draw_single_control(uint16_t bit, uint8_t active)
{
    if (!s_vp.enabled) return;

    switch (bit)
    {
        case VBTN_UP:
        case VBTN_DOWN:
        case VBTN_LEFT:
        case VBTN_RIGHT:
            vpad_draw_dpad_arm(bit, active);
            break;
        case VBTN_A:
            vpad_draw_round_btn(&s_vp.rc_a, "A",
                                active ? VPAD_COL_A_ACT : VPAD_COL_A_IDLE,
                                active ? VPAD_COL_TEXT_SOFT : 0xB308, VPAD_COL_TEXT_SOFT, (s_vp.left_w >= 120U) ? 24 : 16);
            break;
        case VBTN_B:
            vpad_draw_round_btn(&s_vp.rc_b, "B",
                                active ? VPAD_COL_B_ACT : VPAD_COL_B_IDLE,
                                active ? VPAD_COL_TEXT_SOFT : 0xB460, active ? BLACK : VPAD_COL_TEXT_SOFT, (s_vp.left_w >= 120U) ? 24 : 16);
            break;
        case VBTN_TA:
            vpad_draw_box_btn(&s_vp.rc_ta, "TA",
                              active ? VPAD_COL_TURBO_ACT : VPAD_COL_TURBO_IDLE,
                              active ? VPAD_COL_TEXT_SOFT : 0x3B92, active ? BLACK : 0x76DF, s_vp.fsize);
            break;
        case VBTN_TB:
            vpad_draw_box_btn(&s_vp.rc_tb, "TB",
                              active ? VPAD_COL_TURBO_ACT : VPAD_COL_TURBO_IDLE,
                              active ? VPAD_COL_TEXT_SOFT : 0x3B92, active ? BLACK : 0x76DF, s_vp.fsize);
            break;
        case VBTN_AB:
            vpad_draw_box_btn(&s_vp.rc_ab, "A + B",
                              active ? VPAD_COL_AB_ACT : VPAD_COL_AB_IDLE,
                              active ? VPAD_COL_TEXT_SOFT : 0x6B4D, active ? BLACK : 0xDF00, s_vp.fsize);
            break;
        case VBTN_SELECT:
            vpad_draw_box_btn(&s_vp.rc_select, (s_vp.rc_select.x1 - s_vp.rc_select.x0 >= 76U) ? "SELECT" : "SEL",
                              active ? VPAD_COL_DPAD_ACT : VPAD_COL_BTN_IDLE,
                              active ? VPAD_COL_TEXT_SOFT : VPAD_COL_BTN_BDR,
                              active ? BLACK : VPAD_COL_TEXT_SOFT, s_vp.fsize);
            break;
        case VBTN_START:
            vpad_draw_box_btn(&s_vp.rc_start, (s_vp.rc_start.x1 - s_vp.rc_start.x0 >= 76U) ? "START" : "STA",
                              active ? VPAD_COL_DPAD_ACT : VPAD_COL_BTN_IDLE,
                              active ? VPAD_COL_TEXT_SOFT : VPAD_COL_BTN_BDR,
                              active ? BLACK : 0x672C, s_vp.fsize);
            break;
        case VBTN_VOL:
            vpad_draw_vol_btn(active);
            break;
        case VBTN_DMODE:
            vpad_draw_dmode_btn(active);
            break;
        case VBTN_EXIT:
            vpad_draw_box_btn(&s_vp.rc_exit,
                              (g_nes_font_avail && s_vp.fsize == 16U) ? "\xCD\xCB\xB3\xF6" : ((s_vp.left_w >= 100U) ? "EXIT" : "ESC"),
                              active ? RED : VPAD_COL_EXIT_IDLE,
                              active ? VPAD_COL_TEXT_SOFT : 0x8904, VPAD_COL_TEXT_SOFT, s_vp.fsize);
            break;
        default:
            break;
    }
}

static void vpad_setup_and_draw(void)
{
    static const uint16_t all_bits[14] = {
        VBTN_EXIT, VBTN_VOL, VBTN_DMODE, VBTN_UP, VBTN_DOWN, VBTN_LEFT, VBTN_RIGHT,
        VBTN_SELECT, VBTN_START, VBTN_TB, VBTN_TA, VBTN_B, VBTN_A, VBTN_AB
    };
    uint8_t i;

    memset(&s_vp, 0, sizeof(s_vp));
    s_vpad_vis_mask = 0;
    s_cached_npts   = 0;

    if (lcddev.width == 480U && lcddev.height >= 750U)
    {
        /* =====================================================================
         * Primary Eye-Comfort Target: 480x800 Native Portrait (4.3" NT35510 0x5510)
         * - Game Viewport  : 256x240 UNSCALED 1:1 NATIVE ASPECT RATIO (x=112..367, y=104..343)
         *                    Zero scaling, zero cropping, full 60FPS silky-smooth output!
         * - Controller Deck: 480x360 (y = 440..799, GameBoy-style bottom deck with
         *                    196x196 / 23mm D-Pad & 84px round B/A buttons!)
         * ===================================================================== */
        s_scale_mode       = 0;     /* 1:1 Unscaled native 256x240 (16:15 original ratio!) */
        s_win_w            = 256;
        s_win_h            = 240;
        s_nes_xoff         = 0;     /* Zero horizontal crop: full 256x240 native pixels */
        s_scr_xoff         = (uint16_t)((lcddev.width - s_win_w) / 2U); /* 112 */
        s_nes_yoff         = 104;

        s_vp.enabled       = 1;
        s_vp.portrait_deck = 1;
        s_vp.deck_y        = 440;
        s_vp.left_w        = 240;
        s_vp.right_x       = 240;
        s_vp.fsize         = 16;

        /* Top Utility Row of Bottom Deck (y = 452..492): 5 buttons across 480px */
        s_vp.rc_exit       = (vrect_t){   6, 452,  79, 492 };
        s_vp.rc_vol        = (vrect_t){  85, 452, 168, 492 };
        s_vp.rc_dmode      = (vrect_t){ 174, 452, 285, 492 };
        s_vp.rc_select     = (vrect_t){ 291, 452, 380, 492 };
        s_vp.rc_start      = (vrect_t){ 386, 452, 473, 492 };

        /* Giant 196x196 px (23mm x 23mm, 64px wide arms) Anti-Mispress Cross D-Pad */
        s_vp.dpad_cx       = 112;
        s_vp.dpad_cy       = 646;
        s_vp.dpad_arm      = 32;
        s_vp.dpad_len      = 98;
        s_vp.dpad_dead     = 23;
        s_vp.dpad_hit_r    = 120;

        /* Bottom-Right Arcade Cluster (x = 240..479, 240px spacious width!) */
        s_vp.rc_tb         = (vrect_t){ 266, 516, 357, 564 };
        s_vp.rc_ta         = (vrect_t){ 375, 516, 466, 564 };
        s_vp.rc_b          = (vrect_t){ 262, 626, 345, 709 };  /* 84x84 (9.8mm) round B */
        s_vp.rc_a          = (vrect_t){ 382, 586, 465, 669 };  /* 84x84 (9.8mm) round A */
        s_vp.rc_ab         = (vrect_t){ 274, 730, 466, 778 };  /* Wide 193x49 [A + B] bar */
    }
    else if (lcddev.width >= 700U && lcddev.height >= 480U)
    {
        /* =====================================================================
         * Primary Target: 800x480 Capacitive Screen (4.3" NT35510/ILI9806, 7" SSD1963)
         * - Left Grip      : 192x480 (x = 0..191) -> Full-size 184x184 (21.5mm) Nintendo D-Pad!
         * - Center Viewport: 448x480 (Full 256x240 uncropped @ 1.75x_H x 2x_V, x = 192..639)
         * - Right Grip     : 160x480 (x = 640..799) -> Large 78px (9.1mm) round (A)/(B) buttons!
         * ===================================================================== */
        s_scale_mode = 2;
        s_win_w      = 448;
        s_win_h      = 480;
        s_nes_xoff   = 0;
        s_scr_xoff   = 192;
        s_nes_yoff   = (uint16_t)((lcddev.height - s_win_h) / 2U);

        s_vp.enabled    = 1;
        s_vp.left_w     = s_scr_xoff;                              /* 192 */
        s_vp.right_x    = (uint16_t)(s_scr_xoff + s_win_w);        /* 640 */
        s_vp.fsize      = 16;

        /* Left Grip Top Utility Row (side-by-side EXIT + VOL) & 4W/8W Mode Switch */
        s_vp.rc_exit    = (vrect_t){ 8,  10, 91,  48 };
        s_vp.rc_vol     = (vrect_t){ 98, 10, 183, 48 };
        s_vp.rc_dmode   = (vrect_t){ 8,  56, 183, 92 };

        /* Full-Size 184x184 px (21.5mm x 21.5mm) Cross D-Pad with 60px (7.0mm) wide arms */
        s_vp.dpad_cx    = 96;
        s_vp.dpad_cy    = 298;
        s_vp.dpad_arm   = 30;
        s_vp.dpad_len   = 92;
        s_vp.dpad_dead  = 22;
        s_vp.dpad_hit_r = 116;

        /* Right Grip Controls (160px wide: x = 640..799) */
        {
            uint16_t rx = s_vp.right_x;
            uint16_t rw = (uint16_t)(lcddev.width - rx);           /* 160 */
            s_vp.rc_select = (vrect_t){ (uint16_t)(rx + 10U),          10,  (uint16_t)(rx + rw - 11U),     48  };
            s_vp.rc_start  = (vrect_t){ (uint16_t)(rx + 10U),          56,  (uint16_t)(rx + rw - 11U),     94  };

            /* Turbo B / Turbo A row */
            s_vp.rc_tb     = (vrect_t){ (uint16_t)(rx + 8U),           134, (uint16_t)(rx + rw / 2U - 4U), 188 };
            s_vp.rc_ta     = (vrect_t){ (uint16_t)(rx + rw / 2U + 4U), 134, (uint16_t)(rx + rw - 9U),      188 };

            /* Large 78x78 (9.1mm on 4.3" 5510) round arcade (A) & (B) buttons */
            s_vp.rc_a      = (vrect_t){ (uint16_t)(rx + rw - 86U),     208, (uint16_t)(rx + rw - 9U),      285 };
            s_vp.rc_b      = (vrect_t){ (uint16_t)(rx + 8U),           302, (uint16_t)(rx + 85U),          379 };

            /* Dedicated [A+B] thumb combo bar */
            s_vp.rc_ab     = (vrect_t){ (uint16_t)(rx + 10U),          404, (uint16_t)(rx + rw - 11U),     464 };
        }
    }
    else if (lcddev.width >= 480U && lcddev.height >= 320U && lcddev.width > lcddev.height)
    {
        /* 480x320 Landscape (3.5" ST7796 + GT1151 CTP): 256x240 center + 112px side grips */
        s_scale_mode = 0;
        s_win_w      = 256;
        s_win_h      = 240;
        s_nes_xoff   = 0;
        s_scr_xoff   = (uint16_t)((lcddev.width - s_win_w) / 2U);
        s_nes_yoff   = (uint16_t)((lcddev.height - s_win_h) / 2U);

        s_vp.enabled    = 1;
        s_vp.left_w     = s_scr_xoff;
        s_vp.right_x    = (uint16_t)(s_scr_xoff + s_win_w);
        s_vp.fsize      = 12;

        s_vp.rc_exit    = (vrect_t){ 4,  6,  52,  32 };
        s_vp.rc_vol     = (vrect_t){ 56, 6,  107, 32 };
        s_vp.rc_dmode   = (vrect_t){ 4,  38, 107, 64 };

        s_vp.dpad_cx    = (int16_t)(s_vp.left_w / 2U);
        s_vp.dpad_cy    = 200;
        s_vp.dpad_arm   = 18;
        s_vp.dpad_len   = 52;
        s_vp.dpad_dead  = 14;
        s_vp.dpad_hit_r = 74;

        {
            uint16_t rx = s_vp.right_x;
            uint16_t rw = (uint16_t)(lcddev.width - rx);
            s_vp.rc_select = (vrect_t){ (uint16_t)(rx + 6U), 8,  (uint16_t)(rx + rw - 7U), 36 };
            s_vp.rc_start  = (vrect_t){ (uint16_t)(rx + 6U), 42, (uint16_t)(rx + rw - 7U), 70 };
            s_vp.rc_tb     = (vrect_t){ (uint16_t)(rx + 6U), 104, (uint16_t)(rx + rw / 2U - 3U), 138 };
            s_vp.rc_ta     = (vrect_t){ (uint16_t)(rx + rw / 2U + 3U), 104, (uint16_t)(rx + rw - 7U), 138 };
            s_vp.rc_b      = (vrect_t){ (uint16_t)(rx + 6U), 196, (uint16_t)(rx + 53U), 243 };
            s_vp.rc_a      = (vrect_t){ (uint16_t)(rx + rw - 54U), 158, (uint16_t)(rx + rw - 7U), 205 };
            s_vp.rc_ab     = (vrect_t){ (uint16_t)(rx + 10U), 266, (uint16_t)(rx + rw - 11U), 304 };
        }
    }
    else
    {
        /* Compact 320x240 screen fallback */
        s_scale_mode = 0;
        s_win_w      = (lcddev.width >= 256U) ? 256U : 240U;
        s_win_h      = 240U;
        s_nes_xoff   = (uint16_t)((256U - s_win_w) / 2U);
        s_scr_xoff   = (uint16_t)((lcddev.width - s_win_w) / 2U);
        s_nes_yoff   = (uint16_t)((lcddev.height - s_win_h) / 2U);
        s_vp.enabled = 0;
    }

    lcd_clear(BLACK);
    if (!s_vp.enabled)
    {
        return;
    }

    if (s_vp.portrait_deck)
    {
        /* Upper retro GameBoy CRT bezel around native 1:1 256x240 viewport + Bottom 480x360 controller deck */
        char top_info[64];
        const char *aud_tag = (g_audio_codec_type == AUDIO_CODEC_WM8978) ? "WM8978G"
                            : ((g_audio_codec_type == AUDIO_CODEC_ES8388) ? "ES8388" : "MUTE");
        uint16_t bz_x0 = (uint16_t)(s_scr_xoff - 20U);
        uint16_t bz_y0 = (uint16_t)(s_nes_yoff - 22U);
        uint16_t bz_x1 = (uint16_t)(s_scr_xoff + s_win_w + 19U);
        uint16_t bz_y1 = (uint16_t)(s_nes_yoff + s_win_h + 29U);

        /* Subtle dark ambient surround above controller deck */
        lcd_fill(0, 0, (uint16_t)(lcddev.width - 1U), (uint16_t)(s_vp.deck_y - 1U), 0x0841U);
        snprintf(top_info, sizeof(top_info), "MAP:%03d   AUDIO:%s   1:1 NATIVE 256x240 (60FPS)", MapperNo, aud_tag);
        lcd_show_string(72, 26, (uint16_t)(lcddev.width - 80U), 12, 12, top_info, 0x7BEF);

        /* Matte dark GameBoy screen bezel framing the unscaled 256x240 CRT window */
        lcd_fill(bz_x0, bz_y0, bz_x1, bz_y1, 0x10A2U);
        lcd_draw_rectangle(bz_x0, bz_y0, bz_x1, bz_y1, 0x39E7U);
        lcd_fill(s_scr_xoff, s_nes_yoff, (uint16_t)(s_scr_xoff + s_win_w - 1U),
                 (uint16_t)(s_nes_yoff + s_win_h - 1U), BLACK);
        lcd_draw_rectangle((uint16_t)(s_scr_xoff - 1U), (uint16_t)(s_nes_yoff - 1U),
                           (uint16_t)(s_scr_xoff + s_win_w), (uint16_t)(s_nes_yoff + s_win_h), 0x2945U);
        lcd_show_string((uint16_t)(s_scr_xoff + 44U), (uint16_t)(s_nes_yoff + s_win_h + 9U),
                        200, 12, 12, "NINTENDO FAMICOM  1:1", 0x632CU);

        lcd_fill(0, s_vp.deck_y, (uint16_t)(lcddev.width - 1U), (uint16_t)(lcddev.height - 1U), VPAD_COL_GRIP_BG);
        lcd_draw_line(0, s_vp.deck_y, (uint16_t)(lcddev.width - 1U), s_vp.deck_y, VPAD_COL_DIVIDER);
    }
    else
    {
        /* Paint Left & Right Handheld Controller Grips (Landscape) */
        lcd_fill(0, 0, (uint16_t)(s_vp.left_w - 1U), (uint16_t)(lcddev.height - 1U), VPAD_COL_GRIP_BG);
        lcd_fill(s_vp.right_x, 0, (uint16_t)(lcddev.width - 1U), (uint16_t)(lcddev.height - 1U), VPAD_COL_GRIP_BG);
        lcd_draw_line((uint16_t)(s_vp.left_w - 1U), 0, (uint16_t)(s_vp.left_w - 1U), (uint16_t)(lcddev.height - 1U), VPAD_COL_DIVIDER);
        lcd_draw_line(s_vp.right_x, 0, s_vp.right_x, (uint16_t)(lcddev.height - 1U), VPAD_COL_DIVIDER);

        if (s_vp.left_w >= 150U)
        {
            char badge[28];
            snprintf(badge, sizeof(badge), "MAP:%03d  %s", MapperNo, (tp_dev.touchtype & 0x80U) ? "5PT MULTI-TOUCH" : "TOUCH");
            lcd_show_string(14, 108, (uint16_t)(s_vp.left_w - 20U), 12, 12, badge, 0x8430);
            lcd_show_string((uint16_t)(s_vp.right_x + 20U), 108, 128, 12, 12, "ARCADE ACTION PAD", 0x8430);
        }
    }

    /* Draw D-Pad center pivot hub & optional 8-Way outer diagonal corner guides */
    lcd_fill((uint16_t)(s_vp.dpad_cx - s_vp.dpad_arm), (uint16_t)(s_vp.dpad_cy - s_vp.dpad_arm),
             (uint16_t)(s_vp.dpad_cx + s_vp.dpad_arm), (uint16_t)(s_vp.dpad_cy + s_vp.dpad_arm), VPAD_COL_DPAD_IDLE);
    lcd_draw_circle((uint16_t)s_vp.dpad_cx, (uint16_t)s_vp.dpad_cy, (uint8_t)(s_vp.dpad_arm / 2), VPAD_COL_DPAD_BDR);
    vpad_draw_dpad_corner_marks();

    /* Draw all 14 virtual gamepad controls in initial idle state */
    for (i = 0; i < 14U; i++)
    {
        vpad_draw_single_control(all_bits[i], 0);
    }
}

/**
 * @brief   60Hz Zero-Blocking 5-Point Capacitive Multi-Touch Scanner
 *          Eliminates ALIENTEK's 10-frame (166ms) throttle and FT5206's 4ms delay_ms() stall!
 */
static uint8_t nes_touch_fast_poll(vpoint_t *out_pts)
{
    uint8_t i;

    if (tp_dev.touchtype & 0x80U)   /* Capacitive Multi-Touch (GT9xxx or FT5206/CST340) */
    {
        if (tp_dev.scan == gt9xxx_scan)
        {
            uint8_t status = 0;
            gt9xxx_rd_reg(GT9XXX_GSTID_REG, &status, 1);

            if (status & 0x80U)
            {
                uint8_t zero = 0;
                uint8_t raw_cnt = (uint8_t)(status & 0x0FU);
                gt9xxx_wr_reg(GT9XXX_GSTID_REG, &zero, 1);

                if (raw_cnt == 0U || raw_cnt > 5U)
                {
                    s_cached_npts = 0;
                }
                else
                {
                    /* Single contiguous I2C burst read for all active GT9xxx touch points (<0.42ms!) */
                    uint8_t burst[36];
                    uint8_t burst_len = (uint8_t)((raw_cnt - 1U) * 8U + 4U);
                    uint8_t valid = 0;

                    gt9xxx_rd_reg(GT9XXX_TP1_REG, burst, burst_len);

                    for (i = 0; i < raw_cnt; i++)
                    {
                        const uint8_t *buf = &burst[i * 8U];
                        uint16_t rx = (uint16_t)(((uint16_t)buf[1] << 8) | buf[0]);
                        uint16_t ry = (uint16_t)(((uint16_t)buf[3] << 8) | buf[2]);
                        uint16_t lx, ly;

                        if (lcddev.id == 0x5510 || lcddev.id == 0x9806 || lcddev.id == 0x7796)
                        {
                            if (tp_dev.touchtype & 0x01U)
                            {
                                /* Clamp ry==0 right-bezel edge on 800x480 NT35510 so 800-0 doesn't drop */
                                if (ry > lcddev.width || rx > lcddev.height) continue;
                                lx = (ry == 0U) ? (uint16_t)(lcddev.width - 1U) : (uint16_t)(lcddev.width - ry);
                                ly = (rx >= lcddev.height) ? (uint16_t)(lcddev.height - 1U) : rx;
                            }
                            else
                            {
                                /* Clamp right/bottom edge on 480x800 Portrait NT35510 */
                                if (rx > lcddev.width || ry > lcddev.height) continue;
                                lx = (rx >= lcddev.width)  ? (uint16_t)(lcddev.width - 1U)  : rx;
                                ly = (ry >= lcddev.height) ? (uint16_t)(lcddev.height - 1U) : ry;
                            }
                        }
                        else
                        {
                            if (tp_dev.touchtype & 0x01U)
                            {
                                lx = rx;
                                ly = ry;
                            }
                            else
                            {
                                if (ry > lcddev.width) continue;
                                lx = (ry == 0U) ? (uint16_t)(lcddev.width - 1U) : (uint16_t)(lcddev.width - ry);
                                ly = rx;
                            }
                        }

                        if (lx < lcddev.width && ly < lcddev.height)
                        {
                            s_cached_pts[valid].x = lx;
                            s_cached_pts[valid].y = ly;
                            valid++;
                        }
                    }
                    s_cached_npts = valid;
                }
            }
            /* If (status & 0x80) == 0, GT9xxx is between internal 10ms scans: retain s_cached_pts! */
        }
        else
        {
            /* FT5206 / FT5426 / CST340 (7" 800x480 SSD1963 CTP) — zero delay_ms(4)! */
            uint8_t sta = 0;
            uint8_t raw_cnt;
            ft5206_rd_reg(FT5206_REG_NUM_FINGER, &sta, 1);
            raw_cnt = (uint8_t)(sta & 0x0FU);

            if (raw_cnt == 0U || raw_cnt > 5U)
            {
                s_cached_npts = 0;
            }
            else
            {
                uint8_t valid = 0;
                for (i = 0; i < raw_cnt; i++)
                {
                    uint8_t  buf[4];
                    uint16_t lx, ly;
                    ft5206_rd_reg((uint16_t)(FT5206_TP1_REG + (uint16_t)i * 6U), buf, 4);

                    /* Accept both Put-Down (00b) and Contact (10b); reject Lift-Up (01b) / None (11b) */
                    if ((buf[0] & 0x40U) != 0U)
                    {
                        continue;
                    }

                    if (tp_dev.touchtype & 0x01U)
                    {
                        ly = (uint16_t)(((uint16_t)(buf[0] & 0x0FU) << 8) | buf[1]);
                        lx = (uint16_t)(((uint16_t)(buf[2] & 0x0FU) << 8) | buf[3]);
                    }
                    else
                    {
                        lx = (uint16_t)(lcddev.width - (((uint16_t)(buf[0] & 0x0FU) << 8) | buf[1]));
                        ly = (uint16_t)(((uint16_t)(buf[2] & 0x0FU) << 8) | buf[3]);
                    }

                    if (lx < lcddev.width && ly < lcddev.height)
                    {
                        s_cached_pts[valid].x = lx;
                        s_cached_pts[valid].y = ly;
                        valid++;
                    }
                }
                s_cached_npts = valid;
            }
        }

        for (i = 0; i < s_cached_npts; i++)
        {
            out_pts[i] = s_cached_pts[i];
        }
        return s_cached_npts;
    }
    else
    {
        /* Resistive screen fallback: check T_PEN GPIO (<0.1us) before SPI ADC read */
        if (T_PEN == 0)
        {
            tp_dev.scan(0);
            if ((tp_dev.sta & TP_PRES_DOWN) && tp_dev.x[0] < lcddev.width && tp_dev.y[0] < lcddev.height)
            {
                out_pts[0].x = tp_dev.x[0];
                out_pts[0].y = tp_dev.y[0];
                return 1;
            }
        }
        return 0;
    }
}

static uint8_t vpad_poll_and_render(uint8_t *out_exit_req)
{
    static const uint16_t tracked_bits[14] = {
        VBTN_EXIT, VBTN_VOL, VBTN_DMODE, VBTN_UP, VBTN_DOWN, VBTN_LEFT, VBTN_RIGHT,
        VBTN_SELECT, VBTN_START, VBTN_TB, VBTN_TA, VBTN_B, VBTN_A, VBTN_AB
    };
    static uint8_t vol_prev_down   = 0;
    static uint8_t dmode_prev_down = 0;
    static uint8_t exit_hold_cnt   = 0;
    vpoint_t pts[5];
    uint8_t  npts;
    uint8_t  i;
    uint16_t vis_mask = 0;
    uint8_t  pad_bits = 0;
    uint16_t diff;
    uint8_t  dmode_toggled = 0;
    uint8_t  turbo_on = (uint8_t)((g_nes_framecnt >> 1) & 1U); /* ~15Hz arcade auto-fire */

    if (!s_vp.enabled)
    {
        return 0;
    }

    npts = nes_touch_fast_poll(pts);

    for (i = 0; i < npts; i++)
    {
        uint16_t tx = pts[i].x;
        uint16_t ty = pts[i].y;
        int16_t  dx = (int16_t)tx - s_vp.dpad_cx;
        int16_t  dy = (int16_t)ty - s_vp.dpad_cy;
        int16_t  adx = (dx >= 0) ? dx : (int16_t)(-dx);
        int16_t  ady = (dy >= 0) ? dy : (int16_t)(-dy);

        /* 1. Utility Buttons: EXIT, VOL, 4W/8W Mode Switch, SELECT, START */
        if (s_vp.portrait_deck && ty < s_vp.deck_y)
        {
            continue; /* Ignore stray touches on the upper 480x480 game screen */
        }

        if (vrect_hit(&s_vp.rc_exit, tx, ty, 2U))
        {
            vis_mask |= VBTN_EXIT;
            continue;
        }
        if (vrect_hit(&s_vp.rc_vol, tx, ty, 2U))
        {
            vis_mask |= VBTN_VOL;
            continue;
        }
        if (vrect_hit(&s_vp.rc_dmode, tx, ty, 2U))
        {
            vis_mask |= VBTN_DMODE;
            continue;
        }
        if (vrect_hit(&s_vp.rc_select, tx, ty, 2U))
        {
            pad_bits |= NES_PAD_SELECT;
            vis_mask |= VBTN_SELECT;
            continue;
        }
        if (vrect_hit(&s_vp.rc_start, tx, ty, 2U))
        {
            pad_bits |= NES_PAD_START;
            vis_mask |= VBTN_START;
            continue;
        }

        /* 2. Giant Anti-Mispress Cross D-Pad (Left Zone) */
        if (tx < (uint16_t)(s_vp.left_w + 18U) &&
            (!s_vp.portrait_deck || ty >= (uint16_t)(s_vp.rc_exit.y1 + 4U)) &&
            adx <= s_vp.dpad_hit_r && ady <= s_vp.dpad_hit_r)
        {
            int16_t major = (adx >= ady) ? adx : ady;
            int16_t minor = (adx >= ady) ? ady : adx;

            if (major >= s_vp.dpad_dead)
            {
                uint8_t allow_diag = (!s_dpad_4way &&
                                      minor > (int16_t)(s_vp.dpad_arm + 4) &&
                                      (adx + ady) >= s_vp.dpad_len &&
                                      (int32_t)minor * 4 >= (int32_t)major * 3) ? 1U : 0U;

                if (allow_diag)
                {
                    if (dx < 0) { pad_bits |= NES_PAD_LEFT;  vis_mask |= VBTN_LEFT;  }
                    else        { pad_bits |= NES_PAD_RIGHT; vis_mask |= VBTN_RIGHT; }
                    if (dy < 0) { pad_bits |= NES_PAD_UP;    vis_mask |= VBTN_UP;    }
                    else        { pad_bits |= NES_PAD_DOWN;  vis_mask |= VBTN_DOWN;  }
                }
                else if (adx >= ady)
                {
                    if (dx < 0) { pad_bits |= NES_PAD_LEFT;  vis_mask |= VBTN_LEFT;  }
                    else        { pad_bits |= NES_PAD_RIGHT; vis_mask |= VBTN_RIGHT; }
                }
                else
                {
                    if (dy < 0) { pad_bits |= NES_PAD_UP;    vis_mask |= VBTN_UP;    }
                    else        { pad_bits |= NES_PAD_DOWN;  vis_mask |= VBTN_DOWN;  }
                }
            }
        }

        /* 3. Right Arcade Action Cluster: TB, TA, B, A (with thumb-bridge overlap), and A+B */
        if (tx >= (uint16_t)(s_vp.right_x - 16U))
        {
            if (vrect_hit(&s_vp.rc_tb, tx, ty, 4U))
            {
                vis_mask |= VBTN_TB;
                if (turbo_on) pad_bits |= NES_PAD_B;
            }
            if (vrect_hit(&s_vp.rc_ta, tx, ty, 4U))
            {
                vis_mask |= VBTN_TA;
                if (turbo_on) pad_bits |= NES_PAD_A;
            }
            if (vrect_hit(&s_vp.rc_b, tx, ty, 7U))
            {
                pad_bits |= NES_PAD_B;
                vis_mask |= VBTN_B;
            }
            if (vrect_hit(&s_vp.rc_a, tx, ty, 7U))
            {
                pad_bits |= NES_PAD_A;
                vis_mask |= VBTN_A;
            }
            if (vrect_hit(&s_vp.rc_ab, tx, ty, 4U))
            {
                pad_bits |= (uint8_t)(NES_PAD_A | NES_PAD_B);
                vis_mask |= VBTN_AB;
            }
        }
    }

    /* Handle VOL button rising edge (diff block below opens full NT35510 window and redraws it) */
    if ((vis_mask & VBTN_VOL) && !vol_prev_down)
    {
        if (es8388set.mvol == 0)       es8388set.mvol = 6;
        else if (es8388set.mvol < 12)  es8388set.mvol = 12;
        else if (es8388set.mvol < 18)  es8388set.mvol = 18;
        else if (es8388set.mvol < 24)  es8388set.mvol = 24;
        else if (es8388set.mvol < 30)  es8388set.mvol = 30;
        else                           es8388set.mvol = 0;

        nes_audio_codec_vol_set(es8388set.mvol);
    }
    vol_prev_down = (vis_mask & VBTN_VOL) ? 1U : 0U;

    /* Handle 4-Way / 8-Way D-Pad Mode toggle rising edge */
    if ((vis_mask & VBTN_DMODE) && !dmode_prev_down)
    {
        s_dpad_4way   = (uint8_t)(!s_dpad_4way);
        dmode_toggled = 1U;
    }
    dmode_prev_down = (vis_mask & VBTN_DMODE) ? 1U : 0U;

    /* Handle EXIT button (2-frame ~33ms debounce) */
    if (vis_mask & VBTN_EXIT)
    {
        exit_hold_cnt++;
        if (exit_hold_cnt >= 2U)
        {
            exit_hold_cnt = 0;
            *out_exit_req = 1;
        }
    }
    else
    {
        exit_hold_cnt = 0;
    }

    /* Delta-only tactile button highlight redraw (<50us only when a button state flips!) */
    diff = (uint16_t)(vis_mask ^ s_vpad_vis_mask);
    if (diff != 0U || dmode_toggled)
    {
        lcd_set_window(0, 0, lcddev.width, lcddev.height);
        if (dmode_toggled)
        {
            vpad_draw_dpad_corner_marks();
        }
        for (i = 0; i < 14U; i++)
        {
            uint16_t bit = tracked_bits[i];
            if ((diff & bit) || (dmode_toggled && bit == VBTN_DMODE))
            {
                vpad_draw_single_control(bit, (vis_mask & bit) ? 1U : 0U);
            }
        }
        s_vpad_vis_mask = vis_mask;
    }

    return pad_bits;
}

/* =========================================================================================
 * 1. Dual-Tier Memory Allocator (SRAMIN + SRAMEX)
 * ========================================================================================= */

void *nes_port_malloc(size_t size, nes_mem_pool_t pool)
{
    uint8_t memx = (pool == NES_MEM_FAST) ? SRAMIN : SRAMEX;
    void *p = mymalloc(memx, (uint32_t)size);
    if (p == NULL && pool == NES_MEM_FAST)
    {
        p = mymalloc(SRAMEX, (uint32_t)size);
    }
    return p;
}

void nes_port_free(void *ptr, nes_mem_pool_t pool)
{
    (void)pool;
    if (ptr == NULL) return;

    if ((uintptr_t)ptr >= 0x68000000UL)
    {
        myfree(SRAMEX, ptr);
    }
    else
    {
        myfree(SRAMIN, ptr);
    }
}

/* =========================================================================================
 * 2. FSMC 8080 TFT-LCD Scanline Display Adapter
 * ========================================================================================= */

static void nes_apply_lcd_window(void)
{
    lcd_set_window(s_scr_xoff, s_nes_yoff, s_win_w, s_win_h);
    lcd_set_cursor(s_scr_xoff, s_nes_yoff);
    lcd_write_ram_prepare();
}

int nes_port_video_init(uint16_t nes_width, uint16_t nes_height)
{
    (void)nes_width;
    (void)nes_height;

    vpad_setup_and_draw();
    nes_apply_lcd_window();
    nes_fps_timer_start();
    return 0;
}

void nes_port_video_start_frame(void)
{
    /* Always lock FSMC GRAM window to center game viewport before streaming scanlines
     * (guarantees side-panel touch button highlight redraws never disturb game pixels!) */
    nes_apply_lcd_window();
}

void nes_port_draw_scanline(uint16_t line, const uint8_t *indexed_pixels_256, const uint16_t *palette_rgb565)
{
    static uint16_t s_rgb_line[256];
    volatile uint16_t * const lcd_ram = &LCD->LCD_RAM;
    uint16_t x;
    uint16_t sx = s_nes_xoff;
    uint16_t ex = (uint16_t)(256U - s_nes_xoff);
    (void)line;

    if (s_scale_mode == 2U)
    {
        /* 448x480 Uncropped Mode (256 -> 448 horizontal @ 14/8 = 1.75x, 240 -> 480 vertical @ 2x) */
        uint8_t row;
        for (x = 0; x < 256U; x += 4)
        {
            s_rgb_line[x + 0] = palette_rgb565[indexed_pixels_256[x + 0]];
            s_rgb_line[x + 1] = palette_rgb565[indexed_pixels_256[x + 1]];
            s_rgb_line[x + 2] = palette_rgb565[indexed_pixels_256[x + 2]];
            s_rgb_line[x + 3] = palette_rgb565[indexed_pixels_256[x + 3]];
        }
        for (row = 0; row < 2U; row++)
        {
            for (x = 0; x < 256U; x += 8)
            {
                uint16_t c;
                c = s_rgb_line[x + 0]; *lcd_ram = c; *lcd_ram = c;
                c = s_rgb_line[x + 1]; *lcd_ram = c; *lcd_ram = c;
                c = s_rgb_line[x + 2]; *lcd_ram = c; *lcd_ram = c;
                c = s_rgb_line[x + 3]; *lcd_ram = c;
                c = s_rgb_line[x + 4]; *lcd_ram = c; *lcd_ram = c;
                c = s_rgb_line[x + 5]; *lcd_ram = c; *lcd_ram = c;
                c = s_rgb_line[x + 6]; *lcd_ram = c; *lcd_ram = c;
                c = s_rgb_line[x + 7]; *lcd_ram = c;
            }
        }
    }
    else if (s_scale_mode == 1U)
    {
        /* Pre-resolve RGB565 scanline once in internal SRAM, then burst 2x2 to NT35510 FSMC */
        for (x = sx; x < ex; x += 4)
        {
            s_rgb_line[x + 0] = palette_rgb565[indexed_pixels_256[x + 0]];
            s_rgb_line[x + 1] = palette_rgb565[indexed_pixels_256[x + 1]];
            s_rgb_line[x + 2] = palette_rgb565[indexed_pixels_256[x + 2]];
            s_rgb_line[x + 3] = palette_rgb565[indexed_pixels_256[x + 3]];
        }
        for (x = sx; x < ex; x += 8)
        {
            uint16_t c;
            c = s_rgb_line[x + 0]; *lcd_ram = c; *lcd_ram = c;
            c = s_rgb_line[x + 1]; *lcd_ram = c; *lcd_ram = c;
            c = s_rgb_line[x + 2]; *lcd_ram = c; *lcd_ram = c;
            c = s_rgb_line[x + 3]; *lcd_ram = c; *lcd_ram = c;
            c = s_rgb_line[x + 4]; *lcd_ram = c; *lcd_ram = c;
            c = s_rgb_line[x + 5]; *lcd_ram = c; *lcd_ram = c;
            c = s_rgb_line[x + 6]; *lcd_ram = c; *lcd_ram = c;
            c = s_rgb_line[x + 7]; *lcd_ram = c; *lcd_ram = c;
        }
        for (x = sx; x < ex; x += 8)
        {
            uint16_t c;
            c = s_rgb_line[x + 0]; *lcd_ram = c; *lcd_ram = c;
            c = s_rgb_line[x + 1]; *lcd_ram = c; *lcd_ram = c;
            c = s_rgb_line[x + 2]; *lcd_ram = c; *lcd_ram = c;
            c = s_rgb_line[x + 3]; *lcd_ram = c; *lcd_ram = c;
            c = s_rgb_line[x + 4]; *lcd_ram = c; *lcd_ram = c;
            c = s_rgb_line[x + 5]; *lcd_ram = c; *lcd_ram = c;
            c = s_rgb_line[x + 6]; *lcd_ram = c; *lcd_ram = c;
            c = s_rgb_line[x + 7]; *lcd_ram = c; *lcd_ram = c;
        }
    }
    else
    {
        for (x = sx; x < ex; x += 16)
        {
            LCD->LCD_RAM = palette_rgb565[indexed_pixels_256[x + 0]];
            LCD->LCD_RAM = palette_rgb565[indexed_pixels_256[x + 1]];
            LCD->LCD_RAM = palette_rgb565[indexed_pixels_256[x + 2]];
            LCD->LCD_RAM = palette_rgb565[indexed_pixels_256[x + 3]];
            LCD->LCD_RAM = palette_rgb565[indexed_pixels_256[x + 4]];
            LCD->LCD_RAM = palette_rgb565[indexed_pixels_256[x + 5]];
            LCD->LCD_RAM = palette_rgb565[indexed_pixels_256[x + 6]];
            LCD->LCD_RAM = palette_rgb565[indexed_pixels_256[x + 7]];
            LCD->LCD_RAM = palette_rgb565[indexed_pixels_256[x + 8]];
            LCD->LCD_RAM = palette_rgb565[indexed_pixels_256[x + 9]];
            LCD->LCD_RAM = palette_rgb565[indexed_pixels_256[x + 10]];
            LCD->LCD_RAM = palette_rgb565[indexed_pixels_256[x + 11]];
            LCD->LCD_RAM = palette_rgb565[indexed_pixels_256[x + 12]];
            LCD->LCD_RAM = palette_rgb565[indexed_pixels_256[x + 13]];
            LCD->LCD_RAM = palette_rgb565[indexed_pixels_256[x + 14]];
            LCD->LCD_RAM = palette_rgb565[indexed_pixels_256[x + 15]];
        }
    }
}

void nes_port_video_end_frame(void)
{
}

void nes_port_video_deinit(void)
{
    nes_fps_timer_stop();
    lcd_set_window(0, 0, lcddev.width, lcddev.height);
}

/* =========================================================================================
 * 3. Dual-Codec (WM8978G / ES8388) + I2S2 Double-Buffered DMA Audio & WFI Pacing
 * ========================================================================================= */

uint8_t g_audio_codec_type = AUDIO_CODEC_NONE;

void nes_audio_codec_vol_set(uint8_t vol_0_30)
{
    if (g_audio_codec_type == AUDIO_CODEC_WM8978)
    {
        wm8978_vol_set_0_30(vol_0_30);
    }
    else if (g_audio_codec_type == AUDIO_CODEC_ES8388)
    {
        es8388_vol_set(vol_0_30);
    }
}

#if NES_ENABLE_SOUND
static void nes_i2s_dma_irq_cb(void)
{
    s_dma_free_idx = (I2S_TX_DMASx->CR & (1UL << 19)) ? 0U : 1U;
    s_dma_tx_done  = 1U;
}

int nes_port_audio_init(uint32_t sample_rate, uint16_t samples_per_frame)
{
    s_i2s_buf0 = (int16_t *)mymalloc(SRAMIN, (uint32_t)samples_per_frame * 4U);
    s_i2s_buf1 = (int16_t *)mymalloc(SRAMIN, (uint32_t)samples_per_frame * 4U);
    if (!s_i2s_buf0 || !s_i2s_buf1)
    {
        myfree(SRAMIN, s_i2s_buf0); s_i2s_buf0 = NULL;
        myfree(SRAMIN, s_i2s_buf1); s_i2s_buf1 = NULL;
        return -1;
    }

    memset(s_i2s_buf0, 0, (size_t)samples_per_frame * 4U);
    memset(s_i2s_buf1, 0, (size_t)samples_per_frame * 4U);

    s_dma_tx_done  = 0;
    s_dma_free_idx = 0;

    if (g_audio_codec_type == AUDIO_CODEC_WM8978)
    {
        wm8978_adda_cfg(1, 0);          /* Enable DAC, disable ADC */
        wm8978_input_cfg(0, 0, 0);      /* Mute MIC/LINEIN/AUX */
        wm8978_output_cfg(1, 0);        /* Route DAC -> LMIX/RMIX */
        wm8978_i2s_cfg(2, 0);           /* Philips I2S standard, 16-bit */
        wm8978_vol_set_0_30(es8388set.mvol);
    }
    else if (g_audio_codec_type == AUDIO_CODEC_ES8388)
    {
        es8388_vol_set(es8388set.mvol);
        es8388_input_cfg(0);
        es8388_output_cfg(1, 1);
        es8388_adda_cfg(1, 0);
        es8388_i2s_cfg(0, 3);
    }

    i2s_init(0, 2, 0, 1);
    i2s_samplerate_set(sample_rate);
    i2s_tx_dma_init((uint8_t *)s_i2s_buf0, (uint8_t *)s_i2s_buf1, (uint16_t)(2U * samples_per_frame));
    i2s_tx_callback = nes_i2s_dma_irq_cb;
    i2s_play_start();
    return 0;
}

void nes_port_audio_output(const int16_t *mono_samples, uint16_t count)
{
    int16_t *dst;
    uint16_t i;
    uint32_t guard = 0;

    if (!s_i2s_buf0 || !s_i2s_buf1) return;

    while (!s_dma_tx_done && guard < 30000U)
    {
        __WFI();
        guard++;
    }
    s_dma_tx_done = 0;

    dst = (s_dma_free_idx == 0U) ? s_i2s_buf0 : s_i2s_buf1;
    for (i = 0; i < count; i++)
    {
        int16_t s        = mono_samples[i];
        dst[2U * i]      = s;
        dst[2U * i + 1U] = s;
    }
}

void nes_port_audio_deinit(void)
{
    i2s_play_stop();
    i2s_tx_callback = NULL;
    nes_audio_codec_vol_set(0);
    if (g_audio_codec_type == AUDIO_CODEC_WM8978)
    {
        wm8978_adda_cfg(0, 0);
        wm8978_output_cfg(0, 0);
    }

    myfree(SRAMIN, s_i2s_buf0); s_i2s_buf0 = NULL;
    myfree(SRAMIN, s_i2s_buf1); s_i2s_buf1 = NULL;
}
#endif /* NES_ENABLE_SOUND */

void nes_port_frame_sync(void)
{
    /* Master 60Hz timing is locked to PLLI2S I2S2 DMA double-buffer transfer */
}

/* =========================================================================================
 * 4. Multi-Source Input Fusion (Capacitive Multi-Touch Virtual Gamepad + USB HID + Keys)
 * ========================================================================================= */

void nes_port_input_poll(uint8_t *pad1, uint8_t *pad2, uint8_t *exit_req)
{
    static uint8_t wkup_hold_frames = 0;
    uint8_t p1 = 0;
    uint8_t p2 = 0;
    uint8_t touch_exit = 0;

    /* 1. Poll 60Hz Multi-Touch Capacitive Virtual Gamepad */
    p1 |= vpad_poll_and_render(&touch_exit);
    if (touch_exit)
    {
        *pad1 = 0;
        *pad2 = 0;
        *exit_req = 1;
        return;
    }

    /* 2. Poll USB OTG_FS Host HID (USB Gamepad or USB Keyboard) */
    while ((usbx.bDeviceState & 0xC0U) == 0x40U)
    {
        usbapp_pulling();
    }
    usbapp_pulling();

    if (usbx.hdevclass == 4)        /* USB Gamepad */
    {
        p1 |= fcpad.ctrlval;
    }
    else if (usbx.hdevclass == 3)   /* USB Keyboard (2 Players + Turbo A/B) */
    {
        KEYBRD_FCPAD_Decode(NULL, 0);
        p1 |= fcpad.ctrlval;
        p2 |= fcpad1.ctrlval;
    }

    /* 3. Physical On-Board Buttons (simultaneously active alongside Touch & USB!) */
    if (KEY0 == 0) p1 |= NES_PAD_A;
    if (KEY2 == 0) p1 |= NES_PAD_B;
    if (KEY1 == 0) p1 |= NES_PAD_START;

    *pad1 = p1;
    *pad2 = p2;

    /* 4. WK_UP Smart Dual Action: Hold >= 24 frames (~0.4s) to exit, short click to cycle volume */
    if (WK_UP == 1)
    {
        if (wkup_hold_frames < 250) wkup_hold_frames++;
        if (wkup_hold_frames == 24)
        {
            wkup_hold_frames = 250;
            *exit_req = 1;
            return;
        }
    }
    else
    {
        if (wkup_hold_frames > 0 && wkup_hold_frames < 24)
        {
            if (es8388set.mvol == 0)       es8388set.mvol = 6;
            else if (es8388set.mvol < 12)  es8388set.mvol = 12;
            else if (es8388set.mvol < 18)  es8388set.mvol = 18;
            else if (es8388set.mvol < 24)  es8388set.mvol = 24;
            else if (es8388set.mvol < 30)  es8388set.mvol = 30;
            else                           es8388set.mvol = 0;

            nes_audio_codec_vol_set(es8388set.mvol);
            if (s_vp.enabled)
            {
                lcd_set_window(0, 0, lcddev.width, lcddev.height);
                vpad_draw_vol_btn(0);
            }
        }
        wkup_hold_frames = 0;
    }

    /* 5. Non-blocking TPAD Touch Return Key */
    if (nes_tpad_fast_poll())
    {
        *exit_req = 1;
        return;
    }

    *exit_req = 0;
}

/* =========================================================================================
 * 5. FatFs Buffered ROM Loader & UART Logger
 * ========================================================================================= */

#if NES_ENABLE_FILESYSTEM
int nes_port_file_load(const char *path, uint8_t **out_data, uint32_t *out_size)
{
    FIL     *fp;
    uint8_t *chunk;
    uint8_t *rom_buf;
    uint32_t total = 0;
    UINT     br    = 0;

    chunk = (uint8_t *)mymalloc(SRAMIN, 1024U);
    fp    = (FIL *)    mymalloc(SRAMIN, sizeof(FIL));
    if (!chunk || !fp)
    {
        myfree(SRAMIN, chunk);
        myfree(SRAMIN, fp);
        return 1;
    }

    if (f_open(fp, path, FA_READ) != FR_OK || fp->obj.objsize <= 16U)
    {
        myfree(SRAMIN, chunk);
        myfree(SRAMIN, fp);
        return 2;
    }

    rom_buf = (uint8_t *)mymalloc(SRAMEX, fp->obj.objsize);
    if (!rom_buf)
    {
        f_close(fp);
        myfree(SRAMIN, chunk);
        myfree(SRAMIN, fp);
        return 1;
    }

    while (total < fp->obj.objsize)
    {
        if (f_read(fp, chunk, 1024U, &br) != FR_OK || br == 0)
        {
            f_close(fp);
            myfree(SRAMEX, rom_buf);
            myfree(SRAMIN, chunk);
            myfree(SRAMIN, fp);
            return 2;
        }
        memcpy(rom_buf + total, chunk, br);
        total += br;
    }

    f_close(fp);
    myfree(SRAMIN, chunk);
    myfree(SRAMIN, fp);

    *out_data = rom_buf;
    *out_size = total;
    return 0;
}

void nes_port_file_unload(uint8_t *data)
{
    if (data != NULL)
    {
        myfree(SRAMEX, data);
    }
}
#endif /* NES_ENABLE_FILESYSTEM */

void nes_port_log(const char *fmt, ...)
{
#if NES_ENABLE_LOG
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
#else
    (void)fmt;
#endif
}
