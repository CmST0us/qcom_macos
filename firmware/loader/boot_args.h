#ifndef QCOM_MACOS_BOOT_ARGS_H
#define QCOM_MACOS_BOOT_ARGS_H

#include "../probe/uefi.h"

/* Leave room in DarwinBoot's command line for the per-boot EFI suffix. */
enum { STATIC_ARGS_LIMIT = 990, BOOT_ARGS_CAP = 1024 };

/* BOOT_ARGS.TXT and QFB2 both carry unterminated bytes. Select the Data
 * source from exactly the command line that the loader will receive. */
static inline UINTN copy_boot_args(CHAR16 *args, const UINT8 *src, UINTN length, const CHAR16 *fallback) {
    if (length > STATIC_ARGS_LIMIT) length = STATIC_ARGS_LIMIT;
    while (length && (src[length - 1] == '\r' || src[length - 1] == '\n' ||
                      src[length - 1] == ' ' || src[length - 1] == '\t' || !src[length - 1])) {
        length--;
    }
    if (!length) {
        UINTN i = 0;
        while (i < STATIC_ARGS_LIMIT && fallback[i]) {
            args[i] = fallback[i];
            i++;
        }
        args[i] = 0;
        return 0;
    }
    for (UINTN i = 0; i < length; i++)
        args[i] = (src[i] >= 0x20 && src[i] <= 0x7e) ? src[i] : ' ';
    args[length] = 0;
    return length;
}

static inline int arg_equals(const CHAR16 *start, const CHAR16 *end, const char *value) {
    while (start < end && *value && *start == (UINT8)*value) {
        start++;
        value++;
    }
    return start == end && !*value;
}

static inline int native_apfs(const CHAR16 *args) {
    while (*args) {
        while (*args == ' ') args++;
        const CHAR16 *start = args;
        while (*args && *args != ' ') args++;
        if (arg_equals(start, args, "q8b-apfs=1")) return 1;
    }
    return 0;
}

#endif
