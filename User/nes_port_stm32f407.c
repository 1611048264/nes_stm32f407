/**
 * @file    nes_port_stm32f407.c
 * @brief   Bare-Metal High-Performance NES Port Layer for ALIENTEK STM32F407ZGT6
 * @details - Display : 480x800 Native Portrait Eye-Comfort Mode with STRICT Uniform Integer Scaling ONLY:
 *                      * 2x2 Integer (Default: 240x240 -> 480x480 exact 2x2 square pixels, 1:1 ratio, 30FPS/60Hz)
 *                      * 1x1 Integer (Live Toggle: 256x240 -> 256x240 exact 1x1 uncropped pixels, 60.0FPS/60Hz)
 *                      (Zero non-integer / fractional scaling anywhere; adaptive fallback for 800x480 / 480x320 / 320x240)
 *          - Touch   : 60Hz zero-blocking 5-point Capacitive Multi-Touch Virtual Gamepad (GT9xxx / FT5206)
 *                      featuring anti-diagonal D-Pad, A, B, Turbo-A, Turbo-B, A+B, 2X/1X Scale, 8W/4W, SELECT, START, VOL, EXIT
 *          - Audio   : WM8978G / ES8388 auto-detect + I2S2 PLLI2S 22050Hz double-buffered DMA with WFI sync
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
#include "nes_cheat.h"

/* =========================================================================================
 * Module State & 1Hz Hardware FPS Counter (TIM3)
 * ========================================================================================= */
static uint16_t         s_nes_xoff      = 8;    /* Horizontal overscan trim inside 256px NES line (0 or 8) */
static uint16_t         s_scr_xoff      = 0;    /* X offset of game viewport on physical LCD */
static uint16_t         s_nes_yoff      = 20;   /* Y offset of game viewport on physical LCD */
static uint16_t         s_win_w         = 480;
static uint16_t         s_win_h         = 480;
static uint8_t          s_int_scale     = 2;    /* STRICT uniform integer scale ONLY: 1 (1x1) or 2 (2x2) */
static uint8_t          s_user_scale    = 2;    /* User-selected integer scale (default 2x, live-togglable 2x <-> 1x) */
uint8_t                 g_nes_speed_idx = 2;    /* 0:0.5x, 1:0.75x, 2:1.0x(default), 3:1.25x, 4:1.5x, 5:2.0x */

/* 6-Step Game Speed Table: 30Hz (0.5x) .. 120Hz (2.0x), exact Q16 resampling step at fixed 22050Hz I2S */
static const uint16_t   s_speed_pct[NES_SPEED_COUNT] = {    50U,    75U,   100U,   125U,   150U,    200U };
static const uint32_t   s_speed_q16[NES_SPEED_COUNT] = { 32768U, 49152U, 65536U, 81920U, 98304U, 131072U };
static const char *const s_speed_lbl[NES_SPEED_COUNT] = { "0.5x", "0.75x", "1.0x", "1.25x", "1.5x", "2.0x" };
static const uint8_t    s_skip_1x[NES_SPEED_COUNT]   = {     0U,     0U,     0U,     1U,     1U,      2U };
static const uint8_t    s_skip_2x[NES_SPEED_COUNT]   = {     0U,     1U,     1U,     2U,     2U,      3U };

#define NES_AUDIO_FIFO_SLOTS    4U
static int16_t         *s_i2s_buf0      = NULL;
static int16_t         *s_i2s_buf1      = NULL;
static int16_t         *s_pcm_fifo      = NULL;
static uint16_t         s_i2s_block_len = 0;
static volatile uint8_t s_fifo_rd       = 0;
static volatile uint8_t s_fifo_wr       = 0;
static volatile uint8_t s_fifo_cnt      = 0;
static uint16_t         s_stage_fill    = 0;
static uint32_t         s_rs_phase_q16  = 0;
static int16_t          s_rs_prev_sample = 0;
static uint32_t         s_last_framecnt = 0;
volatile uint16_t       g_nes_fps       = 0;

const char *nes_speed_label_short(uint8_t idx)
{
    return s_speed_lbl[(idx < NES_SPEED_COUNT) ? idx : 2U];
}

uint16_t nes_speed_percent(uint8_t idx)
{
    return s_speed_pct[(idx < NES_SPEED_COUNT) ? idx : 2U];
}

void nes_speed_cycle_next(void)
{
    g_nes_speed_idx = (uint8_t)((g_nes_speed_idx + 1U) % NES_SPEED_COUNT);
}

static void vpad_sync_frame_skip(void)
{
    uint8_t idx = (g_nes_speed_idx < NES_SPEED_COUNT) ? g_nes_speed_idx : 2U;
    nes_emu_set_frame_skip((s_int_scale == 2U) ? s_skip_2x[idx] : s_skip_1x[idx]);
}

