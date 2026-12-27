/**
 * @file    usb_app.h
 * @brief   Bare-metal USB OTG_FS Host HID Controller (USB Gamepad & USB Keyboard for NES)
 */

#ifndef __USB_APP_H
#define __USB_APP_H

#include "./SYSTEM/sys/sys.h"
#include "usbh_core.h"
#include "usbh_hid.h"
#include "usbh_hid_gamepad.h"
#include "usbh_hid_keybd.h"
#include <string.h>

#define USBH_HID_MODE       1

typedef struct
{
    uint8_t bDeviceState;   /* bit6: device plugged in; bit7: HID class active */
    uint8_t hdevclass;      /* 0: none, 2: mouse, 3: keyboard, 4: gamepad */
    uint8_t mode;
} _usb_app;

extern _usb_app           usbx;
extern USBH_HandleTypeDef hUSBHost;
extern HCD_HandleTypeDef  g_hhcd;

extern USBH_StatusTypeDef USBH_HID_InterfaceDeInit(USBH_HandleTypeDef *phost);
void KEYBRD_FCPAD_Decode(uint8_t *fcbuf, uint8_t mode);

void usbapp_init(void);
void usbapp_pulling(void);
void usbapp_mode_stop(void);
void usbapp_mode_set(uint8_t mode);

#endif
