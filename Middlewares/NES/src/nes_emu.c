/**
 * @file    nes_emu.c
 * @brief   Portable NES Emulator - Lifecycle, Memory Manager, ROM Loader & NTSC Frame Loop
 */

#include <string.h>
#include "nes_emu.h"
#include "nes_ppu.h"
#include "nes_mapper.h"
#include "nes_apu.h"

/* =========================================================================================
 * Core Global State Definitions
 * ========================================================================================= */
int             MapperNo        = 0;
int             NES_scanline    = 0;
int             ROM_8K_SIZE     = 0;
int             VROM_1K_SIZE    = 0;
int             VROM_8K_SIZE    = 0;
uint32_t        NESrom_crc32    = 0;

uint8_t         PADdata0        = 0;
uint8_t         PADdata1        = 0;
uint8_t        *NES_RAM         = NULL; /* 1024-byte aligned 2KB 6502 internal RAM */
static void    *s_nes_ram_raw   = NULL; /* Raw unaligned pointer returned by allocator */
uint8_t        *NES_SRAM        = NULL; /* 8KB Cartridge WRAM ($6000-$7FFF) */
NES_header     *RomHeader       = NULL;
MAPPER         *NES_Mapper      = NULL;
MapperCommRes  *MAPx            = NULL;

uint8_t        *spr_ram         = NULL;
ppu_data       *ppu             = NULL;
uint8_t        *VROM_banks      = NULL;
uint8_t        *VROM_tiles      = NULL;
static uint8_t  s_vrom_banks_owned = 0;
static uint8_t  s_vrom_tiles_owned = 0;

apu_t          *apu             = NULL;
int16_t        *wave_buffers    = NULL;

uint8_t        *romfile         = NULL;
volatile uint32_t g_nes_framecnt   = 0;
static volatile uint8_t s_nes_skip_frame = NES_SKIP_FRAME;

void nes_emu_set_frame_skip(uint8_t skip_frames)
{
    s_nes_skip_frame = skip_frames;
}

/* =========================================================================================
 * Internal Memory Allocation & Cleanup
 * ========================================================================================= */

static void nes_core_free(void)
{
    if (s_nes_ram_raw) { nes_port_free(s_nes_ram_raw, NES_MEM_FAST); s_nes_ram_raw = NULL; }
    NES_RAM = NULL;

    if (NES_SRAM)      { nes_port_free(NES_SRAM,      NES_MEM_FAST); NES_SRAM      = NULL; }
    if (RomHeader)     { nes_port_free(RomHeader,     NES_MEM_FAST); RomHeader     = NULL; }
    if (NES_Mapper)    { nes_port_free(NES_Mapper,    NES_MEM_FAST); NES_Mapper    = NULL; }
    if (spr_ram)       { nes_port_free(spr_ram,       NES_MEM_FAST); spr_ram       = NULL; }
    if (ppu)           { nes_port_free(ppu,           NES_MEM_FAST); ppu           = NULL; }

#if NES_ENABLE_SOUND
    if (apu)           { nes_port_free(apu,           NES_MEM_FAST); apu           = NULL; }
    if (wave_buffers)  { nes_port_free(wave_buffers,  NES_MEM_FAST); wave_buffers  = NULL; }
#endif

    /* Fixed: Only free VROM_banks / VROM_tiles if dynamically allocated (never free XIP/ROM slice!) */
    if (s_vrom_banks_owned && VROM_banks)
    {
        nes_port_free(VROM_banks, NES_MEM_FAST);
    }
    if (s_vrom_tiles_owned && VROM_tiles)
    {
        nes_port_free(VROM_tiles, NES_MEM_SLOW);
    }
    VROM_banks         = NULL;
    VROM_tiles         = NULL;
    s_vrom_banks_owned = 0;
    s_vrom_tiles_owned = 0;

    if (MAP1)          { nes_port_free(MAP1,          NES_MEM_FAST); MAP1          = NULL; }
    if (MAPx)          { nes_port_free(MAPx,          NES_MEM_FAST); MAPx          = NULL; }
}

