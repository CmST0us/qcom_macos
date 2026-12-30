/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Polled UFSHCI 3.0 raw-sector early-boot logger for Radxa Dragon Q8B (SC8280XP).
 * Writes strictly within free unpartitioned LUN 0 sectors LBA 16..255 (960 KiB):
 *   LBA 16       : ASCII status header ("Q8BLOG01\n...")
 *   LBA 17..255  : linear ASCII console log stream (956 KiB)
 * Leaves apps_smmu@0x15000000 untouched (Qualcomm UEFI leaves SID 0xe0 -> CB[0]
 * in 64-bit bypass mode with 36-bit IAS/OAS/UBS, verified in UFS_PROBE.LOG).
 */
#include <stddef.h>
#include <stdint.h>

extern uintptr_t ml_io_map(uintptr_t phys_addr, size_t size);
extern uintptr_t ml_static_vtop(uintptr_t vaddr);
extern int PE_parse_boot_argn(const char *arg, void *out, int size);
#ifdef Q8B_BOOT_BENCH
extern void q8b_nvme_early_message(const char *message);
#else
static inline void q8b_nvme_early_message(const char *message) { (void)message; }
#endif
static int q8b_nvme_boot;

#define Q8B_UFSHC_PA      0x01d84000ULL
#define Q8B_UFSHC_SIZE    0x3000U
#define Q8B_K_RSP_OFF     128U
#define Q8B_K_PRDT_OFF    640U
#define Q8B_LBA_HDR       16U
#define Q8B_LBA_LOG_START 17U
#define Q8B_LBA_LOG_END   255U

static uint8_t q8b_utrl[1024]   __attribute__((aligned(1024)));
static uint8_t q8b_ucd[1024]    __attribute__((aligned(128)));
static uint8_t q8b_sec_buf[4096] __attribute__((aligned(4096)));
static uint8_t q8b_hdr_buf[4096] __attribute__((aligned(4096)));

static uintptr_t q8b_hc = 0;
static uint64_t  q8b_utrl_pa = 0;
static uint64_t  q8b_ucd_pa = 0;
static uint64_t  q8b_sec_pa = 0;
static uint64_t  q8b_hdr_pa = 0;

static volatile int      q8b_ready = 0;
static volatile uint32_t q8b_lock = 0;
static uint32_t q8b_ver = 0;
static uint32_t q8b_hcs = 0;
static uint32_t q8b_writes = 0;
static uint32_t q8b_err_count = 0;
static uint32_t q8b_last_ocs = 0;
static uint32_t q8b_last_is = 0;
static uint32_t q8b_last_scsi = 0;
static uint32_t q8b_cur_lba = Q8B_LBA_LOG_START;
static uint32_t q8b_sec_pos = 0;
static uint32_t q8b_dirty_bytes = 0;
static uint64_t q8b_total_bytes = 0;

static inline uint32_t rd32(uintptr_t base, uint32_t off) {
    uint32_t v;
    __asm__ volatile("ldr %w0, [%1]\n\tdsb ld" : "=r"(v) : "r"(base + off) : "memory");
    return v;
}

static inline void wr32(uintptr_t base, uint32_t off, uint32_t v) {
    __asm__ volatile("dsb st\n\tstr %w0, [%1]\n\tdsb sy" :: "r"(v), "r"(base + off) : "memory");
}

static inline uint64_t q8b_cntvct(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
}

static inline uint64_t q8b_cntfrq(void) {
    uint64_t f;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return f ? f : 19200000ULL;
}

static inline uint64_t q8b_dcache_line_size(void) {
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    return 4ULL << ((ctr >> 16) & 0xfULL);
}

