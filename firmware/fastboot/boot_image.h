#ifndef QCOM_MACOS_FB_BOOT_IMAGE_H
#define QCOM_MACOS_FB_BOOT_IMAGE_H

#include <stddef.h>
#include <stdint.h>

/* Raw arm64/arm64e XNU or a kernel-only Android boot image (v0..v4).
 * Legacy pages are 2/4/8/16 KiB, v3/v4 pages are 4 KiB. The final kernel
 * page may end at kernel_size or be zero-padded to the page boundary.
 * Return 0 with *kernel borrowing input and *kernel_size excluding padding.
 * On failure, return -1, clear the outputs and optionally write a terminated
 * ASCII reason. The caller owns the download buffer for the entire boot. */
int fb_boot_image(const uint8_t *input, size_t length, const uint8_t **kernel,
                  size_t *kernel_size, char *error, size_t error_cap);

#endif
