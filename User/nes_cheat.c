/**
 * @file    nes_cheat.c
 * @brief   In-Game 6502 Memory Value Scanner ("Cheat Engine") & VirtuaNES Cheat Code Manager
 * @details Upgraded specifically for FC/NES memory conventions:
 *          - Smart Multi-Hypothesis Value Tracking (s_scan_tags): tracks Exact (N), Screen-1 (N-1,
 *            used by Super Mario Bros $075A, Contra $0032, Adventure Island, etc., including 0->0xFF
 *            underflow!), Screen+1 (N+1), and BCD encodings consistently across search rounds,
 *            eliminating static unchanged bytes immediately on Round 2!
 *          - Dedicated [-1] (Decrement-by-1) filter with 8-bit 0->0xFF wrap support.
 *          - Priority sorting: changed internal NES_RAM ($0000-$07FF) candidates always appear on Page 1.
 *          - Built-in classic FC cheat presets (Super Mario Bros 1/3, Contra, Adventure Island) on Tab 2.
 */

#include <stdio.h>
#include <string.h>
#include "nes_cheat.h"
#include "nes_emu.h"
#include "nes_port.h"
#include "nes_console_ui.h"

#include "./SYSTEM/delay/delay.h"
#include "./BSP/LCD/lcd.h"
#include "./BSP/TOUCH/touch.h"
#include "./BSP/KEY/key.h"
#include "./TEXT/text.h"

/* External CPU memory helpers */
extern uint8_t K6502_Read(uint16_t wAddr);
#if (NES_CPU_BACKEND == NES_CPU_BACKEND_THUMB2_KEIL)
extern uintptr_t CPU_RAM[8];
#else
extern uint8_t *nes_cpu6502_c_rom_ptr(uint16_t wAddr);
#endif

/* =========================================================================================
 * Constants, Hypothesis Bitmasks & Low-Glare Matte Dark Theme
 * ========================================================================================= */
#define SCAN_RAM_BYTES          2048U       /* $0000 - $07FF (2KB 6502 Internal RAM)       */
#define SCAN_SRAM_BYTES         8192U       /* $6000 - $7FFF (8KB Cartridge WRAM)          */
#define SCAN_TOTAL_BYTES        10240U      /* Total searchable writable 6502 RAM          */
#define SCAN_DISP_CACHE_MAX     256U        /* Priority-sorted top candidates cache        */

/* Per-byte encoding hypothesis bitmask in s_scan_tags[] */
#define TAG_RAW_REL             (1U << 0)   /* Alive via relative-only filter              */
#define TAG_OFF_0               (1U << 1)   /* RAM == Input (Exact N)                      */
#define TAG_OFF_M1              (1U << 2)   /* RAM == (uint8_t)(Input - 1) (Screen-1, SMB1)*/
#define TAG_OFF_P1              (1U << 3)   /* RAM == (uint8_t)(Input + 1) (Screen+1)      */
#define TAG_BCD                 (1U << 4)   /* RAM == BCD(Input) (e.g. 12 -> 0x12)         */
#define TAG_ALL_INIT            (TAG_RAW_REL | TAG_OFF_0 | TAG_OFF_M1 | TAG_OFF_P1 | TAG_BCD)

#define CCOL_BG                 0x0861U
#define CCOL_PANEL              0x10A2U
#define CCOL_HEADER             0x1125U
#define CCOL_BORDER             0x39E7U
#define CCOL_TAB_IDLE           0x18E3U
#define CCOL_TAB_SCAN_ACT       0x0352U
#define CCOL_TAB_CODE_ACT       0x4A00U
#define CCOL_BTN_IDLE           0x1924U
#define CCOL_BTN_KEY            0x2145U
#define CCOL_BTN_KEY_DIM        0x10A2U
#define CCOL_BTN_FLT            0x19E6U
#define CCOL_BTN_GREEN          0x03E4U
#define CCOL_BTN_AMBER          0x41C0U
#define CCOL_BTN_CLOSE          0x6001U
#define CCOL_ROW_EVEN           0x0861U
#define CCOL_ROW_ODD            0x1082U
#define CCOL_ROW_SEL            0x1A6BU
#define CCOL_TXT_MAIN           0xEEFBU
#define CCOL_TXT_DIM            0x8430U
#define CCOL_TXT_CYAN           0x07FFU
#define CCOL_TXT_GOLD           0xFFE0U
#define CCOL_TXT_GREEN          0x07E0U
#define CCOL_TXT_RED            0xF986U

/* =========================================================================================
 * Data Structures & Module State
 * ========================================================================================= */
typedef struct
{
    uint16_t addr;      /* 6502 address ($0000-$FFFF) */
    uint16_t val;       /* 8-bit or 16-bit value      */
    uint8_t  op;        /* CHEAT_OP_LOCK_1B / 2B      */
    uint8_t  enabled;   /* 1 = active, 0 = paused     */
} nes_cheat_slot_t;

typedef struct
{
    uint16_t    addr;
    uint8_t     op;
    uint16_t    val;
    const char *name_zh;
    const char *name_en;
} nes_preset_t;

static const nes_preset_t s_presets[] = {
    { 0x075AU, CHEAT_OP_LOCK_1B, 0x08U, "\xC2\xEA\xC0\xF6" "1:\xCE\xDE\xCF\xDE\xC3\xFC(075A)", "SMB1:Inf Lives(075A)" },
    { 0x0756U, CHEAT_OP_LOCK_1B, 0x02U, "\xC2\xEA\xC0\xF6" "1:\xBB\xF0\xC7\xF2\xC9\xED(0756)", "SMB1:Fire Mario(0756)" },
    { 0x079FU, CHEAT_OP_LOCK_1B, 0x09U, "\xC2\xEA\xC0\xF6" "1:\xCE\xDE\xB5\xD0\xD0\xC7(079F)", "SMB1:Star Invinc(079F)" },
    { 0x0032U, CHEAT_OP_LOCK_1B, 0x09U, "\xBB\xEA\xB6\xB7\xC2\xDE:\xCE\xDE\xCF\xDE\xC3\xFC(0032)", "Contra:Inf Lives(0032)" },
    { 0x00AAU, CHEAT_OP_LOCK_1B, 0x13U, "\xBB\xEA\xB6\xB7\xC2\xDE:S\xC9\xA2\xB5\xAF(00AA)",     "Contra:Spread Gun(00AA)" },
    { 0x0736U, CHEAT_OP_LOCK_1B, 0x09U, "\xC2\xEA\xC0\xF6" "3:\xCE\xDE\xCF\xDE\xC3\xFC(0736)", "SMB3:Inf Lives(0736)" },
    { 0x003FU, CHEAT_OP_LOCK_1B, 0x09U, "\xC3\xB0\xCF\xD5\xB5\xBA:\xCE\xDE\xCF\xDE\xC3\xFC(003F)", "AdvIsl:Inf Lives(003F)" }
};
#define NES_PRESET_COUNT        (sizeof(s_presets) / sizeof(s_presets[0]))

typedef struct
{
    uint16_t x0, y0, x1, y1;
} crect_t;

typedef struct
{
    uint8_t  portrait;
    uint8_t  fsize;
    crect_t  rc_dlg;
    crect_t  rc_tab_scan;
    crect_t  rc_tab_code;
    crect_t  rc_close;

    /* Tab 1: Smart 6502 RAM Value Scanner (7 filter buttons: 3 top + 4 bottom) */
    crect_t  rc_scan_val;
    crect_t  rc_scan_base;
    crect_t  rc_scan_reset;
    crect_t  rc_key[18];
    crect_t  rc_flt[7];
    crect_t  rc_scan_hdr;
    crect_t  rc_scan_prev;
    crect_t  rc_scan_next;
    uint16_t scan_lx0, scan_lx1, scan_ly0, scan_row_h, scan_rows;
    crect_t  rc_act_info;
    crect_t  rc_act_poke;
    crect_t  rc_act_lock;
    crect_t  rc_act_edit;

    /* Tab 2: VirtuaNES Cheat Code Entry, Preset Loader & 16-Slot List */
    crect_t  rc_fld_addr;
    crect_t  rc_fld_type;
    crect_t  rc_fld_val;
    crect_t  rc_live_peek;
    crect_t  rc_code_key[18];
    crect_t  rc_code_add;
    crect_t  rc_code_preset;
    crect_t  rc_code_all;
    crect_t  rc_code_clr;
    crect_t  rc_code_hdr;
    crect_t  rc_code_prev;
    crect_t  rc_code_next;
    uint16_t code_lx0, code_lx1, code_ly0, code_row_h, code_rows;
} cheat_ui_t;

static nes_cheat_slot_t s_cheats[NES_MAX_CHEATS];
static uint8_t          s_cheat_cnt        = 0;
static uint8_t          s_active_cheat_cnt = 0;
static uint32_t         s_bound_rom_crc    = 0;

/* Scanner buffers in SRAMEX (30KB total out of 963KB, freed when exiting ROM) */
static uint8_t         *s_scan_snap        = NULL;  /* Baseline RAM snapshot for next comparison */
static uint8_t         *s_scan_prev        = NULL;  /* Previous round value for "旧:X->现:Y" UI  */
static uint8_t         *s_scan_tags        = NULL;  /* Active hypothesis bitmask (0 = eliminated)*/
static uint16_t         s_disp_order[SCAN_DISP_CACHE_MAX];
static uint16_t         s_disp_order_len   = 0;
static uint8_t          s_scan_ready       = 0;
static uint8_t          s_scan_round       = 0;
static uint16_t         s_cand_cnt         = 0;
static uint16_t         s_scan_page_top    = 0;
static uint16_t         s_sel_addr         = 0x075AU;
static uint32_t         s_scan_input       = 3U;
static uint8_t          s_scan_hex_mode    = 0U;    /* 0: Decimal (default), 1: Hex */
static uint8_t          s_scan_input_fresh = 1U;

/* Tab & VirtuaNES Code Builder State */
static uint8_t          s_cur_tab          = 0U;    /* 0: Memory Scanner, 1: Cheat Codes */
static uint16_t         s_code_addr        = 0x075AU;
static uint16_t         s_code_val         = 0x0008U;
static uint8_t          s_code_op          = CHEAT_OP_LOCK_1B;
static uint8_t          s_code_focus       = 0U;
static uint8_t          s_code_fresh       = 1U;
static uint8_t          s_code_digits      = 0U;
static uint8_t          s_code_page_top    = 0U;
static uint8_t          s_preset_idx       = 0U;
static char             s_toast_msg[68]    = "";
static uint16_t         s_toast_col        = CCOL_TXT_GREEN;

/* =========================================================================================
 * 1. Core 6502 Safe Memory Read / Write & Per-Frame Lock Engine
 * ========================================================================================= */

static uint16_t norm_6502_addr(uint16_t addr)
{
    return (addr < 0x2000U) ? (uint16_t)(addr & 0x07FFU) : addr;
}

static const char *addr_region_tag(uint16_t addr)
{
    if (addr < 0x2000U) return "RAM";
    if (addr >= 0x6000U && addr < 0x8000U) return "WRAM";
    if (addr >= 0x8000U) return "ROM";
    return "I/O";
}

