#ifndef Q8B_BOOT_PAYLOAD_H
#define Q8B_BOOT_PAYLOAD_H

#include <stddef.h>
#include <stdint.h>

/* Q8B Fastboot v1, little endian, followed by a single raw LZ4 block.
 * Keep the limit in sync with DarwinBoot's KERNEL_LIMIT. */
#define FB_KERNEL_LIMIT (256u * 1024u * 1024u)
#define FB_PAYLOAD_MAGIC 0x31424651u  /* QFB1 */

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
    return p && size > sizeof(*p) && p->magic == FB_PAYLOAD_MAGIC &&
           p->kernel_size && p->kernel_size <= FB_KERNEL_LIMIT &&
           p->packed_size == size - sizeof(*p) && p->packed_size <= FB_KERNEL_LIMIT;
}

#endif