static nes_err_t nes_core_malloc(void)
{
    /* Single-shot 1024-byte aligned allocation for 2KB NES_RAM (required by 6502.s stack pointer trick) */
    s_nes_ram_raw = nes_port_malloc(0x800U + 1024U, NES_MEM_FAST);
    if (s_nes_ram_raw != NULL)
    {
        uintptr_t aligned = ((uintptr_t)s_nes_ram_raw + 1023U) & ~(uintptr_t)1023U;
        NES_RAM = (uint8_t *)aligned;
    }

    NES_SRAM   = (uint8_t *)   nes_port_malloc(0x2000U,            NES_MEM_FAST);
    RomHeader  = (NES_header *)nes_port_malloc(sizeof(NES_header), NES_MEM_FAST);
    NES_Mapper = (MAPPER *)    nes_port_malloc(sizeof(MAPPER),     NES_MEM_FAST);
    spr_ram    = (uint8_t *)   nes_port_malloc(0x100U,             NES_MEM_FAST);
    ppu        = (ppu_data *)  nes_port_malloc(sizeof(ppu_data),   NES_MEM_FAST);

#if NES_ENABLE_SOUND
    apu          = (apu_t *)  nes_port_malloc(sizeof(apu_t),                    NES_MEM_FAST);
    wave_buffers = (int16_t *)nes_port_malloc(APU_PCMBUF_SIZE * sizeof(int16_t), NES_MEM_FAST);
#endif

    if (!NES_RAM || !NES_SRAM || !RomHeader || !NES_Mapper || !spr_ram || !ppu
#if NES_ENABLE_SOUND
        || !apu || !wave_buffers
#endif
       )
    {
        nes_core_free();
        return NES_ERR_NOMEM;
    }

    memset(NES_RAM,    0, 0x800U);
    memset(NES_SRAM,   0, 0x2000U);
    memset(RomHeader,  0, sizeof(NES_header));
    memset(NES_Mapper, 0, sizeof(MAPPER));
    memset(spr_ram,    0, 0x100U);
    memset(ppu,        0, sizeof(ppu_data));

#if NES_ENABLE_SOUND
    memset(apu,          0, sizeof(apu_t));
    memset(wave_buffers, 0, APU_PCMBUF_SIZE * sizeof(int16_t));
#endif

    return NES_OK;
}

/* =========================================================================================
 * iNES Header Parsing, CHR Pre-Decoding & Mapper Resource Allocation
 * ========================================================================================= */