static void q8b_dcache_civac(const void *p, size_t len) {
    if (!len) return;
    uint64_t line = q8b_dcache_line_size();
    uint64_t start = ((uint64_t)(uintptr_t)p) & ~(line - 1ULL);
    uint64_t end = (uint64_t)(uintptr_t)p + len;
    __asm__ volatile("dsb sy" ::: "memory");
    for (uint64_t a = start; a < end; a += line) {
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static void q8b_zero(void *dst, size_t n) {
    volatile uint8_t *d = (volatile uint8_t *)dst;
    for (size_t i = 0; i < n; i++) {
        d[i] = 0;
        __asm__ volatile("" ::: "memory");
    }
}

static inline uint64_t q8b_lock_irqsave(void) {
    uint64_t daif;
    __asm__ volatile("mrs %0, daif\n\tmsr daifset, #2" : "=r"(daif) :: "memory");
    uint64_t t0 = q8b_cntvct();
    uint64_t limit = q8b_cntfrq() / 20ULL; /* 50 ms deadlock breaker for panic path */
    while (__atomic_exchange_n(&q8b_lock, 1U, __ATOMIC_ACQUIRE) != 0U) {
        if ((q8b_cntvct() - t0) > limit) {
            break;
        }
        __asm__ volatile("yield" ::: "memory");
    }
    return daif;
}

static inline void q8b_unlock_irqrestore(uint64_t daif) {
    __atomic_store_n(&q8b_lock, 0U, __ATOMIC_RELEASE);
    __asm__ volatile("msr daif, %0" :: "r"(daif) : "memory");
}

static void hb_ch(char *buf, size_t cap, size_t *pos, char c) {
    if (*pos + 1 < cap) buf[(*pos)++] = c;
}

static void hb_str(char *buf, size_t cap, size_t *pos, const char *s) {
    if (!s) return;
    while (*s) hb_ch(buf, cap, pos, *s++);
}

static void hb_hex(char *buf, size_t cap, size_t *pos, uint64_t v, int digits) {
    static const char hex[] = "0123456789abcdef";
    hb_str(buf, cap, pos, "0x");
    for (int i = digits - 1; i >= 0; i--) {
        hb_ch(buf, cap, pos, hex[(v >> (i * 4)) & 0xfU]);
    }
}

static void hb_dec(char *buf, size_t cap, size_t *pos, uint64_t v) {
    char tmp[24];
    int n = 0;
    if (v == 0) { hb_ch(buf, cap, pos, '0'); return; }
    while (v > 0 && n < 24) { tmp[n++] = (char)('0' + (v % 10ULL)); v /= 10ULL; }
    while (n > 0) hb_ch(buf, cap, pos, tmp[--n]);
}

static int q8b_ufs_submit_slot0(uint32_t direction, uint32_t data_bytes,
                                uint64_t data_pa, const void *data_va) {
    q8b_zero(q8b_utrl, 32);
    volatile uint32_t *words = (volatile uint32_t *)q8b_utrl;
    words[0] = 0x10000000U | (direction << 25); /* CT=1 UFS Storage, DD=direction, I=0 polled */
    words[2] = 0x0fU;                           /* OCS = Invalid */
    words[4] = (uint32_t)q8b_ucd_pa;
    words[5] = (uint32_t)(q8b_ucd_pa >> 32);
    words[6] = (512U >> 2) | ((Q8B_K_RSP_OFF >> 2) << 16);
    words[7] = (data_bytes ? 1U : 0U) | ((Q8B_K_PRDT_OFF >> 2) << 16);

    if (data_bytes) {
        volatile uint32_t *prdt = (volatile uint32_t *)(q8b_ucd + Q8B_K_PRDT_OFF);
        prdt[0] = (uint32_t)data_pa;
        prdt[1] = (uint32_t)(data_pa >> 32);
        prdt[2] = 0;
        prdt[3] = data_bytes - 1U;
    }

    q8b_dcache_civac(q8b_utrl, 64);
    q8b_dcache_civac(q8b_ucd, Q8B_K_PRDT_OFF + 16U);
    if (data_bytes && data_va) {
        q8b_dcache_civac(data_va, data_bytes);
    }

    wr32(q8b_hc, 0x20U, 1U); /* Clear IS.UTRCS */
    wr32(q8b_hc, 0x58U, 1U); /* Ring UTRLDBR slot 0 */

    uint64_t t0 = q8b_cntvct();
    uint64_t timeout = q8b_cntfrq() / 2ULL; /* 500 ms */
    while ((rd32(q8b_hc, 0x58U) & 1U) != 0U) {
        if ((q8b_cntvct() - t0) > timeout) {
            q8b_last_is = rd32(q8b_hc, 0x20U);
            q8b_last_ocs = 0xffU;
            q8b_err_count++;
            return -1;
        }
    }

    q8b_dcache_civac(q8b_utrl, 64);
    q8b_dcache_civac(q8b_ucd, Q8B_K_PRDT_OFF);

    uint32_t ocs = words[2] & 0xffU;
    q8b_last_ocs = ocs;
    q8b_last_is = rd32(q8b_hc, 0x20U);
    if (ocs != 0U) {
        q8b_err_count++;
        return -2;
    }
    return 0;
}

static int q8b_ufs_nop(void) {
    q8b_zero(q8b_ucd, Q8B_K_PRDT_OFF + 16U);
    q8b_ucd[0] = 0x00U; /* NOP OUT */
    q8b_ucd[3] = 0x01U; /* task tag 1 */
    if (q8b_ufs_submit_slot0(0U, 0U, 0ULL, NULL) != 0) {
        return -1;
    }
    const volatile uint8_t *rsp = q8b_ucd + Q8B_K_RSP_OFF;
    if (rsp[0] != 0x20U || rsp[6] != 0U || rsp[7] != 0U) {
        q8b_err_count++;
        return -2;
    }
    return 0;
}

static int q8b_ufs_write_lba(uint32_t lba, const void *buf4k, uint64_t buf_pa) {
    /* HARD GUARD: strictly confine writes to free unpartitioned sectors LBA 16..255. */
    if (!q8b_ready || lba < Q8B_LBA_HDR || lba > Q8B_LBA_LOG_END) {
        return -1;
    }
    q8b_zero(q8b_ucd, Q8B_K_PRDT_OFF + 16U);
    q8b_ucd[0]  = 0x01U; /* COMMAND UPIU */
    q8b_ucd[1]  = 0x20U; /* W: host -> device */
    q8b_ucd[2]  = 0x00U; /* LUN 0 */
    q8b_ucd[3]  = 0x01U; /* tag 1 */
    q8b_ucd[12] = 0x00U; /* expected data transfer length = 4096 (big-endian) */
    q8b_ucd[13] = 0x00U;
    q8b_ucd[14] = 0x10U;
    q8b_ucd[15] = 0x00U;

    /* SCSI WRITE(10) with FUA=1 */
    q8b_ucd[16] = 0x2aU;
    q8b_ucd[17] = 0x08U;
    q8b_ucd[18] = (uint8_t)(lba >> 24);
    q8b_ucd[19] = (uint8_t)(lba >> 16);
    q8b_ucd[20] = (uint8_t)(lba >> 8);
    q8b_ucd[21] = (uint8_t)(lba);
    q8b_ucd[22] = 0x00U;
    q8b_ucd[23] = 0x00U;
    q8b_ucd[24] = 0x01U;
    q8b_ucd[25] = 0x00U;

    if (q8b_ufs_submit_slot0(1U, 4096U, buf_pa, buf4k) != 0) {
        return -2;
    }
    const volatile uint8_t *rsp = q8b_ucd + Q8B_K_RSP_OFF;
    uint32_t scsi = ((uint32_t)rsp[6] << 8) | rsp[7];
    q8b_last_scsi = scsi;
    if (rsp[0] != 0x21U || scsi != 0U) {
        q8b_err_count++;
        return -3;
    }
    q8b_writes++;
    return 0;
}

static void q8b_write_header(const char *stage) {
    if (!q8b_ready) return;
    q8b_zero(q8b_hdr_buf, 4096);
    char *b = (char *)q8b_hdr_buf;
    size_t p = 0, cap = 4096;
    hb_str(b, cap, &p, "Q8BLOG01\nver=");         hb_hex(b, cap, &p, q8b_ver, 8);
    hb_str(b, cap, &p, "\nhcs=");               hb_hex(b, cap, &p, q8b_hcs, 8);
    hb_str(b, cap, &p, "\nutrl_pa=");           hb_hex(b, cap, &p, q8b_utrl_pa, 16);
    hb_str(b, cap, &p, "\nucd_pa=");            hb_hex(b, cap, &p, q8b_ucd_pa, 16);
    hb_str(b, cap, &p, "\nsec_pa=");            hb_hex(b, cap, &p, q8b_sec_pa, 16);
    hb_str(b, cap, &p, "\nwrites=");            hb_dec(b, cap, &p, q8b_writes);
    hb_str(b, cap, &p, "\nerrs=");              hb_dec(b, cap, &p, q8b_err_count);
    hb_str(b, cap, &p, "\nlast_ocs=");          hb_hex(b, cap, &p, q8b_last_ocs, 2);
    hb_str(b, cap, &p, "\nlast_is=");           hb_hex(b, cap, &p, q8b_last_is, 8);
    hb_str(b, cap, &p, "\nlast_scsi=");         hb_hex(b, cap, &p, q8b_last_scsi, 4);
    hb_str(b, cap, &p, "\ncur_lba=");           hb_dec(b, cap, &p, q8b_cur_lba);
    hb_str(b, cap, &p, "\nsec_pos=");           hb_dec(b, cap, &p, q8b_sec_pos);
    hb_str(b, cap, &p, "\ntotal_bytes=");       hb_dec(b, cap, &p, q8b_total_bytes);
    hb_str(b, cap, &p, "\nstage=");             hb_str(b, cap, &p, stage ? stage : "?");
    hb_ch(b, cap, &p, '\n');
    (void)q8b_ufs_write_lba(Q8B_LBA_HDR, q8b_hdr_buf, q8b_hdr_pa);
}

static void q8b_putc_locked(char c) {
    if (!q8b_ready || c == '\r' || q8b_cur_lba > Q8B_LBA_LOG_END) return;
    q8b_sec_buf[q8b_sec_pos++] = (uint8_t)c;
    q8b_total_bytes++;
    q8b_dirty_bytes++;
    if (q8b_sec_pos == 4096U) {
        (void)q8b_ufs_write_lba(q8b_cur_lba, q8b_sec_buf, q8b_sec_pa);
        q8b_cur_lba++;
        q8b_sec_pos = 0;
        q8b_dirty_bytes = 0;
        q8b_zero(q8b_sec_buf, 4096);
        q8b_write_header("streaming");
    } else if (c == '\n' || q8b_dirty_bytes >= 256U) {
        (void)q8b_ufs_write_lba(q8b_cur_lba, q8b_sec_buf, q8b_sec_pa);
        q8b_dirty_bytes = 0;
    }
}

void q8b_ufs_log_early_init(void) {
    if (q8b_ready || q8b_nvme_boot) return;
    // The first serial hook runs before SourceStorage. A detached UFS host
    // can be clock-gated, and its early log must never follow an NVMe boot.
    uint64_t nvme = 0;
    if (PE_parse_boot_argn("q8b-nvme", &nvme, sizeof(nvme)) && nvme) {
        q8b_nvme_boot = 1;
        q8b_nvme_early_message("post arm_vm_init");
        return;
    }

    q8b_hc = ml_io_map((uintptr_t)Q8B_UFSHC_PA, Q8B_UFSHC_SIZE);
    if (!q8b_hc) return;

    q8b_ver = rd32(q8b_hc, 0x08U);
    uint32_t hce = rd32(q8b_hc, 0x34U);
    q8b_hcs = rd32(q8b_hc, 0x30U);

    /* Safety gate (also safely skips on QEMU virt where 0x01d84000 is not UFSHCI 3.0). */
    if (q8b_ver != 0x300U || (hce & 1U) == 0U || (q8b_hcs & 0x03U) != 0x03U) {
        return;
    }

    q8b_utrl_pa = (uint64_t)ml_static_vtop((uintptr_t)q8b_utrl);
    q8b_ucd_pa  = (uint64_t)ml_static_vtop((uintptr_t)q8b_ucd);
    q8b_sec_pa  = (uint64_t)ml_static_vtop((uintptr_t)q8b_sec_buf);
    q8b_hdr_pa  = (uint64_t)ml_static_vtop((uintptr_t)q8b_hdr_buf);

    const uint64_t limit36 = (1ULL << 36);
    if ((q8b_utrl_pa & 0x3ffULL) || (q8b_ucd_pa & 0x7fULL) ||
        (q8b_sec_pa & 0xfffULL) || (q8b_hdr_pa & 0xfffULL) ||
        q8b_utrl_pa == 0 || q8b_ucd_pa == 0 || q8b_sec_pa == 0 || q8b_hdr_pa == 0 ||
        q8b_utrl_pa >= limit36 || q8b_ucd_pa >= limit36 ||
        q8b_sec_pa >= limit36 || q8b_hdr_pa >= limit36) {
        return;
    }

    uint64_t freq = q8b_cntfrq();
    uint64_t wait200 = freq / 5ULL;
    uint64_t t0 = q8b_cntvct();
    while (rd32(q8b_hc, 0x58U) != 0U) {
        if ((q8b_cntvct() - t0) > wait200) return;
    }

    /* Stop UTRL before replacing UTRLBA/U. */
    wr32(q8b_hc, 0x60U, 0U);
    t0 = q8b_cntvct();
    while ((rd32(q8b_hc, 0x60U) & 1U) != 0U) {
        if ((q8b_cntvct() - t0) > wait200) return;
    }

    wr32(q8b_hc, 0x24U, 0U);                  /* Disable IRQs */
    wr32(q8b_hc, 0x20U, rd32(q8b_hc, 0x20U)); /* Clear pending IS */

    q8b_zero(q8b_utrl, sizeof(q8b_utrl));
    q8b_zero(q8b_ucd, sizeof(q8b_ucd));
    q8b_zero(q8b_sec_buf, sizeof(q8b_sec_buf));
    q8b_zero(q8b_hdr_buf, sizeof(q8b_hdr_buf));
    q8b_dcache_civac(q8b_utrl, sizeof(q8b_utrl));
    q8b_dcache_civac(q8b_ucd, sizeof(q8b_ucd));

    wr32(q8b_hc, 0x50U, (uint32_t)q8b_utrl_pa);
    wr32(q8b_hc, 0x54U, (uint32_t)(q8b_utrl_pa >> 32));
    wr32(q8b_hc, 0x60U, 1U); /* Start UTRL */
    t0 = q8b_cntvct();
    while ((rd32(q8b_hc, 0x60U) & 1U) == 0U) {
        if ((q8b_cntvct() - t0) > wait200) return;
    }

    q8b_ready = 1;
    if (q8b_ufs_nop() != 0) {
        q8b_ready = 0;
        return;
    }

    q8b_write_header("post arm_vm_init");
    const char *msg = "[Q8B] UFS polled logger initialized (post arm_vm_init)\n";
    while (*msg) q8b_putc_locked(*msg++);
    q8b_write_header("post arm_vm_init");
}

int q8b_ufs_log_serial_init(void) {
    if (!q8b_ready) {
        q8b_ufs_log_early_init();
    }
    // Keep XNU on the board serial callbacks even without a UFS log queue.
    return q8b_ready || q8b_nvme_boot;
}

void q8b_ufs_log_putc(char c) {
    if (!q8b_ready) return;
    uint64_t daif = q8b_lock_irqsave();
    q8b_putc_locked(c);
    q8b_unlock_irqrestore(daif);
}

void q8b_ufs_log_stage(const char *stage) {
    if (q8b_nvme_boot) q8b_nvme_early_message(stage);
    if (!q8b_ready || !stage) return;
    uint64_t daif = q8b_lock_irqsave();
    const char *pfx = "[Q8B STAGE] ";
    while (*pfx) q8b_putc_locked(*pfx++);
    for (const char *s = stage; *s; s++) q8b_putc_locked(*s);
    q8b_putc_locked('\n');
    if (q8b_sec_pos > 0 && q8b_cur_lba <= Q8B_LBA_LOG_END) {
        (void)q8b_ufs_write_lba(q8b_cur_lba, q8b_sec_buf, q8b_sec_pa);
        q8b_dirty_bytes = 0;
    }
    q8b_write_header(stage);
    q8b_unlock_irqrestore(daif);
}

struct q8b_msgbuf {
    int msg_magic;
    int msg_size;
    int msg_bufx;
    int msg_bufr;
    char *msg_bufc;
};
extern struct q8b_msgbuf *msgbufp;
static volatile int q8b_panic_dumped = 0;

int q8b_ufs_log_early_active(void) {
    return q8b_ready && !q8b_panic_dumped;
}

void q8b_ufs_log_panic_dump(const char *panic_text) {
    if (q8b_nvme_boot)
        q8b_nvme_early_message(panic_text && *panic_text ? panic_text : "early panic");
    if (!q8b_hc) return;
    if (__atomic_exchange_n(&q8b_panic_dumped, 1, __ATOMIC_ACQ_REL)) return;
    __asm__ volatile("msr daifset, #2" ::: "memory");
    if (!q8b_hc || !q8b_utrl_pa || !q8b_ucd_pa || !q8b_sec_pa || !q8b_hdr_pa) {
        return;
    }
    if (!q8b_ready) {
        uint64_t freq = q8b_cntfrq();
        uint64_t wait100 = freq / 10ULL;
        uint64_t wait200 = freq / 5ULL;
        wr32(q8b_hc, 0x24U, 0U);
        uint64_t t0 = q8b_cntvct();
        while (rd32(q8b_hc, 0x58U) != 0U) {
            if ((q8b_cntvct() - t0) > wait100) break;
        }
        wr32(q8b_hc, 0x60U, 0U);
        t0 = q8b_cntvct();
        while ((rd32(q8b_hc, 0x60U) & 1U) != 0U) {
            if ((q8b_cntvct() - t0) > wait200) return;
        }
        wr32(q8b_hc, 0x20U, rd32(q8b_hc, 0x20U));
        q8b_zero(q8b_utrl, sizeof(q8b_utrl));
        q8b_zero(q8b_ucd, sizeof(q8b_ucd));
        q8b_dcache_civac(q8b_utrl, sizeof(q8b_utrl));
        q8b_dcache_civac(q8b_ucd, sizeof(q8b_ucd));
        wr32(q8b_hc, 0x50U, (uint32_t)q8b_utrl_pa);
        wr32(q8b_hc, 0x54U, (uint32_t)(q8b_utrl_pa >> 32));
        wr32(q8b_hc, 0x60U, 1U);
        t0 = q8b_cntvct();
        while ((rd32(q8b_hc, 0x60U) & 1U) == 0U) {
            if ((q8b_cntvct() - t0) > wait200) return;
        }
        q8b_ready = 1;
        if (q8b_ufs_nop() != 0) {
            q8b_ready = 0;
            return;
        }
    }

    const char *hdr = "\n=== Q8B PANIC DUMP ===\n";
    for (const char *s = hdr; *s; s++) q8b_putc_locked(*s);
    if (panic_text && panic_text[0]) {
        for (size_t i = 0; i < 2048U && panic_text[i]; i++) {
            q8b_putc_locked(panic_text[i]);
        }
        q8b_putc_locked('\n');
    }
    const char *tail_hdr = "--- MSGBUF TAIL ---\n";
    for (const char *s = tail_hdr; *s; s++) q8b_putc_locked(*s);
    if (msgbufp && msgbufp->msg_bufc && msgbufp->msg_size > 0 && msgbufp->msg_size <= (4 * 1024 * 1024)) {
        int size = msgbufp->msg_size;
        int x = msgbufp->msg_bufx;
        if (x < 0 || x >= size) x = 0;
        int start = size > 65536 ? size - 65536 : 0;
        for (int i = start; i < size; ++i) {
            char c = msgbufp->msg_bufc[(x + i) % size];
            if (c) q8b_putc_locked(c);
        }
        q8b_putc_locked('\n');
    }
    if (q8b_sec_pos > 0 && q8b_cur_lba <= Q8B_LBA_LOG_END) {
        (void)q8b_ufs_write_lba(q8b_cur_lba, q8b_sec_buf, q8b_sec_pa);
        q8b_dirty_bytes = 0;
    }
    q8b_write_header("panic dump");
}

void q8b_ufs_log_flush(void) {
    if (!q8b_ready) {
        q8b_ufs_log_panic_dump(NULL);
        return;
    }
    uint64_t daif = q8b_lock_irqsave();
    if (q8b_sec_pos > 0 && q8b_cur_lba <= Q8B_LBA_LOG_END) {
        (void)q8b_ufs_write_lba(q8b_cur_lba, q8b_sec_buf, q8b_sec_pa);
        q8b_dirty_bytes = 0;
    }
    q8b_write_header("flush/panic");
    q8b_unlock_irqrestore(daif);
}

void q8b_ufs_log_handoff(void) {
    if (!q8b_ready) return;
    uint64_t daif = q8b_lock_irqsave();
    if (q8b_ready) {
        const char *msg = "[Q8B] handing off UFSHC 0x01d84000 to NativeUfs\n";
        while (*msg) q8b_putc_locked(*msg++);
        if (q8b_sec_pos > 0 && q8b_cur_lba <= Q8B_LBA_LOG_END) {
            (void)q8b_ufs_write_lba(q8b_cur_lba, q8b_sec_buf, q8b_sec_pa);
            q8b_dirty_bytes = 0;
        }
        q8b_write_header("handed off to NativeUfs");
        q8b_ready = 0;
    }
    q8b_unlock_irqrestore(daif);
}
