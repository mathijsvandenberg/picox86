/*
 * usb_descriptors.c - the picox86 USB device: two serial ports.
 *
 * Interfaces 0-2 are exactly the SDK's stdio layout (serial port + picotool's
 * reset interface), so Windows keeps the drivers it already installed for
 * them and picotool can still reboot the board. Interfaces 3-4 add a second
 * serial port: the link GertieBoardLoader serves the BIOS and floppy over,
 * as it does over the Gertie board's FTDI cable. VID/PID are the SDK's.
 */
#include "tusb.h"
#include "pico/stdio_usb/reset_interface.h"
#include "pico/unique_id.h"

#if PICO_RP2040
#define USBD_PID 0x000A            /* Raspberry Pi Pico SDK CDC for RP2040 */
#else
#define USBD_PID 0x0009            /* Raspberry Pi Pico SDK CDC */
#endif

enum { ITF_CONSOLE = 0, ITF_RESET = 2, ITF_LINK = 3, ITF_TOTAL = 5 };
enum { STR_LANG, STR_MANUF, STR_PRODUCT, STR_SERIAL, STR_CONSOLE, STR_RESET, STR_LINK, STR_COUNT };

#define TUD_RPI_RESET_DESC_LEN 9
#define TUD_RPI_RESET_DESCRIPTOR(_itfnum, _stridx) \
    9, TUSB_DESC_INTERFACE, _itfnum, 0, 0, TUSB_CLASS_VENDOR_SPECIFIC, \
    RESET_INTERFACE_SUBCLASS, RESET_INTERFACE_PROTOCOL, _stridx,

#define CONFIG_LEN (TUD_CONFIG_DESC_LEN + 2 * TUD_CDC_DESC_LEN + TUD_RPI_RESET_DESC_LEN)

static const tusb_desc_device_t desc_device = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0210,
    .bDeviceClass = TUSB_CLASS_MISC,
    .bDeviceSubClass = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = 0x2E8A,
    .idProduct = USBD_PID,
    .bcdDevice = 0x0100,
    .iManufacturer = STR_MANUF,
    .iProduct = STR_PRODUCT,
    .iSerialNumber = STR_SERIAL,
    .bNumConfigurations = 1,
};

static const uint8_t desc_config[CONFIG_LEN] = {
    TUD_CONFIG_DESCRIPTOR(1, ITF_TOTAL, 0, CONFIG_LEN, 0, 250),
    TUD_CDC_DESCRIPTOR(ITF_CONSOLE, STR_CONSOLE, 0x81, 8, 0x02, 0x82, 64),
    TUD_RPI_RESET_DESCRIPTOR(ITF_RESET, STR_RESET)
    TUD_CDC_DESCRIPTOR(ITF_LINK, STR_LINK, 0x83, 8, 0x04, 0x84, 64),
};

static char serial_str[PICO_UNIQUE_BOARD_ID_SIZE_BYTES * 2 + 1];

static const char *const desc_str[STR_COUNT] = {
    [STR_MANUF] = "Raspberry Pi",
    [STR_PRODUCT] = "picox86",
    [STR_SERIAL] = serial_str,
    [STR_CONSOLE] = "picox86 console",
    [STR_RESET] = "Reset",
    [STR_LINK] = "picox86 Gertie link",
};

const uint8_t *tud_descriptor_device_cb(void)
{
    return (const uint8_t *)&desc_device;
}

const uint8_t *tud_descriptor_configuration_cb(uint8_t index)
{
    (void)index;
    return desc_config;
}

const uint16_t *tud_descriptor_string_cb(uint8_t index, uint16_t langid)
{
    static uint16_t out[32];
    unsigned len;
    (void)langid;

    if (!serial_str[0])
        pico_get_unique_board_id_string(serial_str, sizeof serial_str);
    if (index == STR_LANG) {
        out[1] = 0x0409;                    /* English */
        len = 1;
    } else {
        const char *s;
        if (index >= STR_COUNT || !(s = desc_str[index]))
            return NULL;
        for (len = 0; len < 31 && s[len]; len++)
            out[1 + len] = (uint8_t)s[len];
    }
    out[0] = (uint16_t)((TUSB_DESC_STRING << 8) | (2 * len + 2));
    return out;
}
