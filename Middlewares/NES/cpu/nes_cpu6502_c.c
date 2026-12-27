/**
 * @file    nes_cpu6502_c.c
 * @brief   Portable NES Emulator - Pure ANSI C99 Ricoh 2A03 / MOS 6502 CPU Core
 * @note    100% ABI-compatible drop-in replacement for 6502_keil_cm3_cm4.s.
 *          Enables zero-assembly porting to RISC-V, Xtensa (ESP32), Cortex-M0+, GCC/Clang/IAR, and PC.
 */

#include <stdint.h>
#include <string.h>
#include "nes_emu.h"
#include "nes_ppu.h"
#include "nes_apu.h"
#include "nes_mapper.h"

#if (NES_CPU_BACKEND == NES_CPU_BACKEND_C)

/* =========================================================================================
 * Public Globals Shared with NES Core & APU/Mappers (matching 6502.s exports)
 * ========================================================================================= */
uint32_t cpunmi = 0;
uint32_t cpuirq = 0;
uint32_t clocks = 0;

/* =========================================================================================
 * 6502 Status Flags & Internal CPU State
 * ========================================================================================= */
#define FLAG_C      0x01U   /* Carry            */
#define FLAG_Z      0x02U   /* Zero             */
#define FLAG_I      0x04U   /* IRQ Disable      */
#define FLAG_D      0x08U   /* Decimal (unused on NES 2A03, bit still stored) */
#define FLAG_B      0x10U   /* Break            */
#define FLAG_R      0x20U   /* Reserved (always 1) */
#define FLAG_V      0x40U   /* Overflow         */
#define FLAG_N      0x80U   /* Negative         */

#define NMI_VECTOR  0xFFFAU
#define RES_VECTOR  0xFFFCU
#define IRQ_VECTOR  0xFFFEU

typedef struct
{
    uint16_t pc;
    uint8_t  a;
    uint8_t  x;
    uint8_t  y;
    uint8_t  sp;
    uint8_t  p;

    const uint8_t *rombase;     /* Pointer to PRG-ROM start (past 16B header & optional 512B trainer) */
    uint32_t       prg_size;    /* Total PRG-ROM size in bytes */
    const uint8_t *bank_ptr[8]; /* 8 x 8KB fast read pointers ($0000-$FFFF) */
    uint8_t        bank3_is_rom;/* 1 if $6000-$7FFF is mapped to PRG-ROM (e.g. Mapper 69), 0 if WRAM */

    uint32_t       joy0_shift;  /* Controller 1 serial shift register */
    uint32_t       joy1_shift;  /* Controller 2 serial shift register */
    int32_t        dma_burn;    /* Extra cycles stolen by $4014 OAM DMA */
} cpu6502_state_t;

static cpu6502_state_t s_cpu;

/* =========================================================================================
 * Bank Mapping Helpers (8KB granularity, supporting arbitrary PRG sizes & >=1MB ROMs)
 * ========================================================================================= */

static uint32_t prg_bank_offset(int page)
{
    int32_t total_8k;
    int32_t idx;

    if (s_cpu.prg_size == 0)
    {
        return 0;
    }

    total_8k = (int32_t)(s_cpu.prg_size >> 13);
    if (total_8k <= 0)
    {
        return 0;
    }

    /* Fast power-of-two mask or general modulo for non-power-of-two cartridges (48KB/96KB/192KB) */
    if ((total_8k & (total_8k - 1)) == 0)
    {
        idx = page & (total_8k - 1);
    }
    else
    {
        idx = page % total_8k;
        if (idx < 0)
        {
            idx += total_8k;
        }
    }

    return (uint32_t)idx << 13;
}

void map67_(int page)
{
    s_cpu.bank_ptr[3]   = s_cpu.rombase + prg_bank_offset(page);
    s_cpu.bank3_is_rom  = 1;
}

void map89_(int page)
{
    s_cpu.bank_ptr[4] = s_cpu.rombase + prg_bank_offset(page);
}

void mapAB_(int page)
{
    s_cpu.bank_ptr[5] = s_cpu.rombase + prg_bank_offset(page);
}

void mapCD_(int page)
{
    s_cpu.bank_ptr[6] = s_cpu.rombase + prg_bank_offset(page);
}

void mapEF_(int page)
{
    s_cpu.bank_ptr[7] = s_cpu.rombase + prg_bank_offset(page);
}

/* =========================================================================================
 * 6502 64KB Bus Read / Write Dispatcher
 * ========================================================================================= */

INLINE uint8_t cpu_read(uint16_t addr)
{
    switch (addr >> 13)
    {
        case 0: /* $0000 - $1FFF: 2KB Internal RAM mirrored 4x */
            return NES_RAM[addr & 0x07FFU];

        case 1: /* $2000 - $3FFF: PPU Registers mirrored every 8 bytes */
            return PPU_ReadFromPort(addr);

        case 2: /* $4000 - $5FFF: APU, Joypad & Mapper Expansion Low */
            if (addr <= 0x4018U)
            {
                if (addr == 0x4015U)
                {
                    return Apu_Read4015(addr);
                }
                else if (addr == 0x4016U)
                {
                    uint8_t v = (uint8_t)((s_cpu.joy0_shift & 1U) | 0x40U);
                    s_cpu.joy0_shift >>= 1;
                    return v;
                }
                else if (addr == 0x4017U)
                {
                    uint8_t v = (uint8_t)((s_cpu.joy1_shift & 1U) | 0x40U);
                    s_cpu.joy1_shift >>= 1;
                    return v;
                }
                return 0;
            }
            return asm_Mapper_ReadLow(addr);

        case 3: /* $6000 - $7FFF: 8KB Cartridge WRAM or banked PRG-ROM */
            return s_cpu.bank_ptr[3][addr & 0x1FFFU];

        default: /* $8000 - $FFFF: 4 x 8KB PRG-ROM Banks */
            return s_cpu.bank_ptr[addr >> 13][addr & 0x1FFFU];
    }
}