static void recount_active_cheats(void)
{
    uint8_t i;
    uint8_t cnt = 0;
    for (i = 0; i < s_cheat_cnt; i++)
    {
        if (s_cheats[i].enabled) cnt++;
    }
    s_active_cheat_cnt = cnt;
}

uint8_t nes_cheat_peek8(uint16_t addr)
{
    if (addr < 0x2000U)
    {
        return (NES_RAM != NULL) ? NES_RAM[addr & 0x07FFU] : 0U;
    }
    if (addr >= 0x6000U && addr < 0x8000U)
    {
        return (NES_SRAM != NULL) ? NES_SRAM[addr & 0x1FFFU] : 0U;
    }
    if (addr >= 0x8000U)
    {
        return K6502_Read(addr);
    }
    return 0U;
}

uint8_t nes_cheat_poke8(uint16_t addr, uint8_t val)
{
    if (addr < 0x2000U)
    {
        if (NES_RAM == NULL) return 0U;
        NES_RAM[addr & 0x07FFU] = val;
        return 1U;
    }
    if (addr >= 0x6000U && addr < 0x8000U)
    {
        if (NES_SRAM == NULL) return 0U;
        NES_SRAM[addr & 0x1FFFU] = val;
        return 1U;
    }
    if (addr >= 0x8000U)
    {
        if (romfile != NULL && RomHeader != NULL && (uintptr_t)romfile >= 0x20000000UL)
        {
            uint32_t hdr_sz   = 16UL + ((RomHeader->flags_1 & 0x04U) ? 512UL : 0UL);
            uint8_t *prg_base = romfile + hdr_sz;
            uint32_t prg_size = (uint32_t)RomHeader->num_16k_rom_banks * 16384UL;
            uint8_t *target   = NULL;

#if (NES_CPU_BACKEND == NES_CPU_BACKEND_THUMB2_KEIL)
            target = (uint8_t *)(CPU_RAM[addr >> 13] + (uintptr_t)addr);
#else
            target = nes_cpu6502_c_rom_ptr(addr);
#endif
            if (target != NULL && target >= prg_base && target < (prg_base + prg_size))
            {
                *target = val;
                return 1U;
            }
        }
    }
    return 0U;
}

static int16_t find_cheat_by_addr(uint16_t addr)
{
    uint16_t na = norm_6502_addr(addr);
    uint8_t  i;
    for (i = 0; i < s_cheat_cnt; i++)
    {
        if (norm_6502_addr(s_cheats[i].addr) == na)
        {
            return (int16_t)i;
        }
    }
    return -1;
}

static uint8_t add_or_update_cheat(uint16_t addr, uint8_t op, uint16_t val)
{
    uint16_t na = norm_6502_addr(addr);
    int16_t  ex;

    if (op == CHEAT_OP_ONCE_1B)
    {
        return nes_cheat_poke8(na, (uint8_t)(val & 0xFFU));
    }

    if (na >= 0x2000U && na < 0x6000U)
    {
        return 0U;
    }

    ex = find_cheat_by_addr(na);
    if (ex >= 0)
    {
        s_cheats[ex].addr    = na;
        s_cheats[ex].op      = op;
        s_cheats[ex].val     = (op == CHEAT_OP_LOCK_2B) ? val : (uint16_t)(val & 0xFFU);
        s_cheats[ex].enabled = 1U;
    }
    else
    {
        if (s_cheat_cnt >= NES_MAX_CHEATS)
        {
            return 0U;
        }
        s_cheats[s_cheat_cnt].addr    = na;
        s_cheats[s_cheat_cnt].op      = op;
        s_cheats[s_cheat_cnt].val     = (op == CHEAT_OP_LOCK_2B) ? val : (uint16_t)(val & 0xFFU);
        s_cheats[s_cheat_cnt].enabled = 1U;
        s_cheat_cnt++;
    }

    nes_cheat_poke8(na, (uint8_t)(val & 0xFFU));
    if (op == CHEAT_OP_LOCK_2B)
    {
        nes_cheat_poke8((uint16_t)(na + 1U), (uint8_t)(val >> 8));
    }
    recount_active_cheats();
    return 1U;
}

void nes_cheat_on_rom_start(void)
{
    if (NESrom_crc32 != s_bound_rom_crc)
    {
        memset(s_cheats, 0, sizeof(s_cheats));
        s_cheat_cnt        = 0;
        s_active_cheat_cnt = 0;
        s_bound_rom_crc    = NESrom_crc32;
        s_scan_ready       = 0;
        s_scan_round       = 0;
        s_cand_cnt         = 0;
        s_scan_page_top    = 0;
        s_sel_addr         = 0x075AU;
    }
    s_toast_msg[0] = '\0';
}

void nes_cheat_on_rom_stop(void)
{
    if (s_scan_snap != NULL) { nes_port_free(s_scan_snap, NES_MEM_SLOW); s_scan_snap = NULL; }
    if (s_scan_prev != NULL) { nes_port_free(s_scan_prev, NES_MEM_SLOW); s_scan_prev = NULL; }
    if (s_scan_tags != NULL) { nes_port_free(s_scan_tags, NES_MEM_SLOW); s_scan_tags = NULL; }
    s_scan_ready     = 0;
    s_scan_round     = 0;
    s_disp_order_len = 0;
}

void nes_cheat_apply_frame(void)
{
    uint8_t i;
    if (s_active_cheat_cnt == 0U || s_cheat_cnt == 0U)
    {
        return;
    }

    for (i = 0; i < s_cheat_cnt; i++)
    {
        if (s_cheats[i].enabled)
        {
            uint16_t a = s_cheats[i].addr;
            uint16_t v = s_cheats[i].val;
            nes_cheat_poke8(a, (uint8_t)(v & 0xFFU));
            if (s_cheats[i].op == CHEAT_OP_LOCK_2B)
            {
                nes_cheat_poke8((uint16_t)(a + 1U), (uint8_t)(v >> 8));
            }
        }
    }
}

uint8_t nes_cheat_active_count(void)
{
    return s_active_cheat_cnt;
}

/* =========================================================================================
 * 2. Smart Multi-Hypothesis 6502 RAM Scanner ($0000-$07FF + $6000-$7FFF)
 * ========================================================================================= */

static uint16_t scan_idx_to_addr(uint16_t idx)
{
    return (idx < SCAN_RAM_BYTES) ? idx : (uint16_t)(0x6000U + (idx - SCAN_RAM_BYTES));
}

static uint8_t scan_read_live_idx(uint16_t idx)
{
    if (idx < SCAN_RAM_BYTES)
    {
        return (NES_RAM != NULL) ? NES_RAM[idx] : 0U;
    }
    return (NES_SRAM != NULL) ? NES_SRAM[idx - SCAN_RAM_BYTES] : 0U;
}

/* Build priority-sorted display list:
 *   1. NES_RAM ($0000-$07FF) candidates whose value CHANGED (e.g. $075A 2->1 jumps to #1!)
 *   2. Remaining NES_RAM ($0000-$07FF) candidates
 *   3. Cartridge WRAM ($6000-$7FFF) candidates whose value CHANGED
 *   4. Remaining Cartridge WRAM ($6000-$7FFF) candidates */
static void scan_rebuild_display_order(uint8_t use_live_vs_snap)
{
    uint16_t i;
    uint16_t n = 0;

    s_disp_order_len = 0;
    if (!s_scan_ready || s_scan_tags == NULL || s_scan_snap == NULL || s_scan_prev == NULL)
    {
        return;
    }

    /* Pass 1: Changed internal NES_RAM ($0000-$07FF) */
    for (i = 0; i < SCAN_RAM_BYTES && n < SCAN_DISP_CACHE_MAX; i++)
    {
        if (s_scan_tags[i] != 0U)
        {
            uint8_t a = use_live_vs_snap ? scan_read_live_idx(i) : s_scan_snap[i];
            uint8_t b = use_live_vs_snap ? s_scan_snap[i]        : s_scan_prev[i];
            if (a != b) s_disp_order[n++] = i;
        }
    }
    /* Pass 2: Unchanged internal NES_RAM ($0000-$07FF) */
    for (i = 0; i < SCAN_RAM_BYTES && n < SCAN_DISP_CACHE_MAX; i++)
    {
        if (s_scan_tags[i] != 0U)
        {
            uint8_t a = use_live_vs_snap ? scan_read_live_idx(i) : s_scan_snap[i];
            uint8_t b = use_live_vs_snap ? s_scan_snap[i]        : s_scan_prev[i];
            if (a == b) s_disp_order[n++] = i;
        }
    }
    /* Pass 3: Changed Cartridge WRAM ($6000-$7FFF) */
    for (i = SCAN_RAM_BYTES; i < SCAN_TOTAL_BYTES && n < SCAN_DISP_CACHE_MAX; i++)
    {
        if (s_scan_tags[i] != 0U)
        {
            uint8_t a = use_live_vs_snap ? scan_read_live_idx(i) : s_scan_snap[i];
            uint8_t b = use_live_vs_snap ? s_scan_snap[i]        : s_scan_prev[i];
            if (a != b) s_disp_order[n++] = i;
        }
    }
    /* Pass 4: Unchanged Cartridge WRAM ($6000-$7FFF) */
    for (i = SCAN_RAM_BYTES; i < SCAN_TOTAL_BYTES && n < SCAN_DISP_CACHE_MAX; i++)
    {
        if (s_scan_tags[i] != 0U)
        {
            uint8_t a = use_live_vs_snap ? scan_read_live_idx(i) : s_scan_snap[i];
            uint8_t b = use_live_vs_snap ? s_scan_snap[i]        : s_scan_prev[i];
            if (a == b) s_disp_order[n++] = i;
        }
    }

    s_disp_order_len = n;
}

static uint16_t scan_get_display_idx(uint16_t nth)
{
    uint16_t i, seen;
    if (!s_scan_ready || s_scan_tags == NULL || nth >= s_cand_cnt)
    {
        return 0xFFFFU;
    }
    if (nth < s_disp_order_len)
    {
        return s_disp_order[nth];
    }

    seen = 0;
    for (i = 0; i < SCAN_TOTAL_BYTES; i++)
    {
        if (s_scan_tags[i] != 0U)
        {
            if (seen == nth) return i;
            seen++;
        }
    }
    return 0xFFFFU;
}

static void scan_reset_all(void)
{
    uint16_t i;
    if (s_scan_snap == NULL) s_scan_snap = (uint8_t *)nes_port_malloc(SCAN_TOTAL_BYTES, NES_MEM_SLOW);
    if (s_scan_prev == NULL) s_scan_prev = (uint8_t *)nes_port_malloc(SCAN_TOTAL_BYTES, NES_MEM_SLOW);
    if (s_scan_tags == NULL) s_scan_tags = (uint8_t *)nes_port_malloc(SCAN_TOTAL_BYTES, NES_MEM_SLOW);

    if (s_scan_snap == NULL || s_scan_prev == NULL || s_scan_tags == NULL)
    {
        s_scan_ready = 0;
        s_cand_cnt   = 0;
        return;
    }

    for (i = 0; i < SCAN_TOTAL_BYTES; i++)
    {
        uint8_t v      = scan_read_live_idx(i);
        s_scan_snap[i] = v;
        s_scan_prev[i] = v;
        s_scan_tags[i] = TAG_ALL_INIT;
    }

    s_cand_cnt      = SCAN_TOTAL_BYTES;
    s_scan_page_top = 0;
    s_scan_round    = 0;
    s_scan_ready    = 1U;
    scan_rebuild_display_order(0U);
    if (s_disp_order_len > 0U)
    {
        s_sel_addr = scan_idx_to_addr(s_disp_order[0]);
    }
}

