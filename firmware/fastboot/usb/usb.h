#ifndef Q8B_USB_FASTBOOT_H
#define Q8B_USB_FASTBOOT_H

#include "../fb_proto.h"

#define USB_UDC "a600000.usb"
#define ESP_MOUNT "/esp"

int mount_esp(void);
int flash_esp(void *user, const char *name, const uint8_t *data, size_t size,
              char *error, size_t capacity);
int usb_serve(int esp_ready);

#endif
