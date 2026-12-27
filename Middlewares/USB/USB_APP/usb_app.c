/**
 * @file    usb_app.c
 * @brief   Bare-metal USB OTG_FS Host HID Controller (USB Gamepad & USB Keyboard for NES)
 */

#include "usb_app.h"
#include "./SYSTEM/delay/delay.h"

USBH_HandleTypeDef hUSBHost;
_usb_app           usbx;

void OTG_FS_IRQHandler(void)
{
    HAL_HCD_IRQHandler(&g_hhcd);
}

static void USBH_UserProcess(USBH_HandleTypeDef *phost, uint8_t id)
{
    uint8_t dev_type;

    if (id == HOST_USER_CLASS_ACTIVE)
    {
        usbx.bDeviceState |= 0x80U;
        dev_type = phost->device.CfgDesc.Itf_Desc[phost->device.current_interface].bInterfaceProtocol;

        if (dev_type == HID_KEYBRD_BOOT_CODE)
        {
            usbx.hdevclass = 3; /* USB Keyboard */
        }
        else if (dev_type == HID_MOUSE_BOOT_CODE)
        {
            usbx.hdevclass = 2; /* USB Mouse */
        }
        else if (dev_type == 0)
        {
            usbx.hdevclass = 4; /* USB Gamepad */
        }
        else
        {
            usbx.hdevclass = 0;
        }
    }
    else if (id == HOST_USER_DISCONNECTION)
    {
        usbx.bDeviceState = 0;
        usbx.hdevclass    = 0;
        fcpad.ctrlval     = 0;
        fcpad1.ctrlval    = 0;
    }
}

static uint8_t usbapp_check_enumedead(USBH_HandleTypeDef *phost)
{
    static uint16_t errcnt = 0;

    if (phost->gState == HOST_ENUMERATION &&
        (phost->EnumState == ENUM_IDLE || phost->EnumState == ENUM_GET_FULL_DEV_DESC))
    {
        errcnt++;
        if (errcnt > 2000)
        {
            errcnt = 0;
            RCC->AHB2RSTR |= (1UL << 7);
            delay_ms(5);
            RCC->AHB2RSTR &= ~(1UL << 7);
            return 1;
        }
    }
    else
    {
        errcnt = 0;
    }
    return 0;
}

void usbapp_init(void)
{
    memset(&usbx, 0, sizeof(usbx));
    fcpad.ctrlval  = 0;
    fcpad1.ctrlval = 0;
    usbapp_mode_set(USBH_HID_MODE);
}

void usbapp_pulling(void)
{
    USBH_Process(&hUSBHost);

    if (usbx.hdevclass == 3)
    {
        USBH_HID_GetKeybdInfo(&hUSBHost);
    }
    else if (usbx.hdevclass == 4)
    {
        USBH_HID_GetGamePadInfo(&hUSBHost);
    }

    if (usbapp_check_enumedead(&hUSBHost))
    {
        usbapp_mode_set(USBH_HID_MODE);
    }
}

void usbapp_mode_stop(void)
{
    if (hUSBHost.pActiveClass != NULL)
    {
        USBH_HID_InterfaceDeInit(&hUSBHost);
    }
    USBH_DeInit(&hUSBHost);

    RCC->AHB2RSTR |= (1UL << 7);
    delay_ms(5);
    RCC->AHB2RSTR &= ~(1UL << 7);

    memset(&hUSBHost, 0, sizeof(USBH_HandleTypeDef));
    usbx.bDeviceState = 0;
    usbx.hdevclass    = 0;
    fcpad.ctrlval     = 0;
    fcpad1.ctrlval    = 0;
}

void usbapp_mode_set(uint8_t mode)
{
    if (usbx.mode == USBH_HID_MODE)
    {
        usbapp_mode_stop();
    }
    usbx.mode = mode;

    USBH_Init(&hUSBHost, USBH_UserProcess, 0);
    USBH_RegisterClass(&hUSBHost, USBH_HID_CLASS);
    USBH_Start(&hUSBHost);
}