INLINE void cpu_write(uint16_t addr, uint8_t val)
{
    switch (addr >> 13)
    {
        case 0: /* $0000 - $1FFF: 2KB Internal RAM */
            NES_RAM[addr & 0x07FFU] = val;
            break;

        case 1: /* $2000 - $3FFF: PPU Registers */
            PPU_WriteToPort(val, addr);
            break;

        case 2: /* $4000 - $5FFF: APU, OAM DMA ($4014), Joypad Strobe ($4016), Mapper Low */
            if (addr <= 0x4018U)
            {
                if (addr <= 0x4013U)
                {
                    Apu_Write(val, addr);
                }
                else if (addr == 0x4014U)
                {
                    /* Sprite OAM DMA: copy 256 bytes from page (val << 8) to spr_ram */
                    uint16_t base = (uint16_t)val << 8;
                    uint16_t top  = base >> 13;
                    if (top == 0)
                    {
                        memcpy(spr_ram, &NES_RAM[base & 0x0700U], 256U);
                    }
                    else if (top >= 3)
                    {
                        memcpy(spr_ram, &s_cpu.bank_ptr[top][base & 0x1F00U], 256U);
                    }
                    else
                    {
                        uint16_t i;
                        for (i = 0; i < 256U; i++)
                        {
                            spr_ram[i] = cpu_read((uint16_t)(base + i));
                        }
                    }
                    s_cpu.dma_burn += 512;
                }
                else if (addr == 0x4015U)
                {
                    Apu_Write4015(val, addr);
                }
                else if (addr == 0x4016U)
                {
                    if ((val & 1U) == 0U)
                    {
                        /* Latch controller buttons; bits 8+ read back as 1 on standard NES pads */
                        s_cpu.joy0_shift = (uint32_t)PADdata0 | 0xFFFFFF00UL;
                        s_cpu.joy1_shift = (uint32_t)PADdata1 | 0xFFFFFF00UL;
                    }
                }
                else if (addr == 0x4017U)
                {
                    Apu_Write4017(val, addr);
                }
            }
            else
            {
                asm_Mapper_WriteLow(val, addr);
            }
            break;

        case 3: /* $6000 - $7FFF: Cartridge WRAM (ignore writes if PRG-ROM is banked here) */
            if (!s_cpu.bank3_is_rom)
            {
                NES_SRAM[addr & 0x1FFFU] = val;
            }
            break;

        default: /* $8000 - $FFFF: Cartridge Mapper Registers */
            asm_Mapper_Write(val, addr);
            break;
    }
}

/* External read entry point used by APU DMC sample DMA ($8000-$FFFF) */
uint8_t K6502_Read(uint16_t wAddr)
{
    return cpu_read(wAddr);
}

/* Return pointer to currently mapped PRG-ROM byte at $8000-$FFFF (used by ROM cheat patcher) */
uint8_t *nes_cpu6502_c_rom_ptr(uint16_t wAddr)
{
    if (wAddr < 0x8000U || s_cpu.bank_ptr[wAddr >> 13] == NULL)
    {
        return NULL;
    }
    return (uint8_t *)(uintptr_t)&s_cpu.bank_ptr[wAddr >> 13][wAddr & 0x1FFFU];
}

/* =========================================================================================
 * Stack, Flag & Addressing Mode Primitives
 * ========================================================================================= */

INLINE void push8(uint8_t v)
{
    NES_RAM[0x0100U | s_cpu.sp] = v;
    s_cpu.sp--;
}

INLINE uint8_t pop8(void)
{
    s_cpu.sp++;
    return NES_RAM[0x0100U | s_cpu.sp];
}

INLINE void push16(uint16_t v)
{
    push8((uint8_t)(v >> 8));
    push8((uint8_t)(v & 0xFFU));
}

INLINE uint16_t pop16(void)
{
    uint16_t lo = pop8();
    uint16_t hi = pop8();
    return (uint16_t)(lo | (hi << 8));
}

INLINE uint16_t fetch16(void)
{
    uint16_t lo = cpu_read(s_cpu.pc++);
    uint16_t hi = cpu_read(s_cpu.pc++);
    return (uint16_t)(lo | (hi << 8));
}

INLINE void set_nz(uint8_t v)
{
    s_cpu.p = (uint8_t)((s_cpu.p & ~(FLAG_N | FLAG_Z)) | (v & FLAG_N) | ((v == 0) ? FLAG_Z : 0));
}

INLINE void do_adc(uint8_t m)
{
    uint16_t c   = (s_cpu.p & FLAG_C) ? 1U : 0U;
    uint16_t sum = (uint16_t)s_cpu.a + (uint16_t)m + c;
    uint8_t  res = (uint8_t)sum;

    s_cpu.p &= ~(FLAG_C | FLAG_V | FLAG_N | FLAG_Z);
    if (sum > 0xFFU) s_cpu.p |= FLAG_C;
    if ((~(s_cpu.a ^ m) & (s_cpu.a ^ res)) & 0x80U) s_cpu.p |= FLAG_V;
    s_cpu.a = res;
    set_nz(res);
}

INLINE void do_sbc(uint8_t m)
{
    do_adc((uint8_t)(m ^ 0xFFU));
}

INLINE void do_cmp(uint8_t reg, uint8_t m)
{
    uint16_t diff = (uint16_t)reg - (uint16_t)m;
    s_cpu.p = (uint8_t)((s_cpu.p & ~FLAG_C) | ((reg >= m) ? FLAG_C : 0));
    set_nz((uint8_t)diff);
}

INLINE uint8_t do_asl(uint8_t v)
{
    s_cpu.p = (uint8_t)((s_cpu.p & ~FLAG_C) | ((v & 0x80U) ? FLAG_C : 0));
    v <<= 1;
    set_nz(v);
    return v;
}

INLINE uint8_t do_lsr(uint8_t v)
{
    s_cpu.p = (uint8_t)((s_cpu.p & ~FLAG_C) | (v & FLAG_C));
    v >>= 1;
    set_nz(v);
    return v;
}

INLINE uint8_t do_rol(uint8_t v)
{
    uint8_t c_in = (s_cpu.p & FLAG_C) ? 1U : 0U;
    s_cpu.p = (uint8_t)((s_cpu.p & ~FLAG_C) | ((v & 0x80U) ? FLAG_C : 0));
    v = (uint8_t)((v << 1) | c_in);
    set_nz(v);
    return v;
}