void TIM3_IRQHandler(void)
{
    if (TIM3->SR & 0x01U)
    {
        uint32_t cur = g_nes_framecnt;
        g_nes_fps = (uint16_t)(cur - s_last_framecnt);
        s_last_framecnt = cur;
        LED0_TOGGLE();
        printf("[NES] Logic FPS: %u (%s) | Scale: %ux | Vol: %u/30\r\n",
               (unsigned)g_nes_fps, nes_speed_label_short(g_nes_speed_idx),
               (unsigned)s_int_scale, (unsigned)es8388set.mvol);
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

/* Virtual button visual state bitmask (32-bit) */
#define VBTN_UP         (1UL << 0)
#define VBTN_DOWN       (1UL << 1)
#define VBTN_LEFT       (1UL << 2)
#define VBTN_RIGHT      (1UL << 3)
#define VBTN_A          (1UL << 4)
#define VBTN_B          (1UL << 5)
#define VBTN_TA         (1UL << 6)
#define VBTN_TB         (1UL << 7)
#define VBTN_AB         (1UL << 8)
#define VBTN_SELECT     (1UL << 9)
#define VBTN_START      (1UL << 10)
#define VBTN_VOL        (1UL << 11)
#define VBTN_EXIT       (1UL << 12)
#define VBTN_DMODE      (1UL << 13)
#define VBTN_SCALE      (1UL << 14)
#define VBTN_SPEED      (1UL << 15)
#define VBTN_CHEAT      (1UL << 16)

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
    vrect_t  rc_speed;
    vrect_t  rc_scale;
    vrect_t  rc_dmode;
    vrect_t  rc_cheat;
    vrect_t  rc_select;
    vrect_t  rc_start;
    vrect_t  rc_tb;
    vrect_t  rc_ta;
    vrect_t  rc_b;
    vrect_t  rc_a;
    vrect_t  rc_ab;
    uint8_t  has_speed_btn;
    uint8_t  has_scale_btn;
    uint8_t  has_cheat_btn;
    uint8_t  fsize;
} vpad_geom_t;

typedef struct
{
    uint16_t x;
    uint16_t y;
} vpoint_t;

static vpad_geom_t s_vp;
static uint32_t    s_vpad_vis_mask = 0;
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

static void vpad_draw_cheat_btn(uint8_t active)
{
    char     cstr[20];
    uint16_t bw;
    uint8_t  acnt;

    if (!s_vp.enabled || !s_vp.has_cheat_btn) return;
    bw   = (uint16_t)(s_vp.rc_cheat.x1 - s_vp.rc_cheat.x0 + 1U);
    acnt = nes_cheat_active_count();

    if (g_nes_font_avail && s_vp.fsize == 16U && bw >= 52U)
    {
        if (acnt > 0U && bw >= 76U)
        {
            snprintf(cstr, sizeof(cstr), "\xBD\xF0\xCA\xD6\xD6\xB8:%u", (unsigned)acnt);
        }
        else if (acnt > 0U)
        {
            strcpy(cstr, "\xBD\xF0\xCA\xD6\xD6\xB8*");
        }
        else
        {
            strcpy(cstr, "\xBD\xF0\xCA\xD6\xD6\xB8");
        }
    }
    else
    {
        if (acnt > 0U)
        {
            snprintf(cstr, sizeof(cstr), "CHT:%u", (unsigned)acnt);
        }
        else
        {
            strcpy(cstr, (bw >= 46U && s_vp.fsize == 16U) ? "CHEAT" : "CHT");
        }
    }

    vpad_draw_box_btn(&s_vp.rc_cheat, cstr,
                      active ? VPAD_COL_DPAD_ACT : ((acnt > 0U) ? 0x0A24U : 0x20E5U),
                      active ? WHITE : ((acnt > 0U) ? 0x07E0U : 0x62B0U),
                      active ? BLACK : ((acnt > 0U) ? 0x7FFAU : 0xDF7FU),
                      s_vp.fsize);
}

static void vpad_draw_speed_btn(uint8_t active)
{
    char     sstr[20];
    uint16_t bw;
    uint16_t idle_bg, idle_bdr, idle_fg;

    if (!s_vp.enabled || !s_vp.has_speed_btn) return;
    bw = (uint16_t)(s_vp.rc_speed.x1 - s_vp.rc_speed.x0 + 1U);

    if (g_nes_font_avail && s_vp.fsize == 16U && bw >= 86U)
    {
        snprintf(sstr, sizeof(sstr), "\xCB\xD9\xB6\xC8%s", nes_speed_label_short(g_nes_speed_idx));
    }
    else if (g_nes_font_avail && s_vp.fsize == 16U && bw >= 62U)
    {
        snprintf(sstr, sizeof(sstr), "\xCB\xD9%s", nes_speed_label_short(g_nes_speed_idx));
    }
    else if (bw >= ((s_vp.fsize == 16U) ? 74U : 56U))
    {
        snprintf(sstr, sizeof(sstr), "SPD:%s", nes_speed_label_short(g_nes_speed_idx));
    }
    else
    {
        snprintf(sstr, sizeof(sstr), "%s", nes_speed_label_short(g_nes_speed_idx));
    }

    if (g_nes_speed_idx > 2U)       /* Fast-Forward (1.25x / 1.5x / 2.0x): Warm Amber-Gold */
    {
        idle_bg  = 0x3140U;
        idle_bdr = 0xFD20U;
        idle_fg  = 0xFFE0U;
    }
    else if (g_nes_speed_idx < 2U)  /* Slow-Motion (0.5x / 0.75x): Cool Cyan-Teal */
    {
        idle_bg  = 0x1206U;
        idle_bdr = 0x06FFU;
        idle_fg  = 0x7FFFU;
    }
    else                            /* Standard 1.0x (60Hz): Matte Console Slate */
    {
        idle_bg  = VPAD_COL_BTN_IDLE;
        idle_bdr = VPAD_COL_BTN_BDR;
        idle_fg  = VPAD_COL_TEXT_SOFT;
    }

    vpad_draw_box_btn(&s_vp.rc_speed, sstr,
                      active ? VPAD_COL_DPAD_ACT : idle_bg,
                      active ? WHITE : idle_bdr,
                      active ? BLACK : idle_fg,
                      s_vp.fsize);
}

static void vpad_draw_scale_btn(uint8_t active)
{
    const char *lbl;
    uint16_t bw;
    if (!s_vp.enabled || !s_vp.has_scale_btn) return;
    bw = (uint16_t)(s_vp.rc_scale.x1 - s_vp.rc_scale.x0 + 1U);
    if (g_nes_font_avail && s_vp.fsize == 16U)
    {
        if (bw >= 64U)
        {
            lbl = (s_int_scale == 2U) ? "\xBB\xAD\xC3\xE6" "2\xB1\xB6" : "\xBB\xAD\xC3\xE6" "1\xB1\xB6";
        }
        else
        {
            lbl = (s_int_scale == 2U) ? "2\xB1\xB6" : "1\xB1\xB6";
        }
    }
    else
    {
        lbl = (s_int_scale == 2U) ? ((bw >= 56U) ? "2X INT" : "2X") : ((bw >= 56U) ? "1X INT" : "1X");
    }
    vpad_draw_box_btn(&s_vp.rc_scale, lbl,
                      active ? VPAD_COL_DPAD_ACT : ((s_int_scale == 2U) ? 0x1926U : VPAD_COL_BTN_IDLE),
                      active ? WHITE : ((s_int_scale == 2U) ? 0x4C15U : VPAD_COL_BTN_BDR),
                      active ? BLACK : ((s_int_scale == 2U) ? 0x7EFFU : VPAD_COL_TEXT_SOFT),
                      s_vp.fsize);
}

static void vpad_draw_dmode_btn(uint8_t active)
{
    const char *lbl;
    uint16_t bw;
    if (!s_vp.enabled) return;
    bw = (uint16_t)(s_vp.rc_dmode.x1 - s_vp.rc_dmode.x0 + 1U);
    if (g_nes_font_avail && s_vp.fsize == 16U)
    {
        if (bw >= 90U)
        {
            lbl = s_dpad_4way ? "\xCA\xAE\xD7\xD6:4\xCF\xF2" : "\xCA\xAE\xD7\xD6:8\xCF\xF2";
        }
        else
        {
            lbl = s_dpad_4way ? "\xCA\xAE\xD7\xD6" "4\xCF\xF2" : "\xCA\xAE\xD7\xD6" "8\xCF\xF2";
        }
    }
    else
    {
        lbl = (bw >= 64U) ? (s_dpad_4way ? "DPAD:4W" : "DPAD:8W") : (s_dpad_4way ? "4-WAY" : "8-WAY");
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
    uint16_t bw;
    if (!s_vp.enabled) return;
    bw = (uint16_t)(s_vp.rc_vol.x1 - s_vp.rc_vol.x0 + 1U);
    if (bw >= 56U)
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

static void vpad_draw_dpad_arm(uint32_t dir_bit, uint8_t active)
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

static void vpad_draw_single_control(uint32_t bit, uint8_t active)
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
            vpad_draw_box_btn(&s_vp.rc_select, (s_vp.rc_select.x1 - s_vp.rc_select.x0 >= 56U) ? "SELECT" : "SEL",
                              active ? VPAD_COL_DPAD_ACT : VPAD_COL_BTN_IDLE,
                              active ? VPAD_COL_TEXT_SOFT : VPAD_COL_BTN_BDR,
                              active ? BLACK : VPAD_COL_TEXT_SOFT, s_vp.fsize);
            break;
        case VBTN_START:
            vpad_draw_box_btn(&s_vp.rc_start, (s_vp.rc_start.x1 - s_vp.rc_start.x0 >= 56U) ? "START" : "STA",
                              active ? VPAD_COL_DPAD_ACT : VPAD_COL_BTN_IDLE,
                              active ? VPAD_COL_TEXT_SOFT : VPAD_COL_BTN_BDR,
                              active ? BLACK : 0x672C, s_vp.fsize);
            break;
        case VBTN_VOL:
            vpad_draw_vol_btn(active);
            break;
        case VBTN_SPEED:
            vpad_draw_speed_btn(active);
            break;
        case VBTN_SCALE:
            vpad_draw_scale_btn(active);
            break;
        case VBTN_DMODE:
            vpad_draw_dmode_btn(active);
            break;
        case VBTN_CHEAT:
            vpad_draw_cheat_btn(active);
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

static void vpad_draw_portrait_topbar(void)
{
    char top_info[72];
    const char *aud_tag = (g_audio_codec_type == AUDIO_CODEC_WM8978) ? "WM8978G"
                        : ((g_audio_codec_type == AUDIO_CODEC_ES8388) ? "ES8388" : "MUTE");

    if (!s_vp.portrait_deck) return;

    lcd_fill(0, 0, (uint16_t)(lcddev.width - 1U), 19U, 0x0841U);
    snprintf(top_info, sizeof(top_info), "MAP:%03d  AUDIO:%s  %s  SPD:%s",
             MapperNo, aud_tag,
             (s_int_scale == 2U) ? "2x2 (480x480)" : "1x1 (256x240)",
             nes_speed_label_short(g_nes_speed_idx));
    lcd_show_string(48, 4, (uint16_t)(lcddev.width - 52U), 12, 12, top_info, 0x7BEFU);
}

static void vpad_apply_integer_viewport(void)
{
    lcd_set_window(0, 0, lcddev.width, lcddev.height);

    if (s_vp.portrait_deck)
    {
        /* 480x800 Native Portrait: Upper 480x500 Display Zone (y = 0..499) above y = 500 Controller Deck */
        if (s_user_scale >= 2U)
        {
            /* 2x2 Pure Uniform Integer Scaling (Default):
             * 240x240 NTSC safe area -> 480x480 physical pixels (1 NES px = exact 2x2 physical px, 1:1 ratio) */
            s_int_scale = 2U;
            s_win_w     = 480U;
            s_win_h     = 480U;
            s_nes_xoff  = 8U;   /* 8px left/right overscan trim so 240 * 2 = 480 fits with exact 2x2 pixels */
            s_scr_xoff  = 0U;
            s_nes_yoff  = 20U;  /* y = 20..499 (480x480) */
            vpad_sync_frame_skip();

            vpad_draw_portrait_topbar();
            lcd_fill(0, 20U, (uint16_t)(lcddev.width - 1U), (uint16_t)(s_vp.deck_y - 1U), BLACK);
        }
        else
        {
            /* 1x1 Pure Uniform Integer Scaling (Live Toggle):
             * Full uncropped 256x240 -> 256x240 physical pixels (1 NES px = exact 1x1 physical px) */
            uint16_t bz_x0, bz_y0, bz_x1, bz_y1;
            s_int_scale = 1U;
            s_win_w     = 256U;
            s_win_h     = 240U;
            s_nes_xoff  = 0U;   /* Zero horizontal crop: all 256x240 native NES pixels shown */
            s_scr_xoff  = (uint16_t)((lcddev.width - s_win_w) / 2U);        /* 112 */
            s_nes_yoff  = (uint16_t)(20U + (480U - s_win_h) / 2U);          /* 140 */
            vpad_sync_frame_skip();

            bz_x0 = (uint16_t)(s_scr_xoff - 20U);
            bz_y0 = (uint16_t)(s_nes_yoff - 22U);
            bz_x1 = (uint16_t)(s_scr_xoff + s_win_w + 19U);
            bz_y1 = (uint16_t)(s_nes_yoff + s_win_h + 29U);

            lcd_fill(0, 0, (uint16_t)(lcddev.width - 1U), (uint16_t)(s_vp.deck_y - 1U), 0x0841U);
            vpad_draw_portrait_topbar();

            /* Matte dark GameBoy screen bezel framing the unscaled 256x240 CRT window */
            lcd_fill(bz_x0, bz_y0, bz_x1, bz_y1, 0x10A2U);
            lcd_draw_rectangle(bz_x0, bz_y0, bz_x1, bz_y1, 0x39E7U);
            lcd_fill(s_scr_xoff, s_nes_yoff, (uint16_t)(s_scr_xoff + s_win_w - 1U),
                     (uint16_t)(s_nes_yoff + s_win_h - 1U), BLACK);
            lcd_draw_rectangle((uint16_t)(s_scr_xoff - 1U), (uint16_t)(s_nes_yoff - 1U),
                               (uint16_t)(s_scr_xoff + s_win_w), (uint16_t)(s_nes_yoff + s_win_h), 0x2945U);
            lcd_show_string((uint16_t)(s_scr_xoff + 44U), (uint16_t)(s_nes_yoff + s_win_h + 9U),
                            200, 12, 12, "NINTENDO FAMICOM  1x1", 0x632CU);
        }
    }
    else if (s_vp.has_scale_btn)
    {
        /* 800x480 Landscape Fallback: Center 480x480 Canvas between x = left_w..right_x-1 */
        if (s_user_scale >= 2U)
        {
            s_int_scale = 2U;
            s_win_w     = 480U;
            s_win_h     = 480U;
            s_nes_xoff  = 8U;
            s_scr_xoff  = s_vp.left_w;
            s_nes_yoff  = (uint16_t)((lcddev.height - s_win_h) / 2U);
            vpad_sync_frame_skip();
            lcd_fill(s_vp.left_w, 0, (uint16_t)(s_vp.right_x - 1U), (uint16_t)(lcddev.height - 1U), BLACK);
        }
        else
        {
            s_int_scale = 1U;
            s_win_w     = 256U;
            s_win_h     = 240U;
            s_nes_xoff  = 0U;
            s_scr_xoff  = (uint16_t)((lcddev.width - s_win_w) / 2U);
            s_nes_yoff  = (uint16_t)((lcddev.height - s_win_h) / 2U);
            vpad_sync_frame_skip();
            lcd_fill(s_vp.left_w, 0, (uint16_t)(s_vp.right_x - 1U), (uint16_t)(lcddev.height - 1U), 0x0841U);
            lcd_fill(s_scr_xoff, s_nes_yoff, (uint16_t)(s_scr_xoff + s_win_w - 1U),
                     (uint16_t)(s_nes_yoff + s_win_h - 1U), BLACK);
            lcd_draw_rectangle((uint16_t)(s_scr_xoff - 1U), (uint16_t)(s_nes_yoff - 1U),
                               (uint16_t)(s_scr_xoff + s_win_w), (uint16_t)(s_nes_yoff + s_win_h), 0x39E7U);
        }
    }
}

static void vpad_setup_and_draw(void)
{
    static const uint32_t all_bits[17] = {
        VBTN_EXIT, VBTN_VOL, VBTN_SPEED, VBTN_SCALE, VBTN_DMODE, VBTN_CHEAT,
        VBTN_UP, VBTN_DOWN, VBTN_LEFT, VBTN_RIGHT,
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
         * - Upper Display  : 480x500 (y = 0..499) supporting STRICT Uniform Integer Scaling ONLY:
         *                    * 2x2 Integer (Default: 480x480, 1 NES px = 2x2 physical px)
         *                    * 1x1 Integer (Live Toggle: 256x240 uncropped, 1 NES px = 1x1 px)
         * - Controller Deck: 480x300 (y = 500..799, GameBoy-style matte dark deck with
         *                    6-button top bar [退出 | VOL | 速 | 画面2倍/1倍 | 十字8向/4向 | 金手指],
         *                    188x188 / 22mm D-Pad, bottom [SELECT] [START], & 82px round B/A!)
         * ===================================================================== */
        s_vp.enabled       = 1;
        s_vp.portrait_deck = 1;
        s_vp.has_speed_btn = 1;
        s_vp.has_scale_btn = 1;
        s_vp.has_cheat_btn = 1;
        s_vp.deck_y        = 500;
        s_vp.left_w        = 240;
        s_vp.right_x       = 240;
        s_vp.fsize         = 16;

        /* Top Tuning Bar of Bottom Deck (y = 506..541): 6 buttons across 480px */
        s_vp.rc_exit       = (vrect_t){   4, 506,  67, 541 };
        s_vp.rc_vol        = (vrect_t){  72, 506, 137, 541 };
        s_vp.rc_speed      = (vrect_t){ 142, 506, 217, 541 };
        s_vp.rc_scale      = (vrect_t){ 222, 506, 295, 541 };
        s_vp.rc_dmode      = (vrect_t){ 300, 506, 377, 541 };
        s_vp.rc_cheat      = (vrect_t){ 382, 506, 475, 541 };

        /* Giant 188x188 px (22.0mm x 22.0mm, 62px wide arms) Anti-Mispress Cross D-Pad */
        s_vp.dpad_cx       = 112;
        s_vp.dpad_cy       = 646;
        s_vp.dpad_arm      = 31;
        s_vp.dpad_len      = 94;
        s_vp.dpad_dead     = 22;
        s_vp.dpad_hit_r    = 112;

        /* Classic GameBoy Bottom Pill Row: [SELECT] [START] on Left, [A + B] on Right */
        s_vp.rc_select     = (vrect_t){  14, 752, 117, 790 };
        s_vp.rc_start      = (vrect_t){ 127, 752, 230, 790 };

        /* Bottom-Right Arcade Cluster (x = 240..479, 240px spacious width!) */
        s_vp.rc_tb         = (vrect_t){ 266, 554, 357, 598 };
        s_vp.rc_ta         = (vrect_t){ 375, 554, 466, 598 };
        s_vp.rc_b          = (vrect_t){ 262, 648, 343, 729 };  /* 82x82 (9.6mm) round B */
        s_vp.rc_a          = (vrect_t){ 382, 612, 463, 693 };  /* 82x82 (9.6mm) round A */
        s_vp.rc_ab         = (vrect_t){ 274, 752, 466, 790 };  /* Wide 193x39 [A + B] bar */
    }
    else if (lcddev.width >= 700U && lcddev.height >= 480U)
    {
        /* =====================================================================
         * 800x480 Landscape Fallback (Pure 2x2 / 1x1 Integer ONLY — zero fractional scaling!)
         * - Left Grip      : 160x480 (x = 0..159)
         * - Center Viewport: 480x480 (2x2 pure integer) or 256x240 (1x1 pure integer)
         * - Right Grip     : 160x480 (x = 640..799)
         * ===================================================================== */
        s_vp.enabled       = 1;
        s_vp.has_speed_btn = 1;
        s_vp.has_scale_btn = 1;
        s_vp.has_cheat_btn = 1;
        s_vp.left_w        = 160;
        s_vp.right_x       = 640;
        s_vp.fsize         = 16;

        s_vp.rc_exit       = (vrect_t){  6,  8,  76,  42 };
        s_vp.rc_vol        = (vrect_t){ 82,  8, 153,  42 };
        s_vp.rc_scale      = (vrect_t){  6, 48,  76,  82 };
        s_vp.rc_dmode      = (vrect_t){ 82, 48, 153,  82 };
        s_vp.rc_speed      = (vrect_t){  6, 88,  76, 122 };
        s_vp.rc_cheat      = (vrect_t){ 82, 88, 153, 122 };

        s_vp.dpad_cx       = 80;
        s_vp.dpad_cy       = 306;
        s_vp.dpad_arm      = 25;
        s_vp.dpad_len      = 74;
        s_vp.dpad_dead     = 19;
        s_vp.dpad_hit_r    = 94;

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
        /* 480x320 Landscape (3.5" ST7796 + GT1151 CTP): 256x240 1x1 pure integer + 112px side grips */
        s_int_scale  = 1U;
        s_win_w      = 256;
        s_win_h      = 240;
        s_nes_xoff   = 0;
        s_scr_xoff   = (uint16_t)((lcddev.width - s_win_w) / 2U);
        s_nes_yoff   = (uint16_t)((lcddev.height - s_win_h) / 2U);
        vpad_sync_frame_skip();

        s_vp.enabled       = 1;
        s_vp.has_speed_btn = 1;
        s_vp.has_cheat_btn = 1;
        s_vp.left_w        = s_scr_xoff;
        s_vp.right_x       = (uint16_t)(s_scr_xoff + s_win_w);
        s_vp.fsize         = 12;

        s_vp.rc_exit    = (vrect_t){ 4,  6,  52,  32 };
        s_vp.rc_vol     = (vrect_t){ 56, 6,  107, 32 };
        s_vp.rc_dmode   = (vrect_t){ 4,  36, 107, 60 };
        s_vp.rc_speed   = (vrect_t){ 4,  64,  53, 88 };
        s_vp.rc_cheat   = (vrect_t){ 57, 64, 107, 88 };

        s_vp.dpad_cx    = (int16_t)(s_vp.left_w / 2U);
        s_vp.dpad_cy    = 204;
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
        /* Compact 320x240 / 240x320 screen fallback (1x1 pure integer) */
        s_int_scale  = 1U;
        s_win_w      = (lcddev.width >= 256U) ? 256U : 240U;
        s_win_h      = 240U;
        s_nes_xoff   = (uint16_t)((256U - s_win_w) / 2U);
        s_scr_xoff   = (uint16_t)((lcddev.width - s_win_w) / 2U);
        s_nes_yoff   = (uint16_t)((lcddev.height - s_win_h) / 2U);
        vpad_sync_frame_skip();
        s_vp.enabled = 0;
    }

    lcd_clear(BLACK);
    if (!s_vp.enabled)
    {
        return;
    }

    if (s_vp.portrait_deck)
    {
        vpad_apply_integer_viewport();
        lcd_fill(0, s_vp.deck_y, (uint16_t)(lcddev.width - 1U), (uint16_t)(lcddev.height - 1U), VPAD_COL_GRIP_BG);
        lcd_draw_line(0, s_vp.deck_y, (uint16_t)(lcddev.width - 1U), s_vp.deck_y, VPAD_COL_DIVIDER);
    }
    else
    {
        if (s_vp.has_scale_btn)
        {
            vpad_apply_integer_viewport();
        }
        /* Paint Left & Right Handheld Controller Grips (Landscape) */
        lcd_fill(0, 0, (uint16_t)(s_vp.left_w - 1U), (uint16_t)(lcddev.height - 1U), VPAD_COL_GRIP_BG);
        lcd_fill(s_vp.right_x, 0, (uint16_t)(lcddev.width - 1U), (uint16_t)(lcddev.height - 1U), VPAD_COL_GRIP_BG);
        lcd_draw_line((uint16_t)(s_vp.left_w - 1U), 0, (uint16_t)(s_vp.left_w - 1U), (uint16_t)(lcddev.height - 1U), VPAD_COL_DIVIDER);
        lcd_draw_line(s_vp.right_x, 0, s_vp.right_x, (uint16_t)(lcddev.height - 1U), VPAD_COL_DIVIDER);

        if (s_vp.left_w >= 150U)
        {
            char badge[28];
            snprintf(badge, sizeof(badge), "MAP:%03d  %s", MapperNo, (tp_dev.touchtype & 0x80U) ? "5PT TOUCH" : "TOUCH");
            lcd_show_string(10, 130, (uint16_t)(s_vp.left_w - 14U), 12, 12, badge, 0x8430);
            lcd_show_string((uint16_t)(s_vp.right_x + 20U), 108, 128, 12, 12, "ARCADE ACTION PAD", 0x8430);
        }
    }

    /* Draw D-Pad center pivot hub & optional 8-Way outer diagonal corner guides */
    lcd_fill((uint16_t)(s_vp.dpad_cx - s_vp.dpad_arm), (uint16_t)(s_vp.dpad_cy - s_vp.dpad_arm),
             (uint16_t)(s_vp.dpad_cx + s_vp.dpad_arm), (uint16_t)(s_vp.dpad_cy + s_vp.dpad_arm), VPAD_COL_DPAD_IDLE);
    lcd_draw_circle((uint16_t)s_vp.dpad_cx, (uint16_t)s_vp.dpad_cy, (uint8_t)(s_vp.dpad_arm / 2), VPAD_COL_DPAD_BDR);
    vpad_draw_dpad_corner_marks();

    /* Draw all 17 virtual gamepad controls in initial idle state */
    for (i = 0; i < 17U; i++)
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
    static const uint32_t tracked_bits[17] = {
        VBTN_EXIT, VBTN_VOL, VBTN_SPEED, VBTN_SCALE, VBTN_DMODE, VBTN_CHEAT,
        VBTN_UP, VBTN_DOWN, VBTN_LEFT, VBTN_RIGHT,
        VBTN_SELECT, VBTN_START, VBTN_TB, VBTN_TA, VBTN_B, VBTN_A, VBTN_AB
    };
    static uint8_t vol_prev_down   = 0;
    static uint8_t speed_prev_down = 0;
    static uint8_t scale_prev_down = 0;
    static uint8_t dmode_prev_down = 0;
    static uint8_t cheat_prev_down = 0;
    static uint8_t exit_hold_cnt   = 0;
    vpoint_t pts[5];
    uint8_t  npts;
    uint8_t  i;
    uint32_t vis_mask = 0;
    uint8_t  pad_bits = 0;
    uint32_t diff;
    uint8_t  speed_toggled = 0;
    uint8_t  scale_toggled = 0;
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
        if (s_vp.has_speed_btn && vrect_hit(&s_vp.rc_speed, tx, ty, 2U))
        {
            vis_mask |= VBTN_SPEED;
            continue;
        }
        if (s_vp.has_scale_btn && vrect_hit(&s_vp.rc_scale, tx, ty, 2U))
        {
            vis_mask |= VBTN_SCALE;
            continue;
        }
        if (vrect_hit(&s_vp.rc_dmode, tx, ty, 2U))
        {
            vis_mask |= VBTN_DMODE;
            continue;
        }
        if (s_vp.has_cheat_btn && vrect_hit(&s_vp.rc_cheat, tx, ty, 2U))
        {
            vis_mask |= VBTN_CHEAT;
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
            (!s_vp.portrait_deck || (ty >= (uint16_t)(s_vp.rc_exit.y1 + 5U) && ty <= (uint16_t)(s_vp.rc_select.y0 - 5U))) &&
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

    /* Handle 6-Step Game Speed (0.5x / 0.75x / 1.0x / 1.25x / 1.5x / 2.0x) toggle rising edge */
    if ((vis_mask & VBTN_SPEED) && !speed_prev_down)
    {
        nes_speed_cycle_next();
        vpad_sync_frame_skip();
        speed_toggled = 1U;
    }
    speed_prev_down = (vis_mask & VBTN_SPEED) ? 1U : 0U;

    /* Handle 2x2 <-> 1x1 Pure Integer Scale toggle rising edge */
    if ((vis_mask & VBTN_SCALE) && !scale_prev_down)
    {
        s_user_scale  = (s_user_scale >= 2U) ? 1U : 2U;
        scale_toggled = 1U;
    }
    scale_prev_down = (vis_mask & VBTN_SCALE) ? 1U : 0U;

    /* Handle 4-Way / 8-Way D-Pad Mode toggle rising edge */
    if ((vis_mask & VBTN_DMODE) && !dmode_prev_down)
    {
        s_dpad_4way   = (uint8_t)(!s_dpad_4way);
        dmode_toggled = 1U;
    }
    dmode_prev_down = (vis_mask & VBTN_DMODE) ? 1U : 0U;

    /* Handle In-Game 6502 Memory Value Scanner & VirtuaNES Cheat Modal rising edge */
    if ((vis_mask & VBTN_CHEAT) && !cheat_prev_down)
    {
        cheat_prev_down = 1U;
#if NES_ENABLE_SOUND
        __disable_irq();
        s_fifo_cnt = 0U;
        s_fifo_rd  = s_fifo_wr;
        __enable_irq();
        s_stage_fill = 0U;
#endif
        nes_cheat_open_dialog();
        s_cached_npts   = 0U;
        s_vpad_vis_mask = 0U;
        cheat_prev_down = 0U;
        vpad_setup_and_draw();
        s_last_framecnt = g_nes_framecnt;
        return 0U;
    }
    cheat_prev_down = (vis_mask & VBTN_CHEAT) ? 1U : 0U;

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
    diff = (uint32_t)(vis_mask ^ s_vpad_vis_mask);
    if (diff != 0U || speed_toggled || scale_toggled || dmode_toggled)
    {
        lcd_set_window(0, 0, lcddev.width, lcddev.height);
        if (scale_toggled)
        {
            vpad_apply_integer_viewport();
        }
        else if (speed_toggled && s_vp.portrait_deck)
        {
            vpad_draw_portrait_topbar();
        }
        if (dmode_toggled)
        {
            vpad_draw_dpad_corner_marks();
        }
        for (i = 0; i < 17U; i++)
        {
            uint32_t bit = tracked_bits[i];
            if ((diff & bit) ||
                (speed_toggled && bit == VBTN_SPEED) ||
                (scale_toggled && bit == VBTN_SCALE) ||
                (dmode_toggled && bit == VBTN_DMODE))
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

    nes_cheat_on_rom_start();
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

    if (s_int_scale == 2U)
    {
        /* Pure 2x2 Uniform Integer Scaling ONLY (Zero non-integer / fractional scaling!):
         * Every 1 NES pixel becomes an exact 2x2 block of physical RGB565 pixels (strict 1:1 aspect ratio).
         * Pre-resolve RGB565 scanline once in internal SRAM, then burst two identical 2x-wide rows to FSMC. */
        for (x = sx; x < ex; x += 8U)
        {
            s_rgb_line[x + 0U] = palette_rgb565[indexed_pixels_256[x + 0U]];
            s_rgb_line[x + 1U] = palette_rgb565[indexed_pixels_256[x + 1U]];
            s_rgb_line[x + 2U] = palette_rgb565[indexed_pixels_256[x + 2U]];
            s_rgb_line[x + 3U] = palette_rgb565[indexed_pixels_256[x + 3U]];
            s_rgb_line[x + 4U] = palette_rgb565[indexed_pixels_256[x + 4U]];
            s_rgb_line[x + 5U] = palette_rgb565[indexed_pixels_256[x + 5U]];
            s_rgb_line[x + 6U] = palette_rgb565[indexed_pixels_256[x + 6U]];
            s_rgb_line[x + 7U] = palette_rgb565[indexed_pixels_256[x + 7U]];
        }
        for (x = sx; x < ex; x += 8U)
        {
            uint16_t c;
            c = s_rgb_line[x + 0U]; *lcd_ram = c; *lcd_ram = c;
            c = s_rgb_line[x + 1U]; *lcd_ram = c; *lcd_ram = c;
            c = s_rgb_line[x + 2U]; *lcd_ram = c; *lcd_ram = c;
            c = s_rgb_line[x + 3U]; *lcd_ram = c; *lcd_ram = c;
            c = s_rgb_line[x + 4U]; *lcd_ram = c; *lcd_ram = c;
            c = s_rgb_line[x + 5U]; *lcd_ram = c; *lcd_ram = c;
            c = s_rgb_line[x + 6U]; *lcd_ram = c; *lcd_ram = c;
            c = s_rgb_line[x + 7U]; *lcd_ram = c; *lcd_ram = c;
        }
        for (x = sx; x < ex; x += 8U)
        {
            uint16_t c;
            c = s_rgb_line[x + 0U]; *lcd_ram = c; *lcd_ram = c;
            c = s_rgb_line[x + 1U]; *lcd_ram = c; *lcd_ram = c;
            c = s_rgb_line[x + 2U]; *lcd_ram = c; *lcd_ram = c;
            c = s_rgb_line[x + 3U]; *lcd_ram = c; *lcd_ram = c;
            c = s_rgb_line[x + 4U]; *lcd_ram = c; *lcd_ram = c;
            c = s_rgb_line[x + 5U]; *lcd_ram = c; *lcd_ram = c;
            c = s_rgb_line[x + 6U]; *lcd_ram = c; *lcd_ram = c;
            c = s_rgb_line[x + 7U]; *lcd_ram = c; *lcd_ram = c;
        }
    }
    else
    {
        /* Pure 1x1 Uniform Integer Scaling (1 NES pixel = exact 1x1 physical pixel) */
        for (x = sx; x < ex; x += 16U)
        {
            *lcd_ram = palette_rgb565[indexed_pixels_256[x + 0U]];
            *lcd_ram = palette_rgb565[indexed_pixels_256[x + 1U]];
            *lcd_ram = palette_rgb565[indexed_pixels_256[x + 2U]];
            *lcd_ram = palette_rgb565[indexed_pixels_256[x + 3U]];
            *lcd_ram = palette_rgb565[indexed_pixels_256[x + 4U]];
            *lcd_ram = palette_rgb565[indexed_pixels_256[x + 5U]];
            *lcd_ram = palette_rgb565[indexed_pixels_256[x + 6U]];
            *lcd_ram = palette_rgb565[indexed_pixels_256[x + 7U]];
            *lcd_ram = palette_rgb565[indexed_pixels_256[x + 8U]];
            *lcd_ram = palette_rgb565[indexed_pixels_256[x + 9U]];
            *lcd_ram = palette_rgb565[indexed_pixels_256[x + 10U]];
            *lcd_ram = palette_rgb565[indexed_pixels_256[x + 11U]];
            *lcd_ram = palette_rgb565[indexed_pixels_256[x + 12U]];
            *lcd_ram = palette_rgb565[indexed_pixels_256[x + 13U]];
            *lcd_ram = palette_rgb565[indexed_pixels_256[x + 14U]];
            *lcd_ram = palette_rgb565[indexed_pixels_256[x + 15U]];
        }
    }
}

void nes_port_video_end_frame(void)
{
}

void nes_port_video_deinit(void)
{
    nes_fps_timer_stop();
    nes_cheat_on_rom_stop();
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
    int16_t *dst = (I2S_TX_DMASx->CR & (1UL << 19)) ? s_i2s_buf0 : s_i2s_buf1;
    uint16_t n   = s_i2s_block_len;
    uint16_t i;

    if (dst == NULL || n == 0U)
    {
        return;
    }

    if (s_pcm_fifo != NULL && s_fifo_cnt > 0U)
    {
        const int16_t *src = &s_pcm_fifo[(uint32_t)s_fifo_rd * n];
        for (i = 0; i < n; i++)
        {
            int16_t s        = src[i];
            dst[2U * i]      = s;
            dst[2U * i + 1U] = s;
        }
        s_fifo_rd = (uint8_t)((s_fifo_rd + 1U) & (NES_AUDIO_FIFO_SLOTS - 1U));
        s_fifo_cnt--;
    }
    else
    {
        memset(dst, 0, (size_t)n * 4U);
    }
}

int nes_port_audio_init(uint32_t sample_rate, uint16_t samples_per_frame)
{
    s_i2s_buf0 = (int16_t *)mymalloc(SRAMIN, (uint32_t)samples_per_frame * 4U);
    s_i2s_buf1 = (int16_t *)mymalloc(SRAMIN, (uint32_t)samples_per_frame * 4U);
    s_pcm_fifo = (int16_t *)mymalloc(SRAMIN, (uint32_t)samples_per_frame * NES_AUDIO_FIFO_SLOTS * sizeof(int16_t));
    if (!s_i2s_buf0 || !s_i2s_buf1 || !s_pcm_fifo)
    {
        myfree(SRAMIN, s_i2s_buf0); s_i2s_buf0 = NULL;
        myfree(SRAMIN, s_i2s_buf1); s_i2s_buf1 = NULL;
        myfree(SRAMIN, s_pcm_fifo); s_pcm_fifo = NULL;
        return -1;
    }

    memset(s_i2s_buf0, 0, (size_t)samples_per_frame * 4U);
    memset(s_i2s_buf1, 0, (size_t)samples_per_frame * 4U);
    memset(s_pcm_fifo, 0, (size_t)samples_per_frame * NES_AUDIO_FIFO_SLOTS * sizeof(int16_t));

    s_i2s_block_len  = samples_per_frame;
    s_fifo_rd        = 0;
    s_fifo_wr        = 0;
    s_fifo_cnt       = 0;
    s_stage_fill     = 0;
    s_rs_phase_q16   = 0;
    s_rs_prev_sample = 0;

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
    uint8_t  spd_idx;
    uint32_t step_q16;
    uint32_t pos_q16;
    uint32_t limit_q16;
    int16_t *slot;

    if (!s_i2s_buf0 || !s_i2s_buf1 || !s_pcm_fifo || count == 0U || s_i2s_block_len == 0U)
    {
        return;
    }

    /* Fixed 22050Hz I2S2 DMA + Q16 Linear-Interpolated Resampler:
     * Drives exact 0.5x (30Hz), 0.75x (45Hz), 1.0x (60Hz), 1.25x (75Hz), 1.5x (90Hz), 2.0x (120Hz)
     * game & audio pacing with zero PLLI2S reconfiguration pops and 3-block burst cushion! */
    spd_idx   = (g_nes_speed_idx < NES_SPEED_COUNT) ? g_nes_speed_idx : 2U;
    step_q16  = s_speed_q16[spd_idx];
    pos_q16   = s_rs_phase_q16;
    limit_q16 = ((uint32_t)count) << 16;
    slot      = &s_pcm_fifo[(uint32_t)s_fifo_wr * s_i2s_block_len];

    while (pos_q16 < limit_q16)
    {
        uint32_t k    = pos_q16 >> 16;
        uint32_t frac = (pos_q16 >> 8) & 0xFFU;
        int32_t  s0   = (k == 0U) ? (int32_t)s_rs_prev_sample : (int32_t)mono_samples[k - 1U];
        int32_t  s1   = (int32_t)mono_samples[k];

        slot[s_stage_fill++] = (int16_t)(s0 + (((s1 - s0) * (int32_t)frac) >> 8));
        pos_q16 += step_q16;

        if (s_stage_fill >= s_i2s_block_len)
        {
            uint32_t guard = 0;
            while (s_fifo_cnt >= (NES_AUDIO_FIFO_SLOTS - 1U) && guard < 60000U)
            {
                __WFI();
                guard++;
            }

            __disable_irq();
            if (s_fifo_cnt < (NES_AUDIO_FIFO_SLOTS - 1U))
            {
                s_fifo_wr = (uint8_t)((s_fifo_wr + 1U) & (NES_AUDIO_FIFO_SLOTS - 1U));
                s_fifo_cnt++;
            }
            __enable_irq();

            s_stage_fill = 0U;
            slot = &s_pcm_fifo[(uint32_t)s_fifo_wr * s_i2s_block_len];
        }
    }

    s_rs_prev_sample = mono_samples[count - 1U];
    s_rs_phase_q16   = pos_q16 - limit_q16;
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
    myfree(SRAMIN, s_pcm_fifo); s_pcm_fifo = NULL;
    s_i2s_block_len = 0;
    s_fifo_cnt      = 0;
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

    /* 6. Apply Active Per-Frame 6502 Memory Locks (VirtuaNES / Scanner Cheats) */
    nes_cheat_apply_frame();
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
