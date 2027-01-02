#ifndef QCOM_MACOS_USB_MEDIA_H
#define QCOM_MACOS_USB_MEDIA_H

#include "usb.h"
#include <sys/types.h>

#define ESP_UUID "b8a21cc3-ff53-4af4-adb3-672415b8dbda"
#define NVME_ESP_BYTES (512u << 20)

struct nvme_target {
    char controller[32], disk[32], partition[36];
    ino_t controller_inode, disk_inode;
};

enum esp_source esp_selector(const char *path);
int observe_nvme(int sys, struct nvme_target *target);
int nvme_parent(int sys, int disk, const struct nvme_target *target);
int attr_is(int dir, const char *name, const char *expected);
int esp_identity(int dir, enum esp_source source);
int nvme_gpt(int disk, unsigned sector, uint64_t bytes);
int nvme_fat32(int partition);

#endif
