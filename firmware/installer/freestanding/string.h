#pragma once
#include <stddef.h>

/* The pinned SHA-256 implementation only needs these two EFI runtime functions. */
extern "C" void *memcpy(void *, const void *, size_t);
extern "C" void *memset(void *, int, size_t);
