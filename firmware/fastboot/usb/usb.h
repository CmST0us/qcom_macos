#ifndef QCOM_MACOS_USB_FASTBOOT_H
#define QCOM_MACOS_USB_FASTBOOT_H

#include "../fb_proto.h"

#define USB_UDC "a600000.usb"
#ifdef QCOM_MACOS_BOOT_FIXTURE
#define ESP_MOUNT "esp"
#define EFIVARS "vars"
#else
#define ESP_MOUNT "/esp"
#define EFIVARS "/sys/firmware/efi/efivars"
#endif

enum esp_source { ESP_UNAVAILABLE, ESP_UFS, ESP_NVME };
enum esp_source mount_esp(void);
int open_system_partition(int esp, enum esp_source source);
void cable_init(int esp, enum esp_source source);
void cable_close(void);
int cable_variable(void *user, const char *key, char *value, size_t capacity);
int cable_target(void *user, const char *name, const char **type, uint64_t *size);
int flash_usb(void *user, const char *name, const uint8_t *data, size_t size,
              char *error, size_t capacity);
int prepare_boot(void *user, const uint8_t *data, size_t size, fb_info_fn info,
                 void *info_ctx, char *error, size_t capacity);
const char *boot_route(void);
int clear_bootfail(void);
int flash_esp(void *user, const char *name, const uint8_t *data, size_t size,
              char *error, size_t capacity);
int usb_serve(int esp_ready);

#endif