INLINE uint8_t do_ror(uint8_t v)
{
    uint8_t c_in = (s_cpu.p & FLAG_C) ? 0x80U : 0U;
    s_cpu.p = (uint8_t)((s_cpu.p & ~FLAG_C) | (v & FLAG_C));
    v = (uint8_t)((v >> 1) | c_in);
    set_nz(v);
    return v;
}

static void trigger_interrupt(uint16_t vector, uint8_t push_b_flag)
{
    uint8_t pushed_p = (uint8_t)((s_cpu.p | FLAG_R) & ~FLAG_B);
    if (push_b_flag)
    {
        pushed_p |= FLAG_B;
    }
    push16(s_cpu.pc);
    push8(pushed_p);
    s_cpu.p |= FLAG_I;
    s_cpu.pc = (uint16_t)(cpu_read(vector) | ((uint16_t)cpu_read((uint16_t)(vector + 1U)) << 8));
}

/* =========================================================================================
 * Initialization, Reset & Main Execution Loop
 * ========================================================================================= */

void CPU_reset(void)
{
    s_cpu.a        = 0;
    s_cpu.x        = 0;
    s_cpu.y        = 0;
    s_cpu.sp       = 0xFDU;
    s_cpu.p        = FLAG_R | FLAG_I;
    s_cpu.dma_burn = 0;

    cpunmi = 0;
    cpuirq = 0;

    s_cpu.pc = (uint16_t)(cpu_read(RES_VECTOR) | ((uint16_t)cpu_read((uint16_t)(RES_VECTOR + 1U)) << 8));
}

void cpu6502_init(void)
{
    uint32_t offset = 16U;
    memset(&s_cpu, 0, sizeof(s_cpu));

    /* Respect 512-byte trainer flag in iNES header byte 6 */
    if (romfile[6] & 0x04U)
    {
        offset += 512U;
    }

    s_cpu.rombase      = romfile + offset;
    s_cpu.prg_size     = (uint32_t)romfile[4] * 0x4000U;
    s_cpu.bank_ptr[0]  = NES_RAM;
    s_cpu.bank_ptr[1]  = NES_RAM;
    s_cpu.bank_ptr[2]  = NES_RAM;
    s_cpu.bank_ptr[3]  = NES_SRAM;
    s_cpu.bank3_is_rom = 0;

    /* Default PRG mapping: $8000-$BFFF = first 16KB, $C000-$FFFF = last 16KB */
    map89_(0);
    mapAB_(1);
    mapCD_(-2);
    mapEF_(-1);

    CPU_reset();
}

/* Addressing mode helpers */
#define ADDR_ZP()       ((uint16_t)cpu_read(s_cpu.pc++))
#define ADDR_ZPX()      ((uint16_t)((uint8_t)(cpu_read(s_cpu.pc++) + s_cpu.x)))
#define ADDR_ZPY()      ((uint16_t)((uint8_t)(cpu_read(s_cpu.pc++) + s_cpu.y)))
#define ADDR_ABS()      (fetch16())
#define ADDR_ABX()      ((uint16_t)(fetch16() + s_cpu.x))
#define ADDR_ABY()      ((uint16_t)(fetch16() + s_cpu.y))

INLINE uint16_t addr_izx(void)
{
    uint8_t zp = (uint8_t)(cpu_read(s_cpu.pc++) + s_cpu.x);
    return (uint16_t)(NES_RAM[zp] | ((uint16_t)NES_RAM[(uint8_t)(zp + 1U)] << 8));
}

INLINE uint16_t addr_izy(void)
{
    uint8_t zp   = cpu_read(s_cpu.pc++);
    uint16_t ptr = (uint16_t)(NES_RAM[zp] | ((uint16_t)NES_RAM[(uint8_t)(zp + 1U)] << 8));
    return (uint16_t)(ptr + s_cpu.y);
}

#define BRANCH_IF(cond) \
    do { \
        int8_t rel = (int8_t)cpu_read(s_cpu.pc++); \
        if (cond) { \
            uint16_t old_pc = s_cpu.pc; \
            s_cpu.pc = (uint16_t)((int32_t)s_cpu.pc + rel); \
            cyc += ((old_pc ^ s_cpu.pc) & 0xFF00U) ? 2 : 1; \
        } \
    } while (0)