typedef enum
{
    SCAN_FLT_SMART = 0,     /* Smart consistent offset: N, N-1 (SMB1/Contra), N+1, BCD */
    SCAN_FLT_EXACT,         /* Strict raw byte: cur == target                           */
    SCAN_FLT_SNAPSHOT,      /* Capture fresh baseline snapshot without eliminating      */
    SCAN_FLT_MINUS1,        /* Exact decrement by 1: cur == (uint8_t)(prev - 1)         */
    SCAN_FLT_DEC,           /* Decreased: cur < prev (plus 0 -> 0xFF life underflow)    */
    SCAN_FLT_INC,           /* Increased: cur > prev                                    */
    SCAN_FLT_SAME           /* Unchanged: cur == prev                                   */
} scan_filter_t;

static void scan_run_filter(scan_filter_t flt, uint8_t target_val)
{
    uint16_t i;
    uint16_t remain   = 0;
    uint8_t  has_bcd  = (!s_scan_hex_mode && target_val < 100U) ? 1U : 0U;
    uint8_t  bcd_val  = has_bcd ? (uint8_t)(((target_val / 10U) << 4) | (target_val % 10U)) : 0U;
    uint8_t  val_m1   = (uint8_t)(target_val - 1U); /* Wraps 0 -> 0xFF for SMB1 Game Over! */
    uint8_t  val_p1   = (uint8_t)(target_val + 1U);

    if (!s_scan_ready || s_scan_snap == NULL || s_scan_prev == NULL || s_scan_tags == NULL)
    {
        scan_reset_all();
        if (!s_scan_ready) return;
    }

    if (flt == SCAN_FLT_SNAPSHOT)
    {
        for (i = 0; i < SCAN_TOTAL_BYTES; i++)
        {
            uint8_t cur    = scan_read_live_idx(i);
            s_scan_prev[i] = s_scan_snap[i];
            s_scan_snap[i] = cur;
            if (s_scan_tags[i] != 0U) remain++;
        }
        s_cand_cnt = remain;
        scan_rebuild_display_order(0U);
        return;
    }

    for (i = 0; i < SCAN_TOTAL_BYTES; i++)
    {
        uint8_t old_tags = s_scan_tags[i];
        uint8_t new_tags = 0U;
        uint8_t cur, prev;

        if (old_tags == 0U)
        {
            continue;
        }

        cur  = scan_read_live_idx(i);
        prev = s_scan_snap[i];

        switch (flt)
        {
            case SCAN_FLT_SMART:
                /* Each address only keeps encoding hypotheses that matched EVERY round so far! */
                if ((old_tags & TAG_OFF_0)  && cur == target_val)            new_tags |= TAG_OFF_0;
                if ((old_tags & TAG_OFF_M1) && cur == val_m1)                new_tags |= TAG_OFF_M1;
                if ((old_tags & TAG_OFF_P1) && cur == val_p1)                new_tags |= TAG_OFF_P1;
                if ((old_tags & TAG_BCD)    && has_bcd && cur == bcd_val)    new_tags |= TAG_BCD;
                break;

            case SCAN_FLT_EXACT:
                if (cur == target_val)
                {
                    new_tags = TAG_OFF_0;
                }
                break;

            case SCAN_FLT_MINUS1:
                if (cur == (uint8_t)(prev - 1U))
                {
                    new_tags = old_tags;
                }
                break;

            case SCAN_FLT_DEC:
                if (cur < prev || (prev == 0U && cur == 0xFFU))
                {
                    new_tags = old_tags;
                }
                break;

            case SCAN_FLT_INC:
                if (cur > prev)
                {
                    new_tags = old_tags;
                }
                break;

            case SCAN_FLT_SAME:
                if (cur == prev)
                {
                    new_tags = old_tags;
                }
                break;

            default:
                new_tags = old_tags;
                break;
        }

        s_scan_tags[i] = new_tags;
        if (new_tags != 0U)
        {
            s_scan_prev[i] = (s_scan_round == 0U) ? cur : prev;
            s_scan_snap[i] = cur;
            remain++;
        }
    }

    s_scan_round++;
    s_cand_cnt      = remain;
    s_scan_page_top = 0;
    scan_rebuild_display_order(0U);

    if (s_disp_order_len > 0U)
    {
        /* Auto-select top #1 priority candidate (e.g. changed NES_RAM $075A!) */
        s_sel_addr = scan_idx_to_addr(s_disp_order[0]);
    }
}

/* =========================================================================================
 * 3. Adaptive Touchscreen Dialog Geometry & Rendering (480x800 Portrait & 800x480 Landscape)
 * ========================================================================================= */

static void cdraw_text(uint16_t x, uint16_t y, uint16_t max_w, uint8_t fsize, const char *str, uint16_t fg)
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

static uint8_t crect_hit(const crect_t *r, uint16_t x, uint16_t y)
{
    return (x >= r->x0 && x <= r->x1 && y >= r->y0 && y <= r->y1) ? 1U : 0U;
}

static void cdraw_btn(const crect_t *r, const char *label, uint16_t bg, uint16_t bdr, uint16_t fg, uint8_t fsize)
{
    uint16_t bw = (uint16_t)(r->x1 - r->x0 + 1U);
    uint16_t bh = (uint16_t)(r->y1 - r->y0 + 1U);
    uint16_t tw = (uint16_t)(strlen(label) * (fsize / 2U));
    uint16_t tx = (bw > tw) ? (uint16_t)(r->x0 + (bw - tw) / 2U) : (uint16_t)(r->x0 + 2U);
    uint16_t ty = (bh > fsize) ? (uint16_t)(r->y0 + (bh - fsize) / 2U) : r->y0;

    lcd_fill(r->x0, r->y0, r->x1, r->y1, bg);
    lcd_draw_rectangle(r->x0, r->y0, r->x1, r->y1, bdr);
    cdraw_text(tx, ty, bw, fsize, label, fg);
}

static void cheat_build_keypad_grid(crect_t *out_keys, uint16_t x0, uint16_t x1, uint16_t y0, uint16_t row_h, uint16_t gap)
{
    uint16_t tot_w = (uint16_t)(x1 - x0 + 1U);
    uint16_t kw    = (uint16_t)((tot_w - 5U * gap) / 6U);
    uint8_t  r, c;

    for (r = 0; r < 3U; r++)
    {
        uint16_t ky0 = (uint16_t)(y0 + r * (row_h + gap));
        uint16_t ky1 = (uint16_t)(ky0 + row_h - 1U);
        for (c = 0; c < 6U; c++)
        {
            uint16_t kx0 = (uint16_t)(x0 + c * (kw + gap));
            uint16_t kx1 = (c == 5U) ? x1 : (uint16_t)(kx0 + kw - 1U);
            out_keys[r * 6U + c] = (crect_t){ kx0, ky0, kx1, ky1 };
        }
    }
}

