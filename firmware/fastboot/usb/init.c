#define _GNU_SOURCE
#include "usb.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <unistd.h>

static int mount_fs(const char *name, const char *dir) {
    if (mkdir(dir, 0755) < 0 && errno != EEXIST) return -1;
    return mount(name, dir, name, 0, NULL);
}

int main(void) {
    if (getpid() != 1) {
        fprintf(stderr, "Run as initramfs PID 1 only\n");
        return 1;
    }
    if (mount_fs("devtmpfs", "/dev") || mount_fs("proc", "/proc") ||
        mount_fs("sysfs", "/sys") || mkdir(ESP_MOUNT, 0700)) {
        perror("early mount");
        goto restart;
    }

    enum esp_source source = mount_esp();
    int esp_ready = source != ESP_UNAVAILABLE;
    if (esp_ready) {
        int log = open(ESP_MOUNT "/EFI/Q8B/USB_FB.LOG",
                       O_WRONLY | O_CREAT | O_TRUNC | O_DSYNC, 0600);
        if (log >= 0) {
            dup2(log, STDERR_FILENO);
            if (log != STDERR_FILENO) close(log);
        }
    } else {
        perror("mount ESP");
    }

    fprintf(stderr, "Q8B USB Fastboot pid=1 root=initramfs esp=%s Q8B-CABLE-2\n",
            esp_ready ? "ok" : "missing");
    /* BootNext=000A belongs exclusively to the dual-boot UFS installation. */
    if (source == ESP_UFS && access(ESP_MOUNT "/EFI/Q8B/AUTO_BOOT.FLAG", F_OK) &&
        mount_fs("efivarfs", EFIVARS))
        perror("mount efivarfs");
    if (esp_ready) fprintf(stderr, "%s\n", boot_route());
    if (mount_fs("configfs", "/sys/kernel/config") || usb_serve(esp_ready) < 0)
        perror("USB Fastboot");
    cable_close();
    fprintf(stderr, "cold reboot\n");
    close(STDERR_FILENO);
    if (esp_ready) umount(ESP_MOUNT);

restart:
    sync();
    sleep(1);
    reboot(RB_AUTOBOOT);
    return 1;
}
