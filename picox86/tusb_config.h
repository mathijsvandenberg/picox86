/*
 * tusb_config.h - TinyUSB setup for the picox86 firmware.
 *
 * The SDK's USB stdio normally brings its own TinyUSB configuration with one
 * serial port. picox86 has two (see usb_descriptors.c): the console, which
 * stays the SDK's stdio, and the link to GertieBoardLoader. Linking
 * tinyusb_device tells the SDK that this file and usb_descriptors.c take
 * over; the firmware then calls tud_task() itself.
 */
#ifndef PICOX86_TUSB_CONFIG_H
#define PICOX86_TUSB_CONFIG_H

#include "pico/stdio_usb.h"

#define CFG_TUSB_RHPORT0_MODE   (OPT_MODE_DEVICE)

#define CFG_TUD_CDC             (2)       /* 0: console, 1: loader link */
#define CFG_TUD_CDC_RX_BUFSIZE  (256)     /* link.c streams sectors through */
#define CFG_TUD_CDC_TX_BUFSIZE  (256)     /* (bigger ones cost a Pico 16 KB of PC RAM) */

/* As in the SDK's configuration: the vendor driver only serves the
 * Microsoft OS 2.0 descriptor of picotool's reset interface. */
#if !PICO_STDIO_USB_RESET_INTERFACE_SUPPORT_MS_OS_20_DESCRIPTOR
#define CFG_TUD_VENDOR          (0)
#else
#define CFG_TUD_VENDOR          (1)
#define CFG_TUD_VENDOR_RX_BUFSIZE (256)
#define CFG_TUD_VENDOR_TX_BUFSIZE (256)
#endif

#endif