static void cheat_compute_ui(cheat_ui_t *u)
{
    memset(u, 0, sizeof(*u));
    u->portrait = (lcddev.height >= 700U) ? 1U : 0U;
    u->fsize    = (lcddev.width >= 480U) ? 16U : 12U;

    if (u->portrait)
    {
        /* Spacious 480x800 Native Portrait Full-Screen Console Overlay */
        uint8_t c;
        u->rc_dlg       = (crect_t){   4,   6, 475, 793 };
        u->rc_tab_scan  = (crect_t){  10,  12, 181,  50 };
        u->rc_tab_code  = (crect_t){ 187,  12, 358,  50 };
        u->rc_close     = (crect_t){ 366,  12, 469,  50 };

        /* Tab 1: Smart 6502 RAM Value Scanner */
        u->rc_scan_val   = (crect_t){  10,  60, 281,  98 };
        u->rc_scan_base  = (crect_t){ 287,  60, 376,  98 };
        u->rc_scan_reset = (crect_t){ 382,  60, 469,  98 };
        cheat_build_keypad_grid(u->rc_key, 10, 469, 104, 38, 4);

        /* Filter Row 1 (3 wide buttons: 智能搜值 | 精确=原值 | 拍新快照) */
        for (c = 0; c < 3U; c++)
        {
            uint16_t fx0 = (uint16_t)(10U + c * 155U);
            uint16_t fx1 = (c == 2U) ? 469U : (uint16_t)(fx0 + 149U);
            u->rc_flt[c] = (crect_t){ fx0, 230, fx1, 267 };
        }
        /* Filter Row 2 (4 buttons: 减1(-1) | 变小 < | 变大 > | 不变 ==) */
        for (c = 0; c < 4U; c++)
        {
            uint16_t fx0 = (uint16_t)(10U + c * 116U);
            uint16_t fx1 = (c == 3U) ? 469U : (uint16_t)(fx0 + 111U);
            u->rc_flt[3U + c] = (crect_t){ fx0, 271, fx1, 308 };
        }

        u->rc_scan_hdr  = (crect_t){  10, 316, 316, 347 };
        u->rc_scan_prev = (crect_t){ 322, 316, 392, 347 };
        u->rc_scan_next = (crect_t){ 398, 316, 469, 347 };
        u->scan_lx0     = 10;
        u->scan_lx1     = 469;
        u->scan_ly0     = 351;
        u->scan_row_h   = 37;
        u->scan_rows    = 9;

        u->rc_act_info  = (crect_t){  10, 688, 469, 722 };
        u->rc_act_poke  = (crect_t){  10, 727, 145, 783 };
        u->rc_act_lock  = (crect_t){ 152, 727, 335, 783 };
        u->rc_act_edit  = (crect_t){ 342, 727, 469, 783 };

        /* Tab 2: VirtuaNES Cheat Code Builder, Classic Presets & 16-Slot List */
        u->rc_fld_addr    = (crect_t){  10,  60, 155, 100 };
        u->rc_fld_type    = (crect_t){ 162,  60, 311, 100 };
        u->rc_fld_val     = (crect_t){ 318,  60, 469, 100 };
        u->rc_live_peek   = (crect_t){  10, 104, 469, 128 };
        cheat_build_keypad_grid(u->rc_code_key, 10, 469, 132, 38, 4);

        u->rc_code_add    = (crect_t){  10, 258, 193, 300 };
        u->rc_code_preset = (crect_t){ 199, 258, 297, 300 };
        u->rc_code_all    = (crect_t){ 303, 258, 383, 300 };
        u->rc_code_clr    = (crect_t){ 389, 258, 469, 300 };
        u->rc_code_hdr    = (crect_t){  10, 306, 316, 337 };
        u->rc_code_prev   = (crect_t){ 322, 306, 392, 337 };
        u->rc_code_next   = (crect_t){ 398, 306, 469, 337 };
        u->code_lx0       = 10;
        u->code_lx1       = 469;
        u->code_ly0       = 342;
        u->code_row_h     = 54;
        u->code_rows      = 8;
    }
    else
    {
        /* 2-Column Landscape Adaptive Layout (800x480 / 480x320) */
        uint16_t w     = lcddev.width;
        uint16_t h     = lcddev.height;
        uint16_t mid   = (uint16_t)(w / 2U);
        uint16_t lx0   = 8U;
        uint16_t lx1   = (uint16_t)(mid - 6U);
        uint16_t rx0   = (uint16_t)(mid + 4U);
        uint16_t rx1   = (uint16_t)(w - 9U);
        uint16_t lw    = (uint16_t)(lx1 - lx0 + 1U);
        uint16_t rw    = (uint16_t)(rx1 - rx0 + 1U);
        uint16_t hdr_b = (h >= 440U) ? 42U : 30U;
        uint16_t kh    = (h >= 440U) ? 38U : 24U;
        uint16_t fy_r1 = (uint16_t)(hdr_b + 24U + 4U * (kh + 3U));
        uint16_t fy_r2 = (uint16_t)(fy_r1 + kh + 4U);
        uint8_t  c;

        u->rc_dlg       = (crect_t){ 3, 3, (uint16_t)(w - 4U), (uint16_t)(h - 4U) };
        u->rc_tab_scan  = (crect_t){ lx0, 7, (uint16_t)(lx0 + lw * 2U / 3U), hdr_b };
        u->rc_tab_code  = (crect_t){ (uint16_t)(lx0 + lw * 2U / 3U + 6U), 7, (uint16_t)(w - 116U), hdr_b };
        u->rc_close     = (crect_t){ (uint16_t)(w - 110U), 7, rx1, hdr_b };

        u->rc_scan_val   = (crect_t){ lx0, (uint16_t)(hdr_b + 8U), (uint16_t)(lx0 + lw / 2U), (uint16_t)(hdr_b + 8U + kh) };
        u->rc_scan_base  = (crect_t){ (uint16_t)(lx0 + lw / 2U + 4U), (uint16_t)(hdr_b + 8U), (uint16_t)(lx1 - lw / 4U), (uint16_t)(hdr_b + 8U + kh) };
        u->rc_scan_reset = (crect_t){ (uint16_t)(lx1 - lw / 4U + 4U), (uint16_t)(hdr_b + 8U), lx1, (uint16_t)(hdr_b + 8U + kh) };
        cheat_build_keypad_grid(u->rc_key, lx0, lx1, (uint16_t)(hdr_b + 14U + kh), kh, 4);

        for (c = 0; c < 3U; c++)
        {
            uint16_t fw  = (uint16_t)((lw - 8U) / 3U);
            uint16_t fx0 = (uint16_t)(lx0 + c * (fw + 4U));
            uint16_t fx1 = (c == 2U) ? lx1 : (uint16_t)(fx0 + fw - 1U);
            u->rc_flt[c] = (crect_t){ fx0, fy_r1, fx1, (uint16_t)(fy_r1 + kh - 1U) };
        }
        for (c = 0; c < 4U; c++)
        {
            uint16_t fw  = (uint16_t)((lw - 12U) / 4U);
            uint16_t fx0 = (uint16_t)(lx0 + c * (fw + 4U));
            uint16_t fx1 = (c == 3U) ? lx1 : (uint16_t)(fx0 + fw - 1U);
            u->rc_flt[3U + c] = (crect_t){ fx0, fy_r2, fx1, (uint16_t)(fy_r2 + kh - 1U) };
        }

        u->rc_scan_hdr  = (crect_t){ rx0, (uint16_t)(hdr_b + 8U), (uint16_t)(rx1 - 126U), (uint16_t)(hdr_b + 36U) };
        u->rc_scan_prev = (crect_t){ (uint16_t)(rx1 - 122U), (uint16_t)(hdr_b + 8U), (uint16_t)(rx1 - 63U), (uint16_t)(hdr_b + 36U) };
        u->rc_scan_next = (crect_t){ (uint16_t)(rx1 - 59U),  (uint16_t)(hdr_b + 8U), rx1, (uint16_t)(hdr_b + 36U) };
        u->scan_lx0     = rx0;
        u->scan_lx1     = rx1;
        u->scan_ly0     = (uint16_t)(hdr_b + 40U);
        u->scan_row_h   = (h >= 440U) ? 34U : 22U;
        u->scan_rows    = (uint16_t)((h - u->scan_ly0 - (2U * kh + 18U)) / u->scan_row_h);
        if (u->scan_rows < 3U) u->scan_rows = 3U;

        u->rc_act_info  = (crect_t){ rx0, (uint16_t)(h - 2U * kh - 12U), rx1, (uint16_t)(h - kh - 12U) };
        u->rc_act_poke  = (crect_t){ rx0, (uint16_t)(h - kh - 8U), (uint16_t)(rx0 + rw / 3U - 3U), (uint16_t)(h - 8U) };
        u->rc_act_lock  = (crect_t){ (uint16_t)(rx0 + rw / 3U + 1U), (uint16_t)(h - kh - 8U), (uint16_t)(rx1 - rw / 3U - 1U), (uint16_t)(h - 8U) };
        u->rc_act_edit  = (crect_t){ (uint16_t)(rx1 - rw / 3U + 3U), (uint16_t)(h - kh - 8U), rx1, (uint16_t)(h - 8U) };

        u->rc_fld_addr    = (crect_t){ lx0, (uint16_t)(hdr_b + 8U), (uint16_t)(lx0 + lw / 3U - 2U), (uint16_t)(hdr_b + 8U + kh) };
        u->rc_fld_type    = (crect_t){ (uint16_t)(lx0 + lw / 3U + 2U), (uint16_t)(hdr_b + 8U), (uint16_t)(lx1 - lw / 3U - 2U), (uint16_t)(hdr_b + 8U + kh) };
        u->rc_fld_val     = (crect_t){ (uint16_t)(lx1 - lw / 3U + 2U), (uint16_t)(hdr_b + 8U), lx1, (uint16_t)(hdr_b + 8U + kh) };
        u->rc_live_peek   = (crect_t){ lx0, (uint16_t)(hdr_b + 12U + kh), lx1, (uint16_t)(hdr_b + 34U + kh) };
        cheat_build_keypad_grid(u->rc_code_key, lx0, lx1, (uint16_t)(hdr_b + 38U + kh), kh, 4);

        u->rc_code_add    = (crect_t){ lx0, (uint16_t)(h - kh - 8U), (uint16_t)(lx0 + lw * 2U / 5U), (uint16_t)(h - 8U) };
        u->rc_code_preset = (crect_t){ (uint16_t)(lx0 + lw * 2U / 5U + 3U), (uint16_t)(h - kh - 8U), (uint16_t)(lx0 + lw * 3U / 5U), (uint16_t)(h - 8U) };
        u->rc_code_all    = (crect_t){ (uint16_t)(lx0 + lw * 3U / 5U + 3U), (uint16_t)(h - kh - 8U), (uint16_t)(lx0 + lw * 4U / 5U), (uint16_t)(h - 8U) };
        u->rc_code_clr    = (crect_t){ (uint16_t)(lx0 + lw * 4U / 5U + 3U), (uint16_t)(h - kh - 8U), lx1, (uint16_t)(h - 8U) };
        u->rc_code_hdr    = u->rc_scan_hdr;
        u->rc_code_prev   = u->rc_scan_prev;
        u->rc_code_next   = u->rc_scan_next;
        u->code_lx0       = rx0;
        u->code_lx1       = rx1;
        u->code_ly0       = (uint16_t)(hdr_b + 40U);
        u->code_row_h     = (h >= 440U) ? 44U : 28U;
        u->code_rows      = (uint16_t)((h - u->code_ly0 - 10U) / u->code_row_h);
        if (u->code_rows < 3U) u->code_rows = 3U;
    }
}

static void cheat_draw_keypad(const crect_t *keys, uint8_t fsize, uint8_t dim_hex_af, uint8_t use_clr_text)
{
    static const char *const hex_cap[16] = {
        "0", "1", "2", "3", "4", "5", "6", "7",
        "8", "9", "A", "B", "C", "D", "E", "F"
    };
    uint8_t i;

    for (i = 0; i < 16U; i++)
    {
        uint8_t dim = (dim_hex_af && i >= 10U) ? 1U : 0U;
        cdraw_btn(&keys[i], hex_cap[i],
                  dim ? CCOL_BTN_KEY_DIM : CCOL_BTN_KEY,
                  CCOL_BORDER,
                  dim ? CCOL_TXT_DIM : CCOL_TXT_MAIN,
                  fsize);
    }

    cdraw_btn(&keys[16],
              (g_nes_font_avail && fsize == 16U) ? "\xCD\xCB\xB8\xF1" : "<-",
              CCOL_BTN_IDLE, CCOL_BORDER, CCOL_TXT_GOLD, fsize);
    cdraw_btn(&keys[17],
              (g_nes_font_avail && fsize == 16U)
                  ? (use_clr_text ? "\xC7\xE5\xBF\xD5" : "\xC7\xE5\xC1\xE3")
                  : "CLR",
              CCOL_BTN_IDLE, CCOL_BORDER, CCOL_TXT_CYAN, fsize);
}

static void cheat_draw_header(const cheat_ui_t *u)
{
    char tab2_lbl[28];

    if (g_nes_font_avail && u->fsize == 16U)
    {
        snprintf(tab2_lbl, sizeof(tab2_lbl), "\xBD\xF0\xCA\xD6\xD6\xB8\xC2\xEB(%u)", (unsigned)s_active_cheat_cnt);
    }
    else
    {
        snprintf(tab2_lbl, sizeof(tab2_lbl), "CHEATS(%u)", (unsigned)s_active_cheat_cnt);
    }

    cdraw_btn(&u->rc_tab_scan,
              (g_nes_font_avail && u->fsize == 16U) ? "\xC4\xDA\xB4\xE6\xCB\xD1\xCB\xF7" : "RAM SCAN",
              (s_cur_tab == 0U) ? CCOL_TAB_SCAN_ACT : CCOL_TAB_IDLE,
              (s_cur_tab == 0U) ? CCOL_TXT_CYAN : CCOL_BORDER,
              (s_cur_tab == 0U) ? CCOL_TXT_CYAN : CCOL_TXT_DIM,
              u->fsize);

    cdraw_btn(&u->rc_tab_code, tab2_lbl,
              (s_cur_tab == 1U) ? CCOL_TAB_CODE_ACT : CCOL_TAB_IDLE,
              (s_cur_tab == 1U) ? CCOL_TXT_GOLD : CCOL_BORDER,
              (s_cur_tab == 1U) ? CCOL_TXT_GOLD : CCOL_TXT_DIM,
              u->fsize);

    cdraw_btn(&u->rc_close,
              (g_nes_font_avail && u->fsize == 16U) ? "\xB7\xB5\xBB\xD8" : "GAME",
              CCOL_BTN_CLOSE, CCOL_TXT_MAIN, CCOL_TXT_MAIN, u->fsize);
}

