/**
 * @file    diskio.c
 * @brief   FatFs Disk I/O Driver (0: SDIO TF Card, 1: W25Q128 SPI Flash)
 */

#include "./MALLOC/malloc.h"
#include "./SYSTEM/usart/usart.h"
#include "./FATFS/source/diskio.h"
#include "./BSP/SDIO/sdio_sdcard.h"
#include "./BSP/NORFLASH/norflash.h"

#define SD_CARD                 0
#define EX_FLASH                1

#define SPI_FLASH_SECTOR_SIZE   512
#define SPI_FLASH_SECTOR_COUNT  (12 * 1024 * 2) /* First 12MB of W25Q128 reserved for FatFs */
#define SPI_FLASH_BLOCK_SIZE    8
#define SPI_FLASH_FATFS_BASE    0

DSTATUS disk_status(BYTE pdrv)
{
    (void)pdrv;
    return RES_OK;
}

DSTATUS disk_initialize(BYTE pdrv)
{
    uint8_t res = 0;

    switch (pdrv)
    {
        case SD_CARD:
            res = sd_init();
            break;

        case EX_FLASH:
            norflash_init();
            res = 0;
            break;

        default:
            res = 1;
            break;
    }

    return res ? STA_NOINIT : 0;
}

DRESULT disk_read(BYTE pdrv, BYTE *buff, DWORD sector, UINT count)
{
    uint8_t res = 0;
    uint8_t retry = 0;

    if (!count) return RES_PARERR;

    switch (pdrv)
    {
        case SD_CARD:
            res = sd_read_disk(buff, sector, count);
            while (res && retry < 3)
            {
                retry++;
                sd_init();
                res = sd_read_disk(buff, sector, count);
            }
            break;

        case EX_FLASH:
            while (count > 0)
            {
                /* Burst up to 64 sectors (32KB) per CS assertion for 21MHz SPI1 fast ROM loading */
                UINT chunk_sec = (count > 64U) ? 64U : count;
                uint16_t chunk_bytes = (uint16_t)(chunk_sec * SPI_FLASH_SECTOR_SIZE);
                norflash_read(buff, SPI_FLASH_FATFS_BASE + sector * SPI_FLASH_SECTOR_SIZE, chunk_bytes);
                sector += chunk_sec;
                buff   += chunk_bytes;
                count  -= chunk_sec;
            }
            res = 0;
            break;

        default:
            res = 1;
            break;
    }

    return (res == 0) ? RES_OK : RES_ERROR;
}

DRESULT disk_write(BYTE pdrv, const BYTE *buff, DWORD sector, UINT count)
{
    uint8_t res = 0;
    uint8_t retry = 0;

    if (!count) return RES_PARERR;

    switch (pdrv)
    {
        case SD_CARD:
            res = sd_write_disk((uint8_t *)buff, sector, count);
            while (res && retry < 3)
            {
                retry++;
                sd_init();
                res = sd_write_disk((uint8_t *)buff, sector, count);
            }
            break;

        case EX_FLASH:
            for (; count > 0; count--)
            {
                norflash_write((uint8_t *)buff, SPI_FLASH_FATFS_BASE + sector * SPI_FLASH_SECTOR_SIZE, SPI_FLASH_SECTOR_SIZE);
                sector++;
                buff += SPI_FLASH_SECTOR_SIZE;
            }
            res = 0;
            break;

        default:
            res = 1;
            break;
    }

    return (res == 0) ? RES_OK : RES_ERROR;
}

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff)
{
    DRESULT res;

    if (pdrv == SD_CARD)
    {
        switch (cmd)
        {
            case CTRL_SYNC:        res = RES_OK; break;
            case GET_SECTOR_SIZE:  *(DWORD *)buff = 512; res = RES_OK; break;
            case GET_BLOCK_SIZE:   *(WORD *)buff  = g_sd_card_info.CardBlockSize; res = RES_OK; break;
            case GET_SECTOR_COUNT: *(DWORD *)buff = (DWORD)(g_sd_card_info.CardCapacity / 512); res = RES_OK; break;
            default:               res = RES_PARERR; break;
        }
    }
    else if (pdrv == EX_FLASH)
    {
        switch (cmd)
        {
            case CTRL_SYNC:        res = RES_OK; break;
            case GET_SECTOR_SIZE:  *(WORD *)buff  = SPI_FLASH_SECTOR_SIZE; res = RES_OK; break;
            case GET_BLOCK_SIZE:   *(WORD *)buff  = SPI_FLASH_BLOCK_SIZE; res = RES_OK; break;
            case GET_SECTOR_COUNT: *(DWORD *)buff = SPI_FLASH_SECTOR_COUNT; res = RES_OK; break;
            default:               res = RES_PARERR; break;
        }
    }
    else
    {
        res = RES_ERROR;
    }

    return res;
}
