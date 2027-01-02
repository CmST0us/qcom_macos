#ifndef QCOM_MACOS_BOOT_PAYLOAD_H
#define QCOM_MACOS_BOOT_PAYLOAD_H

#include <stddef.h>
#include <stdint.h>

/* Q8B Fastboot v1, little endian, followed by a single raw LZ4 block.
 * Keep the limit in sync with DarwinBoot's KERNEL_LIMIT. */
#define FB_KERNEL_LIMIT (256u * 1024u * 1024u)
#define FB_PAYLOAD_MAGIC 0x31424651u  /* QFB1 */
#define FB_BUNDLE_MAGIC  0x32424651u  /* QFB2 */
#define FB_DELTA_MAGIC   0x32444651u  /* QFD2 */
#define FB_MAPPED_MAGIC  0x33444651u  /* QFD3 */
#define FB_DELTA_BLOCK   (256u * 1024u)

/* QFB2 encodes kernel | ADT | DBRDISK1 | boot args | sizes in a single
 * checksummed LZ4 block. All lengths are little endian, excluding the footer.
 * QFD2 XORs the kernel with the installed Mach-O. Align the final 6 MiB by
 * end when both kernels fit it, and the preceding overlap by start.
 * QFD3 prefixes the LZ4 stream with a little-endian uint32 count and one
 * uint32 baseline offset per FB_DELTA_BLOCK of kernel, first offset zero.
 * packed_size includes this table. Size and CRC32 cover restored QFB2. */
struct fb_bundle_sizes {
    uint32_t kernel, adt, seed, args;
};
_Static_assert(sizeof(struct fb_bundle_sizes) == 16, "QFB2 size table");

/* Optional extension following the args, before the existing size table:
 * trustcache | addon | fb_bundle_runtime. Neither file persists on the ESP. */
struct fb_bundle_runtime {
    uint32_t trust, addon;
};
_Static_assert(sizeof(struct fb_bundle_runtime) == 8, "QFB2 runtime lengths");

struct fb_payload {
    uint32_t magic;
    uint32_t kernel_size;
    uint32_t packed_size;
    uint32_t kernel_crc32;
    uint32_t request_id;
    uint8_t packed[];
};
_Static_assert(sizeof(struct fb_payload) == 20, "FBBOOT.LZ4 header size");

static inline int fb_payload_valid(const struct fb_payload *p, size_t size) {
    return p && size > sizeof(*p) &&
           (p->magic == FB_PAYLOAD_MAGIC || p->magic == FB_BUNDLE_MAGIC ||
            p->magic == FB_DELTA_MAGIC || p->magic == FB_MAPPED_MAGIC) &&
           p->kernel_size && p->kernel_size <= FB_KERNEL_LIMIT &&
           p->packed_size == size - sizeof(*p) && p->packed_size <= FB_KERNEL_LIMIT;
}

#endif