static void cheat_draw_scan_list_and_footer(const cheat_ui_t *u)
{
    char     buf[88];
    uint16_t r;
    uint8_t  v8       = (uint8_t)(s_scan_input & 0xFFU);
    uint16_t cur_page = (uint16_t)(s_scan_page_top / u->scan_rows + 1U);
    uint16_t tot_page = (s_cand_cnt > 0U) ? (uint16_t)((s_cand_cnt + u->scan_rows - 1U) / u->scan_rows) : 1U;

    /* Candidate Count Header + Page Indicator */
    lcd_fill(u->rc_scan_hdr.x0, u->rc_scan_hdr.y0, u->rc_scan_hdr.x1, u->rc_scan_hdr.y1, CCOL_HEADER);
    if (s_toast_msg[0] != '\0')
    {
        cdraw_text((uint16_t)(u->rc_scan_hdr.x0 + 4U),
                   (uint16_t)(u->rc_scan_hdr.y0 + (u->rc_scan_hdr.y1 - u->rc_scan_hdr.y0 + 1U - u->fsize) / 2U),
                   (uint16_t)(u->rc_scan_hdr.x1 - u->rc_scan_hdr.x0 - 6U),
                   u->fsize, s_toast_msg, s_toast_col);
    }
    else
    {
        if (g_nes_font_avail && u->fsize == 16U)
        {
            snprintf(buf, sizeof(buf), "\xBA\xF2\xD1\xA1:%u  (%u/%u\xD2\xB3)",
                     (unsigned)s_cand_cnt, (unsigned)cur_page, (unsigned)tot_page);
        }
        else
        {
            snprintf(buf, sizeof(buf), "MATCH:%u (P%u/%u)",
                     (unsigned)s_cand_cnt, (unsigned)cur_page, (unsigned)tot_page);
        }
        cdraw_text((uint16_t)(u->rc_scan_hdr.x0 + 6U),
                   (uint16_t)(u->rc_scan_hdr.y0 + (u->rc_scan_hdr.y1 - u->rc_scan_hdr.y0 + 1U - u->fsize) / 2U),
                   (uint16_t)(u->rc_scan_hdr.x1 - u->rc_scan_hdr.x0 - 8U),
                   u->fsize, buf, CCOL_TXT_GOLD);
    }

    cdraw_btn(&u->rc_scan_prev,
              (g_nes_font_avail && u->fsize == 16U) ? "\xC9\xCF\xD2\xB3" : "PG-",
              CCOL_BTN_IDLE, CCOL_BORDER, CCOL_TXT_MAIN, u->fsize);
    cdraw_btn(&u->rc_scan_next,
              (g_nes_font_avail && u->fsize == 16U) ? "\xCF\xC2\xD2\xB3" : "PG+",
              CCOL_BTN_IDLE, CCOL_BORDER, CCOL_TXT_MAIN, u->fsize);

    /* Priority-Sorted Candidate Rows */
    for (r = 0; r < u->scan_rows; r++)
    {
        uint16_t ry0  = (uint16_t)(u->scan_ly0 + r * u->scan_row_h);
        uint16_t ry1  = (uint16_t)(ry0 + u->scan_row_h - 2U);
        uint16_t nth  = (uint16_t)(s_scan_page_top + r);
        uint16_t lidx = scan_get_display_idx(nth);

        if (lidx != 0xFFFFU)
        {
            uint16_t addr   = scan_idx_to_addr(lidx);
            uint8_t  live_v = scan_read_live_idx(lidx);
            uint8_t  snap_v = s_scan_snap[lidx];
            /* If RAM changed since last filter (e.g. just reopened after losing a life), show snap->live;
             * otherwise show the transition prev->snap that matched the most recent filter! */
            uint8_t  old_v  = (live_v != snap_v) ? snap_v : s_scan_prev[lidx];
            uint8_t  tags   = s_scan_tags[lidx];
            int16_t  cslot  = find_cheat_by_addr(addr);
            uint8_t  is_sel = (addr == s_sel_addr) ? 1U : 0U;
            uint16_t rbg    = is_sel ? CCOL_ROW_SEL : ((r & 1U) ? CCOL_ROW_ODD : CCOL_ROW_EVEN);
            uint16_t rfg    = is_sel ? CCOL_TXT_GOLD : ((old_v != live_v) ? CCOL_TXT_CYAN : CCOL_TXT_MAIN);
            uint16_t ty     = (uint16_t)(ry0 + (u->scan_row_h - 1U - u->fsize) / 2U);
            const char *hint = "";

            if (cslot >= 0 && s_cheats[cslot].enabled)
            {
                hint = (g_nes_font_avail && u->fsize == 16U) ? " [\xD2\xD1\xCB\xF8]" : " [LCK]";
            }
            else if ((tags & TAG_OFF_M1) && !(tags & TAG_OFF_0) && s_scan_round > 0U)
            {
                hint = (g_nes_font_avail && u->fsize == 16U) ? " [\xC6\xC1\xCF\xD4-1]" : " [N-1]";
            }
            else if ((tags & TAG_OFF_P1) && !(tags & TAG_OFF_0) && s_scan_round > 0U)
            {
                hint = (g_nes_font_avail && u->fsize == 16U) ? " [\xC6\xC1\xCF\xD4+1]" : " [N+1]";
            }

            lcd_fill(u->scan_lx0, ry0, u->scan_lx1, ry1, rbg);
            if (is_sel)
            {
                lcd_draw_rectangle(u->scan_lx0, ry0, u->scan_lx1, ry1, CCOL_TXT_CYAN);
            }

            if (g_nes_font_avail && u->fsize == 16U)
            {
                snprintf(buf, sizeof(buf), "$%04X [%s] \xBE\xC9:%u->\xCF\xD6:%u (0x%02X)%s",
                         (unsigned)addr,
                         (addr < 0x2000U) ? "RAM" : "WRM",
                         (unsigned)old_v, (unsigned)live_v, (unsigned)live_v, hint);
            }
            else
            {
                snprintf(buf, sizeof(buf), "$%04X %u->%u(0x%02X)%s",
                         (unsigned)addr, (unsigned)old_v, (unsigned)live_v, (unsigned)live_v, hint);
            }
            cdraw_text((uint16_t)(u->scan_lx0 + 6U), ty,
                       (uint16_t)(u->scan_lx1 - u->scan_lx0 - 10U), u->fsize, buf,
                       (cslot >= 0 && s_cheats[cslot].enabled) ? CCOL_TXT_GREEN : rfg);
        }
        else
        {
            lcd_fill(u->scan_lx0, ry0, u->scan_lx1, ry1, CCOL_PANEL);
            if (r == 0U && s_cand_cnt == 0U)
            {
                cdraw_text((uint16_t)(u->scan_lx0 + 8U),
                           (uint16_t)(ry0 + (u->scan_row_h - u->fsize) / 2U),
                           (uint16_t)(u->scan_lx1 - u->scan_lx0 - 12U), u->fsize,
                           (g_nes_font_avail && u->fsize == 16U)
                               ? "\xCE\xDE\xC6\xA5\xC5\xE4\xB5\xD8\xD6\xB7,\xC7\xEB\xB5\xE3[\xD6\xD8\xD6\xC3]\xD6\xD8\xD0\xC2\xCB\xD1\xCB\xF7"
                               : "No match! Tap [RST] to restart scan.",
                           CCOL_TXT_RED);
            }
        }
    }

    /* Bottom Action Strip on Selected Address */
    lcd_fill(u->rc_act_info.x0, u->rc_act_info.y0, u->rc_act_info.x1, u->rc_act_info.y1, CCOL_HEADER);
    lcd_draw_rectangle(u->rc_act_info.x0, u->rc_act_info.y0, u->rc_act_info.x1, u->rc_act_info.y1, CCOL_BORDER);
    {
        uint8_t cur_sel = nes_cheat_peek8(s_sel_addr);
        if (g_nes_font_avail && u->fsize == 16U)
        {
            snprintf(buf, sizeof(buf), "\xC4\xBF\xB1\xEA:$%04X(\xCF\xD6:%u)  \xD0\xB4\xC8\xEB:%u(0x%02X)",
                     (unsigned)s_sel_addr, (unsigned)cur_sel, (unsigned)v8, (unsigned)v8);
        }
        else
        {
            snprintf(buf, sizeof(buf), "ADDR:$%04X(%u) -> VAL:%u(0x%02X)",
                     (unsigned)s_sel_addr, (unsigned)cur_sel, (unsigned)v8, (unsigned)v8);
        }
        cdraw_text((uint16_t)(u->rc_act_info.x0 + 8U),
                   (uint16_t)(u->rc_act_info.y0 + (u->rc_act_info.y1 - u->rc_act_info.y0 + 1U - u->fsize) / 2U),
                   (uint16_t)(u->rc_act_info.x1 - u->rc_act_info.x0 - 12U),
                   u->fsize, buf, CCOL_TXT_CYAN);
    }

    cdraw_btn(&u->rc_act_poke,
              (g_nes_font_avail && u->fsize == 16U) ? "\xB5\xA5\xB4\xCE\xB8\xC4" : "POKE",
              CCOL_BTN_AMBER, CCOL_TXT_GOLD, CCOL_TXT_GOLD, u->fsize);
    cdraw_btn(&u->rc_act_lock,
              (g_nes_font_avail && u->fsize == 16U) ? "\xCB\xF8\xB6\xA8\xBD\xF0\xCA\xD6\xD6\xB8" : "LOCK",
              CCOL_BTN_GREEN, CCOL_TXT_GREEN, CCOL_TXT_MAIN, u->fsize);
    cdraw_btn(&u->rc_act_edit,
              (g_nes_font_avail && u->fsize == 16U) ? "\xB4\xFA\xC2\xEB\xD2\xB3" : "EDIT",
              CCOL_BTN_IDLE, CCOL_BORDER, CCOL_TXT_CYAN, u->fsize);
}

static void cheat_draw_scan_input_bar(const cheat_ui_t *u)
{
    char    vbuf[48];
    uint8_t v8 = (uint8_t)(s_scan_input & 0xFFU);

    if (s_scan_hex_mode)
    {
        snprintf(vbuf, sizeof(vbuf), "HEX: 0x%02X  (DEC:%u)", (unsigned)v8, (unsigned)v8);
    }
    else
    {
        snprintf(vbuf, sizeof(vbuf), "DEC: %u  (0x%02X)", (unsigned)v8, (unsigned)v8);
    }

    cdraw_btn(&u->rc_scan_val, vbuf, CCOL_PANEL, CCOL_TXT_CYAN, CCOL_TXT_GOLD, u->fsize);
    cdraw_btn(&u->rc_scan_base,
              (g_nes_font_avail && u->fsize == 16U)
                  ? (s_scan_hex_mode ? "\xCA\xAE\xC1\xF9\xBD\xF8" : "\xCA\xAE\xBD\xF8\xD6\xC6")
                  : (s_scan_hex_mode ? "HEX" : "DEC"),
              s_scan_hex_mode ? CCOL_TAB_CODE_ACT : CCOL_TAB_SCAN_ACT,
              CCOL_BORDER, CCOL_TXT_MAIN, u->fsize);
    cdraw_btn(&u->rc_scan_reset,
              (g_nes_font_avail && u->fsize == 16U) ? "\xD6\xD8\xD6\xC3" : "RST",
              CCOL_BTN_CLOSE, CCOL_BORDER, CCOL_TXT_MAIN, u->fsize);
}

