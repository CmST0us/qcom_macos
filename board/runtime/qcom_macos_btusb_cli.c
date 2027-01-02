// SPDX-License-Identifier: MIT
// Standalone entry point. The LaunchDaemon supplies its own qcom_macos_radio_note.
#include "qcom_macos_btusb.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>

static volatile sig_atomic_t interrupted;

static void stop(int sig)
{
    interrupted = sig;
}

void qcom_macos_radio_note(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
    fputc('\n', stderr);
}

static uint8_t *read_image(const char *path, size_t *length)
{
    FILE *file = fopen(path, "rb");
    if (!file) return NULL;
    struct stat st;
    uint8_t *image = NULL;
    if (!fstat(fileno(file), &st) && S_ISREG(st.st_mode) && st.st_size > 0 &&
        st.st_size <= QCOM_MACOS_BTUSB_MAX_FIRMWARE) {
        *length = (size_t)st.st_size;
        image = malloc(*length);
        if (image && fread(image, 1, *length, file) != *length) {
            free(image);
            image = NULL;
        }
    }
    fclose(file);
    return image;
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        qcom_macos_radio_note("[q8b-btusb] q8b-btusb <固件路径>");
        return 64;
    }
    size_t length = 0;
    uint8_t *fw = read_image(argv[1], &length);
    if (!fw) {
        qcom_macos_radio_note("[q8b-btusb] firmware_read_errors=1");
        return 1;
    }
    signal(SIGINT, stop);
    signal(SIGTERM, stop);
    signal(SIGHUP, stop);
    struct qcom_macos_btusb_result result;
    int rc = qcom_macos_btusb_run_cancelable(fw, length, &result, &interrupted);
    free(fw);
    return rc ? 1 : 0;
}
