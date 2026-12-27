/**
 * @file    nes_cheat.h
 * @brief   In-Game 6502 Memory Value Scanner ("Cheat Engine") & VirtuaNES Cheat Code Manager
 * @details Supports:
 *          1. Interactive 6502 RAM Value Scanner across all 10KB writable RAM
 *             ($0000-$07FF NES_RAM + $6000-$7FFF Cartridge WRAM) with Exact, N/N-1,
 *             Snapshot, Decreased (<), Increased (>), and Unchanged (==) filters.
 *          2. Direct VirtuaNES / Raw Hex Cheat Code Editor (AAAA-0L-VV / AAAA-02-VVVV)
 *             supporting per-frame 1-byte/2-byte memory freeze and one-shot RAM/WRAM/PRG-ROM pokes.
 */

#ifndef NES_CHEAT_H
#define NES_CHEAT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NES_MAX_CHEATS          16U

typedef enum
{
    CHEAT_OP_ONCE_1B = 0U,  /* VirtuaNES -00- : One-shot 1-byte poke (RAM / WRAM / PRG-ROM) */
    CHEAT_OP_LOCK_1B = 1U,  /* VirtuaNES -01- : Per-frame 1-byte freeze (default)           */
    CHEAT_OP_LOCK_2B = 2U   /* VirtuaNES -02- : Per-frame 2-byte little-endian freeze       */
} nes_cheat_op_t;

/**
 * @brief   Notify cheat engine that a ROM has booted (resets cheats if ROM CRC32 changed).
 */
void    nes_cheat_on_rom_start(void);

/**
 * @brief   Release temporary scanner buffers in SRAMEX when exiting a ROM (keeps active cheats).
 */
void    nes_cheat_on_rom_stop(void);

/**
 * @brief   Apply all enabled per-frame memory locks (call once per VBlank in nes_port_input_poll).
 */
void    nes_cheat_apply_frame(void);

/**
 * @brief   Return count of currently enabled per-frame cheat slots (for UI badge display).
 */
uint8_t nes_cheat_active_count(void);

/**
 * @brief   Safe side-effect-free 6502 memory read ($0000-$1FFF RAM, $6000-$7FFF WRAM, $8000-$FFFF PRG).
 */
uint8_t nes_cheat_peek8(uint16_t addr);

/**
 * @brief   Safe 6502 memory write ($0000-$1FFF RAM, $6000-$7FFF WRAM, $8000-$FFFF RAM-backed PRG-ROM).
 * @return  1 on success, 0 if target address is unwritable I/O or internal Flash ROM.
 */
uint8_t nes_cheat_poke8(uint16_t addr, uint8_t val);

/**
 * @brief   Open the modal touchscreen 6502 Memory Scanner & VirtuaNES Cheat Manager dialog.
 */
void    nes_cheat_open_dialog(void);

#ifdef __cplusplus
}
#endif

#endif /* NES_CHEAT_H */
