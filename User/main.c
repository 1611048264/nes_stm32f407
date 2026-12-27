/**
 ****************************************************************************************************
 * @file        main.c
 * @brief       STM32F407 Pure FC/NES Game Console (Standalone Bare-Metal Edition)
 * @details     Target Board: ALIENTEK Explorer STM32F407ZGT6 (168MHz, 1MB External SRAM, ES8388 I2S)
 *              Stripped of all non-NES RTOS/Network/Multimedia bloat; 100% of external SRAM (963KB)
 *              and CPU power are dedicated exclusively to the NES emulator.
 ****************************************************************************************************
 */

#include <stdio.h>
#include "./SYSTEM/sys/sys.h"
#include "./SYSTEM/delay/delay.h"
#include "./SYSTEM/usart/usart.h"
#include "./BSP/LED/led.h"
#include "./BSP/KEY/key.h"
#include "./BSP/BEEP/beep.h"
#include "./BSP/LCD/lcd.h"
#include "./BSP/SRAM/sram.h"
#include "./BSP/24CXX/24cxx.h"
#include "./BSP/NORFLASH/norflash.h"
#include "./BSP/SDIO/sdio_sdcard.h"
#include "./BSP/TOUCH/touch.h"
#include "./BSP/TPAD/tpad.h"
#include "./BSP/ES8388/es8388.h"
#include "./MALLOC/malloc.h"
#include "./FATFS/exfuns/exfuns.h"
#include "./TEXT/fonts.h"
#include "usb_app.h"
#include "nes_console_ui.h"

/**
 * @brief   Quick non-destructive 1MB external FSMC SRAM verification
 * @retval  0 on pass, 1 on error
 */
static uint8_t nes_board_sram_check(void)
{
    uint32_t addr;
    uint16_t pat = 0;
    uint16_t rd  = 0;

    for (addr = 0; addr < 1024U * 1024U; addr += 4096U)
    {
        sram_write((uint8_t *)&pat, addr, 2);
        pat++;
    }

    pat = 0;
    for (addr = 0; addr < 1024U * 1024U; addr += 4096U)
    {
        sram_read((uint8_t *)&rd, addr, 2);
        if (rd != pat)
        {
            return 1;
        }
        pat++;
    }
    return 0;
}

int main(void)
{
    sys_stm32_clock_init(336, 8, 2, 7);     /* 168MHz SYSCLK, 48MHz USB OTG_FS clock */
    delay_init(168);
    usart_init(84, 115200);

    led_init();
    key_init();
    beep_init();
    lcd_init();
    lcd_display_dir(1);                     /* Landscape Handheld Mode (800x480 on 4.3"/7" CTP) */
    sram_init();
    at24cxx_init();
    norflash_init();

    /* Mute ES8388 immediately on boot to prevent speaker pop */
    es8388_init();
    es8388_vol_set(0);

    lcd_clear(BLACK);
    lcd_show_string(10, 10, lcddev.width - 20, 24, 24, "STM32F407 NES CONSOLE", 0xFFE0);
    lcd_show_string(10, 42, lcddev.width - 20, 16, 16, "Checking 1MB External SRAM...", WHITE);

    if (nes_board_sram_check() != 0)
    {
        lcd_show_string(10, 64, lcddev.width - 20, 16, 16, "ERROR: External SRAM Fault!", RED);
        while (1)
        {
            LED0_TOGGLE();
            delay_ms(200);
        }
    }

    /* Initialize all 3 memory pools AFTER external SRAM test */
    my_mem_init(SRAMIN);
    my_mem_init(SRAMCCM);
    my_mem_init(SRAMEX);

    /* Mount FatFs drives (0: SD Card, 1: W25Q128 SPI Flash) */
    exfuns_init();
    if (sd_init() == 0 && f_mount(fs[0], "0:", 1) == FR_OK)
    {
        g_nes_sd_mounted = 1;
    }
    if (f_mount(fs[1], "1:", 1) == FR_OK)
    {
        g_nes_flash_mounted = 1;
    }

    /* Optional GBK Chinese font check (gracefully falls back to built-in ASCII if missing) */
    if (fonts_init() == 0)
    {
        g_nes_font_avail = 1;
    }
    else
    {
        g_nes_font_avail = 0;
    }

    /* Initialize Touchscreen AFTER lcd_display_dir(1) so CTP maps to 800x480 landscape */
    tp_dev.init();
    if (key_scan(1) == KEY0_PRES && (tp_dev.touchtype & 0x80U) == 0)
    {
        tp_adjust();
    }

    /* Initialize TPAD capacitive touch exit button */
    g_nes_tpad_avail = (tpad_init(8) == 0) ? 1U : 0U;

    /* Start USB OTG_FS Host in HID Mode (for USB Gamepad & USB Keyboard) */
    {
        char info[80];
        snprintf(info, sizeof(info), "LCD ID:0x%04X (%ux%u) Touch:%s",
                 lcddev.id, lcddev.width, lcddev.height,
                 (tp_dev.touchtype & 0x80U) ? "CTP Multi-Touch" : "RTP");
        lcd_show_string(10, 64, lcddev.width - 20, 16, 16, info, 0x07E0);
    }
    lcd_show_string(10, 86, lcddev.width - 20, 16, 16, "Starting USB Host HID & Virtual Gamepad...", WHITE);
    usbapp_init();

    printf("\r\n========================================\r\n");
    printf(" STM32F407 Pure NES Console Ready!\r\n");
    printf(" LCD ID: 0x%04X (%ux%u Landscape) | Touch:%s | Font:%u | SD:%u\r\n",
           lcddev.id, lcddev.width, lcddev.height,
           (tp_dev.touchtype & 0x80U) ? "CTP" : "RTP",
           g_nes_font_avail, g_nes_sd_mounted);
    printf("========================================\r\n");

    /* Enter NES Console Game Launcher */
    nes_console_run();
}

void HardFault_Handler(void)
{
    printf("[HARDFAULT] CFSR=0x%08X HFSR=0x%08X\r\n", (unsigned)SCB->CFSR, (unsigned)SCB->HFSR);
    while (1)
    {
        LED1_TOGGLE();
        for (volatile uint32_t i = 0; i < 0x3FFFFFUL; i++) {}
    }
}