static void cheat_draw_tab_scan(const cheat_ui_t *u)
{
    static const char *const flt_zh[7] = {
        "\xD6\xC7\xC4\xDC\xCB\xD1\xD6\xB5", "\xBE\xAB\xC8\xB7=\xD4\xAD\xD6\xB5", "\xC5\xC4\xD0\xC2\xBF\xEC\xD5\xD5",
        "\xBC\xF5" "1(-1)",                 "\xB1\xE4\xD0\xA1 <",                "\xB1\xE4\xB4\xF3 >",
        "\xB2\xBB\xB1\xE4 =="
    };
    static const char *const flt_en[7] = {
        "SMART=N", "RAW==N", "SNAP", "-1", "DEC<", "INC>", "SAME"
    };
    uint8_t i;

    cheat_draw_scan_input_bar(u);
    cheat_draw_keypad(u->rc_key, u->fsize, (uint8_t)(!s_scan_hex_mode), 0U);

    for (i = 0; i < 7U; i++)
    {
        uint16_t bg = (i == 0U) ? CCOL_BTN_GREEN
                    : ((i == 3U) ? CCOL_TAB_CODE_ACT
                    : ((i < 3U) ? CCOL_TAB_SCAN_ACT : CCOL_BTN_FLT));
        uint16_t fg = (i == 0U || i == 3U) ? CCOL_TXT_GOLD : CCOL_TXT_MAIN;
        cdraw_btn(&u->rc_flt[i],
                  (g_nes_font_avail && u->fsize == 16U) ? flt_zh[i] : flt_en[i],
                  bg, (i == 0U) ? CCOL_TXT_GREEN : CCOL_BORDER, fg, u->fsize);
    }

    cheat_draw_scan_list_and_footer(u);
}

static void cheat_draw_code_fields(const cheat_ui_t *u)
{
    char abuf[24], tbuf[24], vbuf[24], pbuf[72];
    uint8_t live1 = nes_cheat_peek8(s_code_addr);

    if (g_nes_font_avail && u->fsize == 16U)
    {
        snprintf(abuf, sizeof(abuf), "\xB5\xD8\xD6\xB7:$%04X", (unsigned)s_code_addr);
        if (s_code_op == CHEAT_OP_LOCK_1B)      strcpy(tbuf, "01:\xCB\xF8" "1\xD7\xD6\xBD\xDA");
        else if (s_code_op == CHEAT_OP_LOCK_2B) strcpy(tbuf, "02:\xCB\xF8" "2\xD7\xD6\xBD\xDA");
        else                                    strcpy(tbuf, "00:\xB5\xA5\xB4\xCE\xD0\xB4");

        if (s_code_op == CHEAT_OP_LOCK_2B)
        {
            snprintf(vbuf, sizeof(vbuf), "\xCA\xFD\xD6\xB5:%04X", (unsigned)s_code_val);
        }
        else
        {
            snprintf(vbuf, sizeof(vbuf), "\xCA\xFD\xD6\xB5:%02X(%u)",
                     (unsigned)(s_code_val & 0xFFU), (unsigned)(s_code_val & 0xFFU));
        }
    }
    else
    {
        snprintf(abuf, sizeof(abuf), "A:$%04X", (unsigned)s_code_addr);
        if (s_code_op == CHEAT_OP_LOCK_1B)      strcpy(tbuf, "01:LCK1B");
        else if (s_code_op == CHEAT_OP_LOCK_2B) strcpy(tbuf, "02:LCK2B");
        else                                    strcpy(tbuf, "00:ONCE");

        if (s_code_op == CHEAT_OP_LOCK_2B)
        {
            snprintf(vbuf, sizeof(vbuf), "V:%04X", (unsigned)s_code_val);
        }
        else
        {
            snprintf(vbuf, sizeof(vbuf), "V:%02X(%u)",
                     (unsigned)(s_code_val & 0xFFU), (unsigned)(s_code_val & 0xFFU));
        }
    }

    cdraw_btn(&u->rc_fld_addr, abuf,
              (s_code_focus == 0U) ? CCOL_ROW_SEL : CCOL_PANEL,
              (s_code_focus == 0U) ? CCOL_TXT_GOLD : CCOL_BORDER,
              CCOL_TXT_GOLD, u->fsize);

    cdraw_btn(&u->rc_fld_type, tbuf,
              CCOL_TAB_CODE_ACT, CCOL_BORDER, CCOL_TXT_CYAN, u->fsize);

    cdraw_btn(&u->rc_fld_val, vbuf,
              (s_code_focus == 1U) ? CCOL_ROW_SEL : CCOL_PANEL,
              (s_code_focus == 1U) ? CCOL_TXT_GOLD : CCOL_BORDER,
              CCOL_TXT_GREEN, u->fsize);

    lcd_fill(u->rc_live_peek.x0, u->rc_live_peek.y0, u->rc_live_peek.x1, u->rc_live_peek.y1, CCOL_HEADER);
    if (s_toast_msg[0] != '\0')
    {
        cdraw_text((uint16_t)(u->rc_live_peek.x0 + 6U),
                   (uint16_t)(u->rc_live_peek.y0 + (u->rc_live_peek.y1 - u->rc_live_peek.y0 + 1U - u->fsize) / 2U),
                   (uint16_t)(u->rc_live_peek.x1 - u->rc_live_peek.x0 - 8U),
                   u->fsize, s_toast_msg, s_toast_col);
    }
    else
    {
        snprintf(pbuf, sizeof(pbuf), "[$%04X %s] = 0x%02X (%u)   VirtuaNES: %04X-%02u-%02X",
                 (unsigned)s_code_addr, addr_region_tag(s_code_addr),
                 (unsigned)live1, (unsigned)live1,
                 (unsigned)s_code_addr, (unsigned)s_code_op,
                 (unsigned)((s_code_op == CHEAT_OP_LOCK_2B) ? s_code_val : (s_code_val & 0xFFU)));
        cdraw_text((uint16_t)(u->rc_live_peek.x0 + 6U),
                   (uint16_t)(u->rc_live_peek.y0 + (u->rc_live_peek.y1 - u->rc_live_peek.y0 + 1U - 12U) / 2U),
                   (uint16_t)(u->rc_live_peek.x1 - u->rc_live_peek.x0 - 8U),
                   12U, pbuf, CCOL_TXT_CYAN);
    }
}

static void cheat_draw_code_list(const cheat_ui_t *u)
{
    char     buf[72];
    uint16_t r;
    uint16_t del_w = (u->fsize == 16U) ? 54U : 40U;

    lcd_fill(u->rc_code_hdr.x0, u->rc_code_hdr.y0, u->rc_code_hdr.x1, u->rc_code_hdr.y1, CCOL_HEADER);
    if (g_nes_font_avail && u->fsize == 16U)
    {
        snprintf(buf, sizeof(buf), "\xBD\xF0\xCA\xD6\xD6\xB8: %u / %u",
                 (unsigned)s_cheat_cnt, (unsigned)NES_MAX_CHEATS);
    }
    else
    {
        snprintf(buf, sizeof(buf), "SLOTS: %u/%u", (unsigned)s_cheat_cnt, (unsigned)NES_MAX_CHEATS);
    }
    cdraw_text((uint16_t)(u->rc_code_hdr.x0 + 6U),
               (uint16_t)(u->rc_code_hdr.y0 + (u->rc_code_hdr.y1 - u->rc_code_hdr.y0 + 1U - u->fsize) / 2U),
               (uint16_t)(u->rc_code_hdr.x1 - u->rc_code_hdr.x0 - 8U),
               u->fsize, buf, CCOL_TXT_GOLD);

    cdraw_btn(&u->rc_code_prev,
              (g_nes_font_avail && u->fsize == 16U) ? "\xC9\xCF\xD2\xB3" : "PG-",
              CCOL_BTN_IDLE, CCOL_BORDER, CCOL_TXT_MAIN, u->fsize);
    cdraw_btn(&u->rc_code_next,
              (g_nes_font_avail && u->fsize == 16U) ? "\xCF\xC2\xD2\xB3" : "PG+",
              CCOL_BTN_IDLE, CCOL_BORDER, CCOL_TXT_MAIN, u->fsize);

    for (r = 0; r < u->code_rows; r++)
    {
        uint16_t idx = (uint16_t)(s_code_page_top + r);
        uint16_t ry0 = (uint16_t)(u->code_ly0 + r * u->code_row_h);
        uint16_t ry1 = (uint16_t)(ry0 + u->code_row_h - 3U);

        if (idx < s_cheat_cnt)
        {
            const nes_cheat_slot_t *cs = &s_cheats[idx];
            crect_t rc_tog = { u->code_lx0, ry0, (uint16_t)(u->code_lx1 - del_w - 4U), ry1 };
            crect_t rc_del = { (uint16_t)(u->code_lx1 - del_w), ry0, u->code_lx1, ry1 };
            uint16_t ty    = (uint16_t)(ry0 + (ry1 - ry0 + 1U - u->fsize) / 2U);

            lcd_fill(rc_tog.x0, rc_tog.y0, rc_tog.x1, rc_tog.y1,
                     cs->enabled ? 0x09A3U : CCOL_ROW_ODD);
            lcd_draw_rectangle(rc_tog.x0, rc_tog.y0, rc_tog.x1, rc_tog.y1,
                               cs->enabled ? CCOL_TXT_GREEN : CCOL_BORDER);

            if (cs->op == CHEAT_OP_LOCK_2B)
            {
                snprintf(buf, sizeof(buf), "#%02u %04X-02-%04X [%s] %s",
                         (unsigned)(idx + 1U), (unsigned)cs->addr, (unsigned)cs->val,
                         addr_region_tag(cs->addr),
                         cs->enabled
                             ? ((g_nes_font_avail && u->fsize == 16U) ? "\xBF\xAA\xC6\xF4" : "ON")
                             : ((g_nes_font_avail && u->fsize == 16U) ? "\xD4\xDD\xCD\xA3" : "OFF"));
            }
            else
            {
                snprintf(buf, sizeof(buf), "#%02u %04X-01-%02X(%u) [%s] %s",
                         (unsigned)(idx + 1U), (unsigned)cs->addr,
                         (unsigned)(cs->val & 0xFFU), (unsigned)(cs->val & 0xFFU),
                         addr_region_tag(cs->addr),
                         cs->enabled
                             ? ((g_nes_font_avail && u->fsize == 16U) ? "\xBF\xAA\xC6\xF4" : "ON")
                             : ((g_nes_font_avail && u->fsize == 16U) ? "\xD4\xDD\xCD\xA3" : "OFF"));
            }

            cdraw_text((uint16_t)(rc_tog.x0 + 8U), ty,
                       (uint16_t)(rc_tog.x1 - rc_tog.x0 - 10U), u->fsize, buf,
                       cs->enabled ? CCOL_TXT_GREEN : CCOL_TXT_DIM);

            cdraw_btn(&rc_del,
                      (g_nes_font_avail && u->fsize == 16U) ? "\xC9\xBE" : "DEL",
                      CCOL_BTN_CLOSE, CCOL_BORDER, CCOL_TXT_MAIN, u->fsize);
        }
        else
        {
            lcd_fill(u->code_lx0, ry0, u->code_lx1, ry1, CCOL_PANEL);
            if (r == 0U && s_cheat_cnt == 0U)
            {
                cdraw_text((uint16_t)(u->code_lx0 + 8U),
                           (uint16_t)(ry0 + (ry1 - ry0 + 1U - u->fsize) / 2U),
                           (uint16_t)(u->code_lx1 - u->code_lx0 - 12U), u->fsize,
                           (g_nes_font_avail && u->fsize == 16U)
                               ? "\xD4\xDD\xCE\xDE\xCA\xFD\xCC\xF5\xBD\xF0\xCA\xD6\xD6\xB8,\xBF\xC9\xB5\xE3[\xBE\xAD\xB5\xE4\xD4\xA4\xC9\xE8]\xBB\xF2\xCA\xE4\xC8\xEB\xCC\xED\xBC\xD3"
                               : "No cheats yet. Tap [PRESET] or add above!",
                           CCOL_TXT_DIM);
            }
        }
    }
}

