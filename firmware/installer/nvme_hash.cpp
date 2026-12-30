#include "NativeAdrenoSha256.h"

extern "C" void nvme_digest(const void *source, size_t bytes, uint8_t digest[32]) {
    NativeAdrenoSha256::hash(static_cast<const uint8_t *>(source), bytes, digest);
}