static nes_err_t nes_parse_rom(const uint8_t *image, uint32_t image_size)
{
    const uint8_t *p = image;
    uint32_t offset = 16U;
    uint32_t prg_bytes, chr_bytes;
    int i;

    /* Fixed: Strictly reject non-iNES files instead of returning 0 (success) */
    if (image == NULL || image_size < 16U ||
        p[0] != 'N' || p[1] != 'E' || p[2] != 'S' || p[3] != 0x1AU)
    {
        return NES_ERR_FILE;
    }

    memcpy(RomHeader, p, sizeof(NES_header));
    if (RomHeader->num_16k_rom_banks == 0)
    {
        return NES_ERR_FILE;
    }

    if (RomHeader->flags_1 & 0x04U)
    {
        offset += 512U; /* 512-byte Trainer present */
    }

    prg_bytes = (uint32_t)RomHeader->num_16k_rom_banks * 0x4000U;
    chr_bytes = (uint32_t)RomHeader->num_8k_vrom_banks * 0x2000U;

    if (offset + prg_bytes + chr_bytes > image_size)
    {
        return NES_ERR_FILE;
    }

    NESrom_crc32 = nes_get_crc32(image + 16U, image_size - 16U);

    if (RomHeader->num_8k_vrom_banks > 0)
    {
        /* Point directly into ROM image (Zero-Copy for CHR-ROM!) */
        VROM_banks         = (uint8_t *)(uintptr_t)(image + offset + prg_bytes);
        s_vrom_banks_owned = 0;

#if NES_RAM_SPEED == 1
        VROM_tiles         = VROM_banks;
        s_vrom_tiles_owned = 0;
#else
        VROM_tiles = (uint8_t *)nes_port_malloc(chr_bytes, NES_MEM_SLOW);
        if (VROM_tiles != NULL)
        {
            s_vrom_tiles_owned = 1;
            compile((int)(chr_bytes / 16U), VROM_banks, VROM_tiles);
        }
        else
        {
            /* Graceful OOM fallback if NES_RAM_SPEED==0 fails to allocate large CHR cache: cannot mix formats unless NES_RAM_SPEED==1 */
            return NES_ERR_NOMEM;
        }
#endif
    }
    else
    {
        /* Cartridge uses 8KB writable CHR-RAM */
        VROM_banks = (uint8_t *)nes_port_malloc(8U * 1024U, NES_MEM_FAST);
        if (VROM_banks == NULL)
        {
            return NES_ERR_NOMEM;
        }
        s_vrom_banks_owned = 1;
        memset(VROM_banks, 0, 8U * 1024U);

#if NES_RAM_SPEED == 1
        VROM_tiles         = VROM_banks;
        s_vrom_tiles_owned = 0;
#else
        VROM_tiles = (uint8_t *)nes_port_malloc(8U * 1024U, NES_MEM_SLOW);
        if (VROM_tiles == NULL)
        {
            return NES_ERR_NOMEM;
        }
        s_vrom_tiles_owned = 1;
        memset(VROM_tiles, 0, 8U * 1024U);
#endif
    }

    ROM_8K_SIZE  = (int)RomHeader->num_16k_rom_banks * 2;
    VROM_1K_SIZE = (int)RomHeader->num_8k_vrom_banks * 8;
    VROM_8K_SIZE = (int)RomHeader->num_8k_vrom_banks;

    MapperNo = (RomHeader->flags_1 >> 4) | (RomHeader->flags_2 & 0xF0U);
    if (RomHeader->flags_2 & 0x0EU)
    {
        /* Dirty iNES header (e.g., "DiskDude!" signature in bytes 7..15): ignore upper nibble */
        MapperNo = RomHeader->flags_1 >> 4;
    }

#if NES_ENABLE_LOG
    nes_port_log("[NES] PRG:%uKB CHR:%uKB Mapper:%d CRC32:%08X\r\n",
                 (unsigned)(prg_bytes / 1024U), (unsigned)(chr_bytes / 1024U),
                 MapperNo, (unsigned)NESrom_crc32);
#endif

    /* Fixed: Break immediately upon hitting -1 sentinel instead of reading 208 ints out-of-bounds! */
    for (i = 0; ; i++)
    {
        if (MapTab[i] == MapperNo)
        {
            break;
        }
        if (MapTab[i] == -1)
        {
            return NES_ERR_UNSUP_MAP;
        }
    }

    switch (MapperNo)
    {
        case 1:
            MAP1 = (Mapper1Res *)nes_port_malloc(sizeof(Mapper1Res), NES_MEM_FAST);
            if (!MAP1) return NES_ERR_NOMEM;
            memset(MAP1, 0, sizeof(Mapper1Res));
            break;

        case 4:  case 6:  case 16: case 17: case 18: case 19:
        case 21: case 23: case 24: case 25: case 64: case 65:
        case 67: case 69: case 85: case 189:
            MAPx = (MapperCommRes *)nes_port_malloc(sizeof(MapperCommRes), NES_MEM_FAST);
            if (!MAPx) return NES_ERR_NOMEM;
            memset(MAPx, 0, sizeof(MapperCommRes));
            break;

        default:
            break;
    }

    return NES_OK;
}

/* =========================================================================================
 * NTSC Master Frame Loop (262 Scanlines @ 60Hz)
 * ========================================================================================= */