static void cheat_draw_tab_code(const cheat_ui_t *u)
{
    cheat_draw_code_fields(u);
    cheat_draw_keypad(u->rc_code_key, u->fsize, 0U, 1U);

    cdraw_btn(&u->rc_code_add,
              (g_nes_font_avail && u->fsize == 16U)
                  ? ((s_code_op == CHEAT_OP_ONCE_1B) ? "\xB5\xA5\xB4\xCE\xD0\xB4" : "\xCC\xED\xBC\xD3/\xB8\xFC\xD0\xC2\xBD\xF0\xCA\xD6\xD6\xB8")
                  : ((s_code_op == CHEAT_OP_ONCE_1B) ? "ONCE" : "+ ADD/LOCK"),
              (s_code_op == CHEAT_OP_ONCE_1B) ? CCOL_BTN_AMBER : CCOL_BTN_GREEN,
              CCOL_TXT_MAIN, CCOL_TXT_MAIN, u->fsize);

    cdraw_btn(&u->rc_code_preset,
              (g_nes_font_avail && u->fsize == 16U) ? "\xBE\xAD\xB5\xE4\xD4\xA4\xC9\xE8" : "PRESET",
              CCOL_TAB_CODE_ACT, CCOL_TXT_GOLD, CCOL_TXT_GOLD, u->fsize);

    cdraw_btn(&u->rc_code_all,
              (g_nes_font_avail && u->fsize == 16U) ? "\xC8\xAB\xBF\xAA\xB9\xD8" : "ALL",
              CCOL_BTN_IDLE, CCOL_BORDER, CCOL_TXT_CYAN, u->fsize);

    cdraw_btn(&u->rc_code_clr,
              (g_nes_font_avail && u->fsize == 16U) ? "\xC8\xAB\xC7\xE5\xBF\xD5" : "CLR",
              CCOL_BTN_CLOSE, CCOL_BORDER, CCOL_TXT_MAIN, u->fsize);

    cheat_draw_code_list(u);
}

static void cheat_draw_all(const cheat_ui_t *u)
{
    uint16_t div_y = (uint16_t)(u->rc_tab_scan.y1 + 4U);

    lcd_fill(u->rc_dlg.x0, u->rc_dlg.y0, u->rc_dlg.x1, u->rc_dlg.y1, CCOL_BG);
    lcd_draw_rectangle(u->rc_dlg.x0, u->rc_dlg.y0, u->rc_dlg.x1, u->rc_dlg.y1, CCOL_TXT_CYAN);
    lcd_draw_rectangle((uint16_t)(u->rc_dlg.x0 + 1U), (uint16_t)(u->rc_dlg.y0 + 1U),
                       (uint16_t)(u->rc_dlg.x1 - 1U), (uint16_t)(u->rc_dlg.y1 - 1U), CCOL_BORDER);
    lcd_draw_line((uint16_t)(u->rc_dlg.x0 + 2U), div_y, (uint16_t)(u->rc_dlg.x1 - 2U), div_y, CCOL_BORDER);

    cheat_draw_header(u);
    if (s_cur_tab == 0U)
    {
        cheat_draw_tab_scan(u);
    }
    else
    {
        cheat_draw_tab_code(u);
    }
}

static void cheat_wait_touch_release(void)
{
    uint16_t guard = 0;
    uint8_t  k;
    /* Flush gt9xxx_scan 10-call internal throttle so real I2C status is sampled immediately */
    for (k = 0; k < 10U; k++)
    {
        tp_dev.scan(0);
    }
    while (guard < 250U)
    {
        tp_dev.scan(0);
        if ((tp_dev.sta & TP_PRES_DOWN) == 0U)
        {
            break;
        }
        delay_ms(4);
        guard++;
    }
}

/* =========================================================================================
 * 4. Interactive Modal Touch Loop
 * ========================================================================================= */

