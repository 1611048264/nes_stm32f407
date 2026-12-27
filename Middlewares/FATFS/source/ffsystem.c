/**
 * @file    ffsystem.c
 * @brief   Bare-metal FatFs critical section, dynamic memory & timestamp hooks (no RTOS required)
 */

#include "./SYSTEM/sys/sys.h"
#include "./MALLOC/malloc.h"
#include "./FATFS/source/ff.h"

static volatile uint32_t s_ff_primask   = 0;
static volatile uint8_t  s_ff_lock_nest = 0;

/**
 * @brief   Enter critical section for polling-mode SDIO/SPI block transfers
 *          (prevents USB OTG_FS ISR from causing SDIO FIFO RXOVERR/TXUNDERR)
 */
void ff_enter(FATFS *fs)
{
    (void)fs;
    if (s_ff_lock_nest == 0U)
    {
        s_ff_primask = __get_PRIMASK();
        __disable_irq();
    }
    s_ff_lock_nest++;
}

/**
 * @brief   Leave critical section and restore prior interrupt state
 */
void ff_leave(FATFS *fs)
{
    (void)fs;
    if (s_ff_lock_nest > 0U)
    {
        s_ff_lock_nest--;
        if (s_ff_lock_nest == 0U)
        {
            __set_PRIMASK(s_ff_primask);
        }
    }
}

DWORD get_fattime(void)
{
    /* Return static valid FAT timestamp: 2026-01-01 00:00:00 */
    return ((DWORD)(2026 - 1980) << 25) | ((DWORD)1 << 21) | ((DWORD)1 << 16);
}

void *ff_memalloc(UINT size)
{
    return (void *)mymalloc(SRAMIN, size);
}

void ff_memfree(void *mf)
{
    myfree(SRAMIN, mf);
}