static void nes_emulate_loop(void)
{
    uint8_t nes_frame = 0;  /* Fixed: Explicitly initialized to 0 */
    uint8_t exit_req  = 0;

    while (!exit_req)
    {
        /* Visible scanlines 0 .. 239 */
        PPU_start_frame();
        if (nes_frame == 0)
        {
            nes_port_video_start_frame();
        }

        for (NES_scanline = 0; NES_scanline < 240; NES_scanline++)
        {
            run6502(113U * 256U);
            NES_Mapper->HSync(NES_scanline);

            if (nes_frame == 0)
            {
                scanline_draw(NES_scanline);
            }
            else
            {
                do_scanline_and_dont_draw(NES_scanline);
            }
        }

        if (nes_frame == 0)
        {
            nes_port_video_end_frame();
        }

        /* Post-render idle scanline 240 */
        NES_scanline = 240;
        run6502(113U * 256U);
        NES_Mapper->HSync(NES_scanline);

        /* Enter Vertical Blanking (VBlank) */
        start_vblank();
        if (NMI_enabled())
        {
            cpunmi = 1;
            run6502(7U * 256U);
        }
        NES_Mapper->VSync();

        /* VBlank scanlines 241 .. 261 */
        for (NES_scanline = 241; NES_scanline < 262; NES_scanline++)
        {
            run6502(113U * 256U);
            NES_Mapper->HSync(NES_scanline);
        }
        end_vblank();

        /* Poll controllers, synthesize audio, and synchronize to 60Hz */
        nes_port_input_poll(&PADdata0, &PADdata1, &exit_req);
        apu_soundoutput();
        nes_port_frame_sync();

        g_nes_framecnt++;
        nes_frame++;
        if (nes_frame > s_nes_skip_frame)
        {
            nes_frame = 0;
        }
    }
}

/* =========================================================================================
 * Public Entry Points
 * ========================================================================================= */

nes_err_t nes_emu_run_memory(const uint8_t *rom_image, uint32_t rom_size)
{
    nes_err_t err;
#if NES_ENABLE_SOUND
    int audio_opened = 0;
#endif

    err = nes_core_malloc();
    if (err != NES_OK)
    {
        return err;
    }

    romfile = (uint8_t *)(uintptr_t)rom_image;
    err = nes_parse_rom(rom_image, rom_size);
    if (err != NES_OK)
    {
        romfile = NULL;
        nes_core_free();
        return err;
    }

    if (nes_port_video_init(NES_SCREEN_WIDTH, NES_SCREEN_HEIGHT) != 0)
    {
        romfile = NULL;
        nes_core_free();
        return NES_ERR_VIDEO;
    }

    PADdata0 = 0;
    PADdata1 = 0;
    clocks   = 0;

    cpu6502_init();
    Mapper_Init();
    PPU_reset();
    apu_init();

#if NES_ENABLE_SOUND
    if (nes_port_audio_init(APU_SAMPLE_RATE, APU_PCMBUF_SIZE) == 0)
    {
        audio_opened = 1;
    }
#endif

    nes_emulate_loop();

#if NES_ENABLE_SOUND
    if (audio_opened)
    {
        nes_port_audio_deinit();
    }
#endif

    nes_port_video_deinit();
    romfile = NULL;
    nes_core_free();
    return NES_OK;
}

#if NES_ENABLE_FILESYSTEM
nes_err_t nes_emu_run_file(const char *filepath)
{
    uint8_t  *file_buf  = NULL;
    uint32_t  file_size = 0;
    nes_err_t err;
    int       rc;

    rc = nes_port_file_load(filepath, &file_buf, &file_size);
    if (rc == 1) return NES_ERR_NOMEM;
    if (rc != 0 || file_buf == NULL) return NES_ERR_FILE;

    err = nes_emu_run_memory(file_buf, file_size);
    nes_port_file_unload(file_buf);
    return err;
}
#endif

void debug_6502(uint16_t reg0, uint8_t reg1)
{
#if NES_ENABLE_LOG
    nes_port_log("[6502] Trap addr/op=0x%04X type=%u\r\n", (unsigned)reg0, (unsigned)reg1);
#else
    (void)reg0;
    (void)reg1;
#endif
}