void nes_cheat_open_dialog(void)
{
    cheat_ui_t ui;
    uint8_t    touch_down = 0;

    lcd_set_window(0, 0, lcddev.width, lcddev.height);
    cheat_wait_touch_release();

    if (!s_scan_ready)
    {
        scan_reset_all();
    }
    else
    {
        /* Refresh priority sort using live RAM vs last snapshot so changed addresses jump to #1! */
        scan_rebuild_display_order(1U);
    }

    s_toast_msg[0]     = '\0';
    s_scan_input_fresh = 1U;
    s_code_fresh       = 1U;

    cheat_compute_ui(&ui);
    cheat_draw_all(&ui);

    while (1)
    {
        uint8_t key = key_scan(0);
        if (key == WKUP_PRES)
        {
            break;
        }

        tp_dev.scan(0);
        if (tp_dev.sta & TP_PRES_DOWN)
        {
            if (!touch_down && tp_dev.x[0] < lcddev.width && tp_dev.y[0] < lcddev.height)
            {
                uint16_t tx = tp_dev.x[0];
                uint16_t ty = tp_dev.y[0];
                uint8_t  i;
                touch_down = 1U;

                if (crect_hit(&ui.rc_close, tx, ty))
                {
                    break;
                }
                if (crect_hit(&ui.rc_tab_scan, tx, ty))
                {
                    if (s_cur_tab != 0U)
                    {
                        s_cur_tab      = 0U;
                        s_toast_msg[0] = '\0';
                        cheat_draw_all(&ui);
                    }
                    continue;
                }
                if (crect_hit(&ui.rc_tab_code, tx, ty))
                {
                    if (s_cur_tab != 1U)
                    {
                        s_cur_tab      = 1U;
                        s_code_fresh   = 1U;
                        s_toast_msg[0] = '\0';
                        cheat_draw_all(&ui);
                    }
                    continue;
                }

                /* Tab 1: Smart 6502 RAM Value Scanner */
                if (s_cur_tab == 0U)
                {
                    uint8_t handled = 0U;

                    if (crect_hit(&ui.rc_scan_base, tx, ty))
                    {
                        s_scan_hex_mode    = (uint8_t)(!s_scan_hex_mode);
                        s_scan_input_fresh = 1U;
                        cheat_draw_scan_input_bar(&ui);
                        cheat_draw_keypad(ui.rc_key, ui.fsize, (uint8_t)(!s_scan_hex_mode), 0U);
                        continue;
                    }
                    if (crect_hit(&ui.rc_scan_reset, tx, ty))
                    {
                        scan_reset_all();
                        s_toast_msg[0] = '\0';
                        cheat_draw_scan_list_and_footer(&ui);
                        continue;
                    }

                    /* Keypad 0..F, Backspace, Clear */
                    for (i = 0; i < 18U; i++)
                    {
                        if (crect_hit(&ui.rc_key[i], tx, ty))
                        {
                            s_toast_msg[0] = '\0';
                            if (i < 16U)
                            {
                                if (!s_scan_hex_mode && i >= 10U)
                                {
                                    handled = 1U;
                                    break;
                                }
                                if (s_scan_input_fresh)
                                {
                                    s_scan_input       = i;
                                    s_scan_input_fresh = 0U;
                                }
                                else if (s_scan_hex_mode)
                                {
                                    s_scan_input = ((s_scan_input << 4) | i) & 0xFFUL;
                                }
                                else
                                {
                                    uint32_t nv = s_scan_input * 10UL + i;
                                    s_scan_input = (nv > 255UL) ? 255UL : nv;
                                }
                            }
                            else if (i == 16U)
                            {
                                s_scan_input       = s_scan_hex_mode ? (s_scan_input >> 4) : (s_scan_input / 10UL);
                                s_scan_input_fresh = 0U;
                            }
                            else
                            {
                                s_scan_input       = 0UL;
                                s_scan_input_fresh = 1U;
                            }
                            cheat_draw_scan_input_bar(&ui);
                            cheat_draw_scan_list_and_footer(&ui);
                            handled = 1U;
                            break;
                        }
                    }
                    if (handled) continue;

                    /* 7 Filter Buttons */
                    for (i = 0; i < 7U; i++)
                    {
                        if (crect_hit(&ui.rc_flt[i], tx, ty))
                        {
                            s_toast_msg[0] = '\0';
                            scan_run_filter((scan_filter_t)i, (uint8_t)(s_scan_input & 0xFFU));
                            s_scan_input_fresh = 1U;
                            cheat_draw_scan_list_and_footer(&ui);
                            handled = 1U;
                            break;
                        }
                    }
                    if (handled) continue;

                    /* Candidate Pagination */
                    if (crect_hit(&ui.rc_scan_prev, tx, ty))
                    {
                        s_toast_msg[0] = '\0';
                        s_scan_page_top = (s_scan_page_top >= ui.scan_rows)
                                        ? (uint16_t)(s_scan_page_top - ui.scan_rows) : 0U;
                        cheat_draw_scan_list_and_footer(&ui);
                        continue;
                    }
                    if (crect_hit(&ui.rc_scan_next, tx, ty))
                    {
                        s_toast_msg[0] = '\0';
                        if ((uint32_t)s_scan_page_top + ui.scan_rows < s_cand_cnt)
                        {
                            s_scan_page_top = (uint16_t)(s_scan_page_top + ui.scan_rows);
                            cheat_draw_scan_list_and_footer(&ui);
                        }
                        continue;
                    }

                    /* Tap on Candidate Row -> Select Address */
                    if (tx >= ui.scan_lx0 && tx <= ui.scan_lx1 &&
                        ty >= ui.scan_ly0 && ty < (uint16_t)(ui.scan_ly0 + ui.scan_rows * ui.scan_row_h))
                    {
                        uint16_t row  = (uint16_t)((ty - ui.scan_ly0) / ui.scan_row_h);
                        uint16_t lidx = scan_get_display_idx((uint16_t)(s_scan_page_top + row));
                        if (lidx != 0xFFFFU)
                        {
                            s_sel_addr         = scan_idx_to_addr(lidx);
                            s_scan_input_fresh = 1U;
                            s_toast_msg[0]     = '\0';
                            cheat_draw_scan_list_and_footer(&ui);
                        }
                        continue;
                    }

                    /* Bottom Instant Write / Lock / Jump-to-Code Actions */
                    if (crect_hit(&ui.rc_act_poke, tx, ty))
                    {
                        if (nes_cheat_poke8(s_sel_addr, (uint8_t)(s_scan_input & 0xFFU)))
                        {
                            strcpy(s_toast_msg,
                                   (g_nes_font_avail && ui.fsize == 16U)
                                       ? "\xD2\xD1\xB5\xA5\xB4\xCE\xD0\xB4\xC8\xEB\xC4\xDA\xB4\xE6!"
                                       : "Wrote byte to 6502 RAM!");
                            s_toast_col = CCOL_TXT_GOLD;
                        }
                        cheat_draw_scan_list_and_footer(&ui);
                        continue;
                    }
                    if (crect_hit(&ui.rc_act_lock, tx, ty))
                    {
                        if (add_or_update_cheat(s_sel_addr, CHEAT_OP_LOCK_1B, (uint16_t)(s_scan_input & 0xFFU)))
                        {
                            strcpy(s_toast_msg,
                                   (g_nes_font_avail && ui.fsize == 16U)
                                       ? "\xD2\xD1\xCC\xED\xBC\xD3\xB2\xA2\xCB\xF8\xB6\xA8\xBD\xF0\xCA\xD6\xD6\xB8!"
                                       : "Locked in active cheats!");
                            s_toast_col = CCOL_TXT_GREEN;
                        }
                        cheat_draw_header(&ui);
                        cheat_draw_scan_list_and_footer(&ui);
                        continue;
                    }
                    if (crect_hit(&ui.rc_act_edit, tx, ty))
                    {
                        s_code_addr    = s_sel_addr;
                        s_code_val     = (uint16_t)(s_scan_input & 0xFFU);
                        s_code_op      = CHEAT_OP_LOCK_1B;
                        s_code_focus   = 1U;
                        s_code_fresh   = 1U;
                        s_cur_tab      = 1U;
                        s_toast_msg[0] = '\0';
                        cheat_draw_all(&ui);
                        continue;
                    }
                }
                /* Tab 2: VirtuaNES Cheat Code Builder, Classic Presets & 16-Slot Manager */
                else
                {
                    uint8_t  handled = 0U;
                    uint16_t del_w   = (ui.fsize == 16U) ? 54U : 40U;

                    if (crect_hit(&ui.rc_fld_addr, tx, ty))
                    {
                        s_code_focus   = 0U;
                        s_code_fresh   = 1U;
                        s_code_digits  = 0U;
                        s_toast_msg[0] = '\0';
                        cheat_draw_code_fields(&ui);
                        continue;
                    }
                    if (crect_hit(&ui.rc_fld_type, tx, ty))
                    {
                        if (s_code_op == CHEAT_OP_LOCK_1B)      s_code_op = CHEAT_OP_LOCK_2B;
                        else if (s_code_op == CHEAT_OP_LOCK_2B) s_code_op = CHEAT_OP_ONCE_1B;
                        else                                    s_code_op = CHEAT_OP_LOCK_1B;
                        s_code_fresh   = 1U;
                        s_toast_msg[0] = '\0';
                        cheat_draw_tab_code(&ui);
                        continue;
                    }
                    if (crect_hit(&ui.rc_fld_val, tx, ty))
                    {
                        s_code_focus   = 1U;
                        s_code_fresh   = 1U;
                        s_code_digits  = 0U;
                        s_toast_msg[0] = '\0';
                        cheat_draw_code_fields(&ui);
                        continue;
                    }

                    /* Hex Keypad 0..F, Backspace, Clear */
                    for (i = 0; i < 18U; i++)
                    {
                        if (crect_hit(&ui.rc_code_key[i], tx, ty))
                        {
                            s_toast_msg[0] = '\0';
                            if (i < 16U)
                            {
                                if (s_code_focus == 0U)
                                {
                                    if (s_code_fresh)
                                    {
                                        s_code_addr   = i;
                                        s_code_fresh  = 0U;
                                        s_code_digits = 1U;
                                    }
                                    else
                                    {
                                        s_code_addr = (uint16_t)((s_code_addr << 4) | i);
                                        s_code_digits++;
                                    }
                                    if (s_code_digits >= 4U)
                                    {
                                        s_code_focus  = 1U;
                                        s_code_fresh  = 1U;
                                        s_code_digits = 0U;
                                    }
                                }
                                else
                                {
                                    uint16_t mask = (s_code_op == CHEAT_OP_LOCK_2B) ? 0xFFFFU : 0x00FFU;
                                    if (s_code_fresh)
                                    {
                                        s_code_val   = i;
                                        s_code_fresh = 0U;
                                    }
                                    else
                                    {
                                        s_code_val = (uint16_t)(((s_code_val << 4) | i) & mask);
                                    }
                                }
                            }
                            else if (i == 16U)
                            {
                                if (s_code_focus == 0U) s_code_addr >>= 4;
                                else                    s_code_val  >>= 4;
                                s_code_fresh = 0U;
                            }
                            else
                            {
                                if (s_code_focus == 0U) s_code_addr = 0U;
                                else                    s_code_val  = 0U;
                                s_code_fresh  = 1U;
                                s_code_digits = 0U;
                            }
                            cheat_draw_code_fields(&ui);
                            handled = 1U;
                            break;
                        }
                    }
                    if (handled) continue;

                    /* [经典预设] Cycle classic FC cheats into editor fields */
                    if (crect_hit(&ui.rc_code_preset, tx, ty))
                    {
                        const nes_preset_t *pr = &s_presets[s_preset_idx];
                        s_code_addr  = pr->addr;
                        s_code_op    = pr->op;
                        s_code_val   = pr->val;
                        s_code_fresh = 1U;
                        strcpy(s_toast_msg, (g_nes_font_avail && ui.fsize == 16U) ? pr->name_zh : pr->name_en);
                        s_toast_col  = CCOL_TXT_GOLD;
                        s_preset_idx = (uint8_t)((s_preset_idx + 1U) % NES_PRESET_COUNT);
                        cheat_draw_tab_code(&ui);
                        continue;
                    }

                    /* [+ 添加/更新金手指] or [单次写] */
                    if (crect_hit(&ui.rc_code_add, tx, ty))
                    {
                        if (add_or_update_cheat(s_code_addr, s_code_op, s_code_val))
                        {
                            if (s_code_op == CHEAT_OP_ONCE_1B)
                            {
                                strcpy(s_toast_msg,
                                       (g_nes_font_avail && ui.fsize == 16U)
                                           ? "\xD2\xD1\xB5\xA5\xB4\xCE\xD0\xB4\xC8\xEB\xC4\xDA\xB4\xE6!"
                                           : "One-shot write applied!");
                                s_toast_col = CCOL_TXT_GOLD;
                            }
                            else
                            {
                                strcpy(s_toast_msg,
                                       (g_nes_font_avail && ui.fsize == 16U)
                                           ? "\xD2\xD1\xCC\xED\xBC\xD3\xB2\xA2\xCB\xF8\xB6\xA8\xBD\xF0\xCA\xD6\xD6\xB8!"
                                           : "Cheat code added & enabled!");
                                s_toast_col = CCOL_TXT_GREEN;
                            }
                        }
                        s_code_focus = 0U;
                        s_code_fresh = 1U;
                        cheat_draw_header(&ui);
                        cheat_draw_code_fields(&ui);
                        cheat_draw_code_list(&ui);
                        continue;
                    }

                    if (crect_hit(&ui.rc_code_all, tx, ty))
                    {
                        uint8_t target_en = (s_active_cheat_cnt == 0U) ? 1U : 0U;
                        for (i = 0; i < s_cheat_cnt; i++)
                        {
                            s_cheats[i].enabled = target_en;
                        }
                        recount_active_cheats();
                        cheat_draw_header(&ui);
                        cheat_draw_code_list(&ui);
                        continue;
                    }

                    if (crect_hit(&ui.rc_code_clr, tx, ty))
                    {
                        s_cheat_cnt        = 0;
                        s_active_cheat_cnt = 0;
                        s_code_page_top    = 0;
                        s_toast_msg[0]     = '\0';
                        cheat_draw_header(&ui);
                        cheat_draw_code_list(&ui);
                        continue;
                    }

                    if (crect_hit(&ui.rc_code_prev, tx, ty))
                    {
                        s_code_page_top = (s_code_page_top >= ui.code_rows)
                                        ? (uint8_t)(s_code_page_top - ui.code_rows) : 0U;
                        cheat_draw_code_list(&ui);
                        continue;
                    }
                    if (crect_hit(&ui.rc_code_next, tx, ty))
                    {
                        if ((uint16_t)s_code_page_top + ui.code_rows < s_cheat_cnt)
                        {
                            s_code_page_top = (uint8_t)(s_code_page_top + ui.code_rows);
                            cheat_draw_code_list(&ui);
                        }
                        continue;
                    }

                    if (tx >= ui.code_lx0 && tx <= ui.code_lx1 &&
                        ty >= ui.code_ly0 && ty < (uint16_t)(ui.code_ly0 + ui.code_rows * ui.code_row_h))
                    {
                        uint8_t row = (uint8_t)((ty - ui.code_ly0) / ui.code_row_h);
                        uint8_t idx = (uint8_t)(s_code_page_top + row);
                        if (idx < s_cheat_cnt)
                        {
                            if (tx >= (uint16_t)(ui.code_lx1 - del_w))
                            {
                                uint8_t k;
                                for (k = idx; k + 1U < s_cheat_cnt; k++)
                                {
                                    s_cheats[k] = s_cheats[k + 1U];
                                }
                                s_cheat_cnt--;
                                if (s_code_page_top > 0U && s_code_page_top >= s_cheat_cnt)
                                {
                                    s_code_page_top = (s_code_page_top >= ui.code_rows)
                                                    ? (uint8_t)(s_code_page_top - ui.code_rows) : 0U;
                                }
                            }
                            else
                            {
                                s_cheats[idx].enabled = (uint8_t)(!s_cheats[idx].enabled);
                                s_code_addr  = s_cheats[idx].addr;
                                s_code_op    = s_cheats[idx].op;
                                s_code_val   = s_cheats[idx].val;
                                s_code_fresh = 1U;
                            }
                            recount_active_cheats();
                            cheat_draw_header(&ui);
                            cheat_draw_code_fields(&ui);
                            cheat_draw_code_list(&ui);
                        }
                        continue;
                    }
                }
            }
        }
        else
        {
            touch_down = 0U;
        }

        delay_ms(4);
    }

    cheat_wait_touch_release();
}