void run6502(uint32_t cycles_x256)
{
    int32_t remaining = (int32_t)(cycles_x256 >> 8);

    /* Check pending NMI / IRQ at entry (matching 6502.s behavior) */
    if (cpunmi)
    {
        cpunmi = 0;
        trigger_interrupt(NMI_VECTOR, 0);
        remaining -= 7;
        clocks    += 7;
    }
    else if (cpuirq && !(s_cpu.p & FLAG_I))
    {
        cpuirq = 0;
        trigger_interrupt(IRQ_VECTOR, 0);
        remaining -= 7;
        clocks    += 7;
    }

    while (remaining > 0)
    {
        uint8_t  op  = cpu_read(s_cpu.pc++);
        uint16_t ea;
        uint8_t  tmp;
        int32_t  cyc = 2;

        switch (op)
        {
            /* --- Load / Store --- */
            case 0xA9: s_cpu.a = cpu_read(s_cpu.pc++); set_nz(s_cpu.a); cyc = 2; break;
            case 0xA5: s_cpu.a = NES_RAM[ADDR_ZP()];   set_nz(s_cpu.a); cyc = 3; break;
            case 0xB5: s_cpu.a = NES_RAM[ADDR_ZPX()];  set_nz(s_cpu.a); cyc = 4; break;
            case 0xAD: s_cpu.a = cpu_read(ADDR_ABS()); set_nz(s_cpu.a); cyc = 4; break;
            case 0xBD: s_cpu.a = cpu_read(ADDR_ABX()); set_nz(s_cpu.a); cyc = 4; break;
            case 0xB9: s_cpu.a = cpu_read(ADDR_ABY()); set_nz(s_cpu.a); cyc = 4; break;
            case 0xA1: s_cpu.a = cpu_read(addr_izx()); set_nz(s_cpu.a); cyc = 6; break;
            case 0xB1: s_cpu.a = cpu_read(addr_izy()); set_nz(s_cpu.a); cyc = 5; break;

            case 0xA2: s_cpu.x = cpu_read(s_cpu.pc++); set_nz(s_cpu.x); cyc = 2; break;
            case 0xA6: s_cpu.x = NES_RAM[ADDR_ZP()];   set_nz(s_cpu.x); cyc = 3; break;
            case 0xB6: s_cpu.x = NES_RAM[ADDR_ZPY()];  set_nz(s_cpu.x); cyc = 4; break;
            case 0xAE: s_cpu.x = cpu_read(ADDR_ABS()); set_nz(s_cpu.x); cyc = 4; break;
            case 0xBE: s_cpu.x = cpu_read(ADDR_ABY()); set_nz(s_cpu.x); cyc = 4; break;

            case 0xA0: s_cpu.y = cpu_read(s_cpu.pc++); set_nz(s_cpu.y); cyc = 2; break;
            case 0xA4: s_cpu.y = NES_RAM[ADDR_ZP()];   set_nz(s_cpu.y); cyc = 3; break;
            case 0xB4: s_cpu.y = NES_RAM[ADDR_ZPX()];  set_nz(s_cpu.y); cyc = 4; break;
            case 0xAC: s_cpu.y = cpu_read(ADDR_ABS()); set_nz(s_cpu.y); cyc = 4; break;
            case 0xBC: s_cpu.y = cpu_read(ADDR_ABX()); set_nz(s_cpu.y); cyc = 4; break;

            case 0x85: NES_RAM[ADDR_ZP()]  = s_cpu.a; cyc = 3; break;
            case 0x95: NES_RAM[ADDR_ZPX()] = s_cpu.a; cyc = 4; break;
            case 0x8D: cpu_write(ADDR_ABS(), s_cpu.a); cyc = 4; break;
            case 0x9D: cpu_write(ADDR_ABX(), s_cpu.a); cyc = 5; break;
            case 0x99: cpu_write(ADDR_ABY(), s_cpu.a); cyc = 5; break;
            case 0x81: cpu_write(addr_izx(), s_cpu.a); cyc = 6; break;
            case 0x91: cpu_write(addr_izy(), s_cpu.a); cyc = 6; break;

            case 0x86: NES_RAM[ADDR_ZP()]  = s_cpu.x; cyc = 3; break;
            case 0x96: NES_RAM[ADDR_ZPY()] = s_cpu.x; cyc = 4; break;
            case 0x8E: cpu_write(ADDR_ABS(), s_cpu.x); cyc = 4; break;

            case 0x84: NES_RAM[ADDR_ZP()]  = s_cpu.y; cyc = 3; break;
            case 0x94: NES_RAM[ADDR_ZPX()] = s_cpu.y; cyc = 4; break;
            case 0x8C: cpu_write(ADDR_ABS(), s_cpu.y); cyc = 4; break;

            /* --- Register Transfers --- */
            case 0xAA: s_cpu.x = s_cpu.a;  set_nz(s_cpu.x); cyc = 2; break;
            case 0xA8: s_cpu.y = s_cpu.a;  set_nz(s_cpu.y); cyc = 2; break;
            case 0xBA: s_cpu.x = s_cpu.sp; set_nz(s_cpu.x); cyc = 2; break;
            case 0x8A: s_cpu.a = s_cpu.x;  set_nz(s_cpu.a); cyc = 2; break;
            case 0x9A: s_cpu.sp = s_cpu.x;                  cyc = 2; break;
            case 0x98: s_cpu.a = s_cpu.y;  set_nz(s_cpu.a); cyc = 2; break;

            /* --- Logical ORA / AND / EOR / BIT --- */
            case 0x09: s_cpu.a |= cpu_read(s_cpu.pc++); set_nz(s_cpu.a); cyc = 2; break;
            case 0x05: s_cpu.a |= NES_RAM[ADDR_ZP()];   set_nz(s_cpu.a); cyc = 3; break;
            case 0x15: s_cpu.a |= NES_RAM[ADDR_ZPX()];  set_nz(s_cpu.a); cyc = 4; break;
            case 0x0D: s_cpu.a |= cpu_read(ADDR_ABS()); set_nz(s_cpu.a); cyc = 4; break;
            case 0x1D: s_cpu.a |= cpu_read(ADDR_ABX()); set_nz(s_cpu.a); cyc = 4; break;
            case 0x19: s_cpu.a |= cpu_read(ADDR_ABY()); set_nz(s_cpu.a); cyc = 4; break;
            case 0x01: s_cpu.a |= cpu_read(addr_izx()); set_nz(s_cpu.a); cyc = 6; break;
            case 0x11: s_cpu.a |= cpu_read(addr_izy()); set_nz(s_cpu.a); cyc = 5; break;

            case 0x29: s_cpu.a &= cpu_read(s_cpu.pc++); set_nz(s_cpu.a); cyc = 2; break;
            case 0x25: s_cpu.a &= NES_RAM[ADDR_ZP()];   set_nz(s_cpu.a); cyc = 3; break;
            case 0x35: s_cpu.a &= NES_RAM[ADDR_ZPX()];  set_nz(s_cpu.a); cyc = 4; break;
            case 0x2D: s_cpu.a &= cpu_read(ADDR_ABS()); set_nz(s_cpu.a); cyc = 4; break;
            case 0x3D: s_cpu.a &= cpu_read(ADDR_ABX()); set_nz(s_cpu.a); cyc = 4; break;
            case 0x39: s_cpu.a &= cpu_read(ADDR_ABY()); set_nz(s_cpu.a); cyc = 4; break;
            case 0x21: s_cpu.a &= cpu_read(addr_izx()); set_nz(s_cpu.a); cyc = 6; break;
            case 0x31: s_cpu.a &= cpu_read(addr_izy()); set_nz(s_cpu.a); cyc = 5; break;

            case 0x49: s_cpu.a ^= cpu_read(s_cpu.pc++); set_nz(s_cpu.a); cyc = 2; break;
            case 0x45: s_cpu.a ^= NES_RAM[ADDR_ZP()];   set_nz(s_cpu.a); cyc = 3; break;
            case 0x55: s_cpu.a ^= NES_RAM[ADDR_ZPX()];  set_nz(s_cpu.a); cyc = 4; break;
            case 0x4D: s_cpu.a ^= cpu_read(ADDR_ABS()); set_nz(s_cpu.a); cyc = 4; break;
            case 0x5D: s_cpu.a ^= cpu_read(ADDR_ABX()); set_nz(s_cpu.a); cyc = 4; break;
            case 0x59: s_cpu.a ^= cpu_read(ADDR_ABY()); set_nz(s_cpu.a); cyc = 4; break;
            case 0x41: s_cpu.a ^= cpu_read(addr_izx()); set_nz(s_cpu.a); cyc = 6; break;
            case 0x51: s_cpu.a ^= cpu_read(addr_izy()); set_nz(s_cpu.a); cyc = 5; break;

            case 0x24:
                tmp = NES_RAM[ADDR_ZP()];
                s_cpu.p = (uint8_t)((s_cpu.p & ~(FLAG_N | FLAG_V | FLAG_Z)) |
                                    (tmp & (FLAG_N | FLAG_V)) | (((s_cpu.a & tmp) == 0) ? FLAG_Z : 0));
                cyc = 3;
                break;
            case 0x2C:
                tmp = cpu_read(ADDR_ABS());
                s_cpu.p = (uint8_t)((s_cpu.p & ~(FLAG_N | FLAG_V | FLAG_Z)) |
                                    (tmp & (FLAG_N | FLAG_V)) | (((s_cpu.a & tmp) == 0) ? FLAG_Z : 0));
                cyc = 4;
                break;

            /* --- Arithmetic ADC / SBC / CMP / CPX / CPY --- */
            case 0x69: do_adc(cpu_read(s_cpu.pc++)); cyc = 2; break;
            case 0x65: do_adc(NES_RAM[ADDR_ZP()]);   cyc = 3; break;
            case 0x75: do_adc(NES_RAM[ADDR_ZPX()]);  cyc = 4; break;
            case 0x6D: do_adc(cpu_read(ADDR_ABS())); cyc = 4; break;
            case 0x7D: do_adc(cpu_read(ADDR_ABX())); cyc = 4; break;
            case 0x79: do_adc(cpu_read(ADDR_ABY())); cyc = 4; break;
            case 0x61: do_adc(cpu_read(addr_izx())); cyc = 6; break;
            case 0x71: do_adc(cpu_read(addr_izy())); cyc = 5; break;

            case 0xEB: /* Unofficial SBC #imm */
            case 0xE9: do_sbc(cpu_read(s_cpu.pc++)); cyc = 2; break;
            case 0xE5: do_sbc(NES_RAM[ADDR_ZP()]);   cyc = 3; break;
            case 0xF5: do_sbc(NES_RAM[ADDR_ZPX()]);  cyc = 4; break;
            case 0xED: do_sbc(cpu_read(ADDR_ABS())); cyc = 4; break;
            case 0xFD: do_sbc(cpu_read(ADDR_ABX())); cyc = 4; break;
            case 0xF9: do_sbc(cpu_read(ADDR_ABY())); cyc = 4; break;
            case 0xE1: do_sbc(cpu_read(addr_izx())); cyc = 6; break;
            case 0xF1: do_sbc(cpu_read(addr_izy())); cyc = 5; break;

            case 0xC9: do_cmp(s_cpu.a, cpu_read(s_cpu.pc++)); cyc = 2; break;
            case 0xC5: do_cmp(s_cpu.a, NES_RAM[ADDR_ZP()]);   cyc = 3; break;
            case 0xD5: do_cmp(s_cpu.a, NES_RAM[ADDR_ZPX()]);  cyc = 4; break;
            case 0xCD: do_cmp(s_cpu.a, cpu_read(ADDR_ABS())); cyc = 4; break;
            case 0xDD: do_cmp(s_cpu.a, cpu_read(ADDR_ABX())); cyc = 4; break;
            case 0xD9: do_cmp(s_cpu.a, cpu_read(ADDR_ABY())); cyc = 4; break;
            case 0xC1: do_cmp(s_cpu.a, cpu_read(addr_izx())); cyc = 6; break;
            case 0xD1: do_cmp(s_cpu.a, cpu_read(addr_izy())); cyc = 5; break;

            case 0xE0: do_cmp(s_cpu.x, cpu_read(s_cpu.pc++)); cyc = 2; break;
            case 0xE4: do_cmp(s_cpu.x, NES_RAM[ADDR_ZP()]);   cyc = 3; break;
            case 0xEC: do_cmp(s_cpu.x, cpu_read(ADDR_ABS())); cyc = 4; break;

            case 0xC0: do_cmp(s_cpu.y, cpu_read(s_cpu.pc++)); cyc = 2; break;
            case 0xC4: do_cmp(s_cpu.y, NES_RAM[ADDR_ZP()]);   cyc = 3; break;
            case 0xCC: do_cmp(s_cpu.y, cpu_read(ADDR_ABS())); cyc = 4; break;

            /* --- Increments / Decrements --- */
            case 0xE6: ea = ADDR_ZP();  tmp = (uint8_t)(NES_RAM[ea] + 1U);  NES_RAM[ea] = tmp;  set_nz(tmp); cyc = 5; break;
            case 0xF6: ea = ADDR_ZPX(); tmp = (uint8_t)(NES_RAM[ea] + 1U);  NES_RAM[ea] = tmp;  set_nz(tmp); cyc = 6; break;
            case 0xEE: ea = ADDR_ABS(); tmp = (uint8_t)(cpu_read(ea) + 1U); cpu_write(ea, tmp); set_nz(tmp); cyc = 6; break;
            case 0xFE: ea = ADDR_ABX(); tmp = (uint8_t)(cpu_read(ea) + 1U); cpu_write(ea, tmp); set_nz(tmp); cyc = 7; break;

            case 0xC6: ea = ADDR_ZP();  tmp = (uint8_t)(NES_RAM[ea] - 1U);  NES_RAM[ea] = tmp;  set_nz(tmp); cyc = 5; break;
            case 0xD6: ea = ADDR_ZPX(); tmp = (uint8_t)(NES_RAM[ea] - 1U);  NES_RAM[ea] = tmp;  set_nz(tmp); cyc = 6; break;
            case 0xCE: ea = ADDR_ABS(); tmp = (uint8_t)(cpu_read(ea) - 1U); cpu_write(ea, tmp); set_nz(tmp); cyc = 6; break;
            case 0xDE: ea = ADDR_ABX(); tmp = (uint8_t)(cpu_read(ea) - 1U); cpu_write(ea, tmp); set_nz(tmp); cyc = 7; break;

            case 0xE8: s_cpu.x++; set_nz(s_cpu.x); cyc = 2; break;
            case 0xCA: s_cpu.x--; set_nz(s_cpu.x); cyc = 2; break;
            case 0xC8: s_cpu.y++; set_nz(s_cpu.y); cyc = 2; break;
            case 0x88: s_cpu.y--; set_nz(s_cpu.y); cyc = 2; break;

            /* --- Shifts & Rotates --- */
            case 0x0A: s_cpu.a = do_asl(s_cpu.a); cyc = 2; break;
            case 0x06: ea = ADDR_ZP();  NES_RAM[ea] = do_asl(NES_RAM[ea]);   cyc = 5; break;
            case 0x16: ea = ADDR_ZPX(); NES_RAM[ea] = do_asl(NES_RAM[ea]);   cyc = 6; break;
            case 0x0E: ea = ADDR_ABS(); cpu_write(ea, do_asl(cpu_read(ea))); cyc = 6; break;
            case 0x1E: ea = ADDR_ABX(); cpu_write(ea, do_asl(cpu_read(ea))); cyc = 7; break;

            case 0x4A: s_cpu.a = do_lsr(s_cpu.a); cyc = 2; break;
            case 0x46: ea = ADDR_ZP();  NES_RAM[ea] = do_lsr(NES_RAM[ea]);   cyc = 5; break;
            case 0x56: ea = ADDR_ZPX(); NES_RAM[ea] = do_lsr(NES_RAM[ea]);   cyc = 6; break;
            case 0x4E: ea = ADDR_ABS(); cpu_write(ea, do_lsr(cpu_read(ea))); cyc = 6; break;
            case 0x5E: ea = ADDR_ABX(); cpu_write(ea, do_lsr(cpu_read(ea))); cyc = 7; break;

            case 0x2A: s_cpu.a = do_rol(s_cpu.a); cyc = 2; break;
            case 0x26: ea = ADDR_ZP();  NES_RAM[ea] = do_rol(NES_RAM[ea]);   cyc = 5; break;
            case 0x36: ea = ADDR_ZPX(); NES_RAM[ea] = do_rol(NES_RAM[ea]);   cyc = 6; break;
            case 0x2E: ea = ADDR_ABS(); cpu_write(ea, do_rol(cpu_read(ea))); cyc = 6; break;
            case 0x3E: ea = ADDR_ABX(); cpu_write(ea, do_rol(cpu_read(ea))); cyc = 7; break;

            case 0x6A: s_cpu.a = do_ror(s_cpu.a); cyc = 2; break;
            case 0x66: ea = ADDR_ZP();  NES_RAM[ea] = do_ror(NES_RAM[ea]);   cyc = 5; break;
            case 0x76: ea = ADDR_ZPX(); NES_RAM[ea] = do_ror(NES_RAM[ea]);   cyc = 6; break;
            case 0x6E: ea = ADDR_ABS(); cpu_write(ea, do_ror(cpu_read(ea))); cyc = 6; break;
            case 0x7E: ea = ADDR_ABX(); cpu_write(ea, do_ror(cpu_read(ea))); cyc = 7; break;

            /* --- Jumps, Calls & Returns --- */
            case 0x4C: s_cpu.pc = ADDR_ABS(); cyc = 3; break;
            case 0x6C: /* JMP ($nnnn) with authentic 6502 page-wrap bug on $xxFF */
                ea = ADDR_ABS();
                s_cpu.pc = (uint16_t)(cpu_read(ea) | ((uint16_t)cpu_read((uint16_t)((ea & 0xFF00U) | ((ea + 1U) & 0x00FFU))) << 8));
                cyc = 5;
                break;
            case 0x20:
                ea = ADDR_ABS();
                push16((uint16_t)(s_cpu.pc - 1U));
                s_cpu.pc = ea;
                cyc = 6;
                break;
            case 0x60: s_cpu.pc = (uint16_t)(pop16() + 1U); cyc = 6; break;
            case 0x40:
                s_cpu.p  = (uint8_t)((pop8() | FLAG_R) & ~FLAG_B);
                s_cpu.pc = pop16();
                cyc = 6;
                break;
            case 0x00:
                s_cpu.pc++;
                trigger_interrupt(IRQ_VECTOR, 1);
                cyc = 7;
                break;

            /* --- Branches --- */
            case 0x10: cyc = 2; BRANCH_IF(!(s_cpu.p & FLAG_N)); break;
            case 0x30: cyc = 2; BRANCH_IF( (s_cpu.p & FLAG_N)); break;
            case 0x50: cyc = 2; BRANCH_IF(!(s_cpu.p & FLAG_V)); break;
            case 0x70: cyc = 2; BRANCH_IF( (s_cpu.p & FLAG_V)); break;
            case 0x90: cyc = 2; BRANCH_IF(!(s_cpu.p & FLAG_C)); break;
            case 0xB0: cyc = 2; BRANCH_IF( (s_cpu.p & FLAG_C)); break;
            case 0xD0: cyc = 2; BRANCH_IF(!(s_cpu.p & FLAG_Z)); break;
            case 0xF0: cyc = 2; BRANCH_IF( (s_cpu.p & FLAG_Z)); break;

            /* --- Stack & Status Flags --- */
            case 0x48: push8(s_cpu.a); cyc = 3; break;
            case 0x68: s_cpu.a = pop8(); set_nz(s_cpu.a); cyc = 4; break;
            case 0x08: push8((uint8_t)(s_cpu.p | FLAG_B | FLAG_R)); cyc = 3; break;
            case 0x28: s_cpu.p = (uint8_t)((pop8() | FLAG_R) & ~FLAG_B); cyc = 4; break;

            case 0x18: s_cpu.p &= ~FLAG_C; cyc = 2; break;
            case 0x38: s_cpu.p |=  FLAG_C; cyc = 2; break;
            case 0x58: s_cpu.p &= ~FLAG_I; cyc = 2; break;
            case 0x78: s_cpu.p |=  FLAG_I; cyc = 2; break;
            case 0xB8: s_cpu.p &= ~FLAG_V; cyc = 2; break;
            case 0xD8: s_cpu.p &= ~FLAG_D; cyc = 2; break;
            case 0xF8: s_cpu.p |=  FLAG_D; cyc = 2; break;

            /* --- Common Unofficial / Hack Opcodes (NOPs, LAX, SAX, DCP, ISB, SLO, RLA, SRE, RRA) --- */
            case 0xEA: case 0x1A: case 0x3A: case 0x5A: case 0x7A: case 0xDA: case 0xFA:
                cyc = 2; break;
            case 0x80: case 0x82: case 0x89: case 0xC2: case 0xE2:
                s_cpu.pc++; cyc = 2; break;
            case 0x04: case 0x44: case 0x64:
                s_cpu.pc++; cyc = 3; break;
            case 0x14: case 0x34: case 0x54: case 0x74: case 0xD4: case 0xF4:
                s_cpu.pc++; cyc = 4; break;
            case 0x0C: case 0x1C: case 0x3C: case 0x5C: case 0x7C: case 0xDC: case 0xFC:
                s_cpu.pc += 2; cyc = 4; break;

            /* LAX */
            case 0xA7: s_cpu.a = s_cpu.x = NES_RAM[ADDR_ZP()];   set_nz(s_cpu.a); cyc = 3; break;
            case 0xB7: s_cpu.a = s_cpu.x = NES_RAM[ADDR_ZPY()];  set_nz(s_cpu.a); cyc = 4; break;
            case 0xAF: s_cpu.a = s_cpu.x = cpu_read(ADDR_ABS()); set_nz(s_cpu.a); cyc = 4; break;
            case 0xBF: s_cpu.a = s_cpu.x = cpu_read(ADDR_ABY()); set_nz(s_cpu.a); cyc = 4; break;
            case 0xA3: s_cpu.a = s_cpu.x = cpu_read(addr_izx()); set_nz(s_cpu.a); cyc = 6; break;
            case 0xB3: s_cpu.a = s_cpu.x = cpu_read(addr_izy()); set_nz(s_cpu.a); cyc = 5; break;

            /* SAX */
            case 0x87: NES_RAM[ADDR_ZP()]  = (uint8_t)(s_cpu.a & s_cpu.x); cyc = 3; break;
            case 0x97: NES_RAM[ADDR_ZPY()] = (uint8_t)(s_cpu.a & s_cpu.x); cyc = 4; break;
            case 0x8F: cpu_write(ADDR_ABS(), (uint8_t)(s_cpu.a & s_cpu.x)); cyc = 4; break;
            case 0x83: cpu_write(addr_izx(), (uint8_t)(s_cpu.a & s_cpu.x)); cyc = 6; break;

            /* DCP (DEC + CMP) */
            case 0xC7: ea = ADDR_ZP();  tmp = (uint8_t)(NES_RAM[ea] - 1U);  NES_RAM[ea] = tmp;  do_cmp(s_cpu.a, tmp); cyc = 5; break;
            case 0xD7: ea = ADDR_ZPX(); tmp = (uint8_t)(NES_RAM[ea] - 1U);  NES_RAM[ea] = tmp;  do_cmp(s_cpu.a, tmp); cyc = 6; break;
            case 0xCF: ea = ADDR_ABS(); tmp = (uint8_t)(cpu_read(ea) - 1U); cpu_write(ea, tmp); do_cmp(s_cpu.a, tmp); cyc = 6; break;
            case 0xDF: ea = ADDR_ABX(); tmp = (uint8_t)(cpu_read(ea) - 1U); cpu_write(ea, tmp); do_cmp(s_cpu.a, tmp); cyc = 7; break;
            case 0xDB: ea = ADDR_ABY(); tmp = (uint8_t)(cpu_read(ea) - 1U); cpu_write(ea, tmp); do_cmp(s_cpu.a, tmp); cyc = 7; break;
            case 0xC3: ea = addr_izx(); tmp = (uint8_t)(cpu_read(ea) - 1U); cpu_write(ea, tmp); do_cmp(s_cpu.a, tmp); cyc = 8; break;
            case 0xD3: ea = addr_izy(); tmp = (uint8_t)(cpu_read(ea) - 1U); cpu_write(ea, tmp); do_cmp(s_cpu.a, tmp); cyc = 8; break;

            /* ISB / ISC (INC + SBC) */
            case 0xE7: ea = ADDR_ZP();  tmp = (uint8_t)(NES_RAM[ea] + 1U);  NES_RAM[ea] = tmp;  do_sbc(tmp); cyc = 5; break;
            case 0xF7: ea = ADDR_ZPX(); tmp = (uint8_t)(NES_RAM[ea] + 1U);  NES_RAM[ea] = tmp;  do_sbc(tmp); cyc = 6; break;
            case 0xEF: ea = ADDR_ABS(); tmp = (uint8_t)(cpu_read(ea) + 1U); cpu_write(ea, tmp); do_sbc(tmp); cyc = 6; break;
            case 0xFF: ea = ADDR_ABX(); tmp = (uint8_t)(cpu_read(ea) + 1U); cpu_write(ea, tmp); do_sbc(tmp); cyc = 7; break;
            case 0xFB: ea = ADDR_ABY(); tmp = (uint8_t)(cpu_read(ea) + 1U); cpu_write(ea, tmp); do_sbc(tmp); cyc = 7; break;
            case 0xE3: ea = addr_izx(); tmp = (uint8_t)(cpu_read(ea) + 1U); cpu_write(ea, tmp); do_sbc(tmp); cyc = 8; break;
            case 0xF3: ea = addr_izy(); tmp = (uint8_t)(cpu_read(ea) + 1U); cpu_write(ea, tmp); do_sbc(tmp); cyc = 8; break;

            /* SLO (ASL + ORA) */
            case 0x07: ea = ADDR_ZP();  tmp = do_asl(NES_RAM[ea]);  NES_RAM[ea] = tmp;  s_cpu.a |= tmp; set_nz(s_cpu.a); cyc = 5; break;
            case 0x17: ea = ADDR_ZPX(); tmp = do_asl(NES_RAM[ea]);  NES_RAM[ea] = tmp;  s_cpu.a |= tmp; set_nz(s_cpu.a); cyc = 6; break;
            case 0x0F: ea = ADDR_ABS(); tmp = do_asl(cpu_read(ea)); cpu_write(ea, tmp); s_cpu.a |= tmp; set_nz(s_cpu.a); cyc = 6; break;
            case 0x1F: ea = ADDR_ABX(); tmp = do_asl(cpu_read(ea)); cpu_write(ea, tmp); s_cpu.a |= tmp; set_nz(s_cpu.a); cyc = 7; break;
            case 0x1B: ea = ADDR_ABY(); tmp = do_asl(cpu_read(ea)); cpu_write(ea, tmp); s_cpu.a |= tmp; set_nz(s_cpu.a); cyc = 7; break;
            case 0x03: ea = addr_izx(); tmp = do_asl(cpu_read(ea)); cpu_write(ea, tmp); s_cpu.a |= tmp; set_nz(s_cpu.a); cyc = 8; break;
            case 0x13: ea = addr_izy(); tmp = do_asl(cpu_read(ea)); cpu_write(ea, tmp); s_cpu.a |= tmp; set_nz(s_cpu.a); cyc = 8; break;

            /* RLA (ROL + AND) */
            case 0x27: ea = ADDR_ZP();  tmp = do_rol(NES_RAM[ea]);  NES_RAM[ea] = tmp;  s_cpu.a &= tmp; set_nz(s_cpu.a); cyc = 5; break;
            case 0x37: ea = ADDR_ZPX(); tmp = do_rol(NES_RAM[ea]);  NES_RAM[ea] = tmp;  s_cpu.a &= tmp; set_nz(s_cpu.a); cyc = 6; break;
            case 0x2F: ea = ADDR_ABS(); tmp = do_rol(cpu_read(ea)); cpu_write(ea, tmp); s_cpu.a &= tmp; set_nz(s_cpu.a); cyc = 6; break;
            case 0x3F: ea = ADDR_ABX(); tmp = do_rol(cpu_read(ea)); cpu_write(ea, tmp); s_cpu.a &= tmp; set_nz(s_cpu.a); cyc = 7; break;
            case 0x3B: ea = ADDR_ABY(); tmp = do_rol(cpu_read(ea)); cpu_write(ea, tmp); s_cpu.a &= tmp; set_nz(s_cpu.a); cyc = 7; break;
            case 0x23: ea = addr_izx(); tmp = do_rol(cpu_read(ea)); cpu_write(ea, tmp); s_cpu.a &= tmp; set_nz(s_cpu.a); cyc = 8; break;
            case 0x33: ea = addr_izy(); tmp = do_rol(cpu_read(ea)); cpu_write(ea, tmp); s_cpu.a &= tmp; set_nz(s_cpu.a); cyc = 8; break;

            /* SRE (LSR + EOR) */
            case 0x47: ea = ADDR_ZP();  tmp = do_lsr(NES_RAM[ea]);  NES_RAM[ea] = tmp;  s_cpu.a ^= tmp; set_nz(s_cpu.a); cyc = 5; break;
            case 0x57: ea = ADDR_ZPX(); tmp = do_lsr(NES_RAM[ea]);  NES_RAM[ea] = tmp;  s_cpu.a ^= tmp; set_nz(s_cpu.a); cyc = 6; break;
            case 0x4F: ea = ADDR_ABS(); tmp = do_lsr(cpu_read(ea)); cpu_write(ea, tmp); s_cpu.a ^= tmp; set_nz(s_cpu.a); cyc = 6; break;
            case 0x5F: ea = ADDR_ABX(); tmp = do_lsr(cpu_read(ea)); cpu_write(ea, tmp); s_cpu.a ^= tmp; set_nz(s_cpu.a); cyc = 7; break;
            case 0x5B: ea = ADDR_ABY(); tmp = do_lsr(cpu_read(ea)); cpu_write(ea, tmp); s_cpu.a ^= tmp; set_nz(s_cpu.a); cyc = 7; break;
            case 0x43: ea = addr_izx(); tmp = do_lsr(cpu_read(ea)); cpu_write(ea, tmp); s_cpu.a ^= tmp; set_nz(s_cpu.a); cyc = 8; break;
            case 0x53: ea = addr_izy(); tmp = do_lsr(cpu_read(ea)); cpu_write(ea, tmp); s_cpu.a ^= tmp; set_nz(s_cpu.a); cyc = 8; break;

            /* RRA (ROR + ADC) */
            case 0x67: ea = ADDR_ZP();  tmp = do_ror(NES_RAM[ea]);  NES_RAM[ea] = tmp;  do_adc(tmp); cyc = 5; break;
            case 0x77: ea = ADDR_ZPX(); tmp = do_ror(NES_RAM[ea]);  NES_RAM[ea] = tmp;  do_adc(tmp); cyc = 6; break;
            case 0x6F: ea = ADDR_ABS(); tmp = do_ror(cpu_read(ea)); cpu_write(ea, tmp); do_adc(tmp); cyc = 6; break;
            case 0x7F: ea = ADDR_ABX(); tmp = do_ror(cpu_read(ea)); cpu_write(ea, tmp); do_adc(tmp); cyc = 7; break;
            case 0x7B: ea = ADDR_ABY(); tmp = do_ror(cpu_read(ea)); cpu_write(ea, tmp); do_adc(tmp); cyc = 7; break;
            case 0x63: ea = addr_izx(); tmp = do_ror(cpu_read(ea)); cpu_write(ea, tmp); do_adc(tmp); cyc = 8; break;
            case 0x73: ea = addr_izy(); tmp = do_ror(cpu_read(ea)); cpu_write(ea, tmp); do_adc(tmp); cyc = 8; break;

            default:
                debug_6502(op, 1);
                cyc = 2;
                break;
        }

        if (s_cpu.dma_burn > 0)
        {
            cyc += s_cpu.dma_burn;
            s_cpu.dma_burn = 0;
        }

        remaining -= cyc;
        clocks    += (uint32_t)cyc;
    }

    /* Handle NMI raised immediately before/after scanline run (matching 6502.s exit_run check) */
    if (cpunmi)
    {
        cpunmi = 0;
        trigger_interrupt(NMI_VECTOR, 0);
        clocks += 7;
    }
}

#endif /* NES_CPU_BACKEND == NES_CPU_BACKEND_C */
