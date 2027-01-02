#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct qcom_macos_emu_io {
    uint64_t *qregs;
    uint32_t  fpcr;
    uint32_t  cpsr;
    uint32_t  write_gpr;
    uint32_t  gpr_rd;
    uint64_t  gpr_val;
    uint32_t  write_cpsr;
};

extern int qcom_macos_isa_emu_step(uint32_t instr, struct qcom_macos_emu_io *io);

static uint64_t rng_state = 0x9e3779b97f4a7c15ULL;
static uint64_t rng64(void) {
    uint64_t x = rng_state;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    rng_state = x;
    return x;
}

static int failures = 0;

static void check_q(const char *name, const uint64_t hw[2], const uint64_t emu[2], int handled) {
    if (!handled || hw[0] != emu[0] || hw[1] != emu[1]) {
        fprintf(stderr, "FAIL %s: handled=%d hw=(%016llx,%016llx) emu=(%016llx,%016llx)\n",
                name, handled,
                (unsigned long long)hw[0], (unsigned long long)hw[1],
                (unsigned long long)emu[0], (unsigned long long)emu[1]);
        failures++;
    }
}

static void init_q(uint64_t q[32][2]) {
    for (int i = 0; i < 32; i++) { q[i][0] = rng64(); q[i][1] = rng64(); }
}

static void test_sha3_sha512(void) {
    uint64_t q[32][2], hw[2];
    struct qcom_macos_emu_io io = { &q[0][0], 0, 0, 0, 0, 0, 0 };

    /* Exact Q8B panic instruction: eor3.16b v23, v6, v1, v18 (0xce0148d7) */
    for (int t = 0; t < 16; t++) {
        init_q(q);
        __asm__ volatile(
            "ldr q6, [%1]\n\tldr q1, [%2]\n\tldr q18, [%3]\n\t"
            ".inst 0xce0148d7\n\t"
            "str q23, [%0]"
            :: "r"(hw), "r"(q[6]), "r"(q[1]), "r"(q[18]) : "v1", "v6", "v18", "v23", "memory");
        int h = qcom_macos_isa_emu_step(0xce0148d7U, &io);
        check_q("eor3(0xce0148d7)", hw, q[23], h);
    }

    /* bcax.16b v0, v1, v2, v3 -> 0xce220c20 */
    for (int t = 0; t < 16; t++) {
        init_q(q);
        __asm__ volatile(
            "ldr q1, [%1]\n\tldr q2, [%2]\n\tldr q3, [%3]\n\t"
            ".inst 0xce220c20\n\t"
            "str q0, [%0]"
            :: "r"(hw), "r"(q[1]), "r"(q[2]), "r"(q[3]) : "v0", "v1", "v2", "v3", "memory");
        check_q("bcax", hw, q[0], qcom_macos_isa_emu_step(0xce220c20U, &io));
    }

    /* rax1.2d v0, v1, v2 -> 0xce628c20 */
    for (int t = 0; t < 16; t++) {
        init_q(q);
        __asm__ volatile(
            "ldr q1, [%1]\n\tldr q2, [%2]\n\t"
            ".inst 0xce628c20\n\t"
            "str q0, [%0]"
            :: "r"(hw), "r"(q[1]), "r"(q[2]) : "v0", "v1", "v2", "memory");
        check_q("rax1", hw, q[0], qcom_macos_isa_emu_step(0xce628c20U, &io));
    }

    /* xar.2d v0, v1, v2, #imm6 for imm6 in {0, 1, 17, 63} */
    const unsigned imms[] = {0, 1, 17, 63};
    for (size_t i = 0; i < 4; i++) {
        uint32_t insn = 0xce820020U | (imms[i] << 10);
        for (int t = 0; t < 8; t++) {
            init_q(q);
            if (imms[i] == 0)
                __asm__ volatile("ldr q1,[%1]\n\tldr q2,[%2]\n\t.inst 0xce820020\n\tstr q0,[%0]" :: "r"(hw),"r"(q[1]),"r"(q[2]) : "v0","v1","v2","memory");
            else if (imms[i] == 1)
                __asm__ volatile("ldr q1,[%1]\n\tldr q2,[%2]\n\t.inst 0xce820420\n\tstr q0,[%0]" :: "r"(hw),"r"(q[1]),"r"(q[2]) : "v0","v1","v2","memory");
            else if (imms[i] == 17)
                __asm__ volatile("ldr q1,[%1]\n\tldr q2,[%2]\n\t.inst 0xce824420\n\tstr q0,[%0]" :: "r"(hw),"r"(q[1]),"r"(q[2]) : "v0","v1","v2","memory");
            else
                __asm__ volatile("ldr q1,[%1]\n\tldr q2,[%2]\n\t.inst 0xce82fc20\n\tstr q0,[%0]" :: "r"(hw),"r"(q[1]),"r"(q[2]) : "v0","v1","v2","memory");
            check_q("xar", hw, q[0], qcom_macos_isa_emu_step(insn, &io));
        }
    }

    /* sha512h q0, q1, v2.2d (0xce628020) and overlapping rd==rn (0xce628000) */
    for (int t = 0; t < 16; t++) {
        init_q(q);
        __asm__ volatile("ldr q0,[%1]\n\tldr q1,[%2]\n\tldr q2,[%3]\n\t.inst 0xce628020\n\tstr q0,[%0]"
                         :: "r"(hw),"r"(q[0]),"r"(q[1]),"r"(q[2]) : "v0","v1","v2","memory");
        check_q("sha512h", hw, q[0], qcom_macos_isa_emu_step(0xce628020U, &io));

        init_q(q);
        __asm__ volatile("ldr q0,[%1]\n\tldr q2,[%2]\n\t.inst 0xce628000\n\tstr q0,[%0]"
                         :: "r"(hw),"r"(q[0]),"r"(q[2]) : "v0","v2","memory");
        check_q("sha512h(rd==rn)", hw, q[0], qcom_macos_isa_emu_step(0xce628000U, &io));
    }

    /* sha512h2 q0, q1, v2.2d (0xce628420) */
    for (int t = 0; t < 16; t++) {
        init_q(q);
        __asm__ volatile("ldr q0,[%1]\n\tldr q1,[%2]\n\tldr q2,[%3]\n\t.inst 0xce628420\n\tstr q0,[%0]"
                         :: "r"(hw),"r"(q[0]),"r"(q[1]),"r"(q[2]) : "v0","v1","v2","memory");
        check_q("sha512h2", hw, q[0], qcom_macos_isa_emu_step(0xce628420U, &io));
    }

    /* sha512su0 v0.2d, v1.2d (0xcec08020) and rd==rn (0xcec08000) */
    for (int t = 0; t < 16; t++) {
        init_q(q);
        __asm__ volatile("ldr q0,[%1]\n\tldr q1,[%2]\n\t.inst 0xcec08020\n\tstr q0,[%0]"
                         :: "r"(hw),"r"(q[0]),"r"(q[1]) : "v0","v1","memory");
        check_q("sha512su0", hw, q[0], qcom_macos_isa_emu_step(0xcec08020U, &io));

        init_q(q);
        __asm__ volatile("ldr q0,[%1]\n\t.inst 0xcec08000\n\tstr q0,[%0]"
                         :: "r"(hw),"r"(q[0]) : "v0","memory");
        check_q("sha512su0(rd==rn)", hw, q[0], qcom_macos_isa_emu_step(0xcec08000U, &io));
    }

    /* sha512su1 v0.2d, v1.2d, v2.2d (0xce628820) */
    for (int t = 0; t < 16; t++) {
        init_q(q);
        __asm__ volatile("ldr q0,[%1]\n\tldr q1,[%2]\n\tldr q2,[%3]\n\t.inst 0xce628820\n\tstr q0,[%0]"
                         :: "r"(hw),"r"(q[0]),"r"(q[1]),"r"(q[2]) : "v0","v1","v2","memory");
        check_q("sha512su1", hw, q[0], qcom_macos_isa_emu_step(0xce628820U, &io));
    }
}

static void test_flagm2(void) {
    uint64_t q[32][2];
    memset(q, 0, sizeof(q));
    for (uint32_t nzcv = 0; nzcv < 16; nzcv++) {
        uint64_t in = (uint64_t)nzcv << 28;
        uint64_t hw_ax = 0, hw_xa = 0;
        __asm__ volatile("msr nzcv, %1\n\t.inst 0xd500405f\n\tmrs %0, nzcv" : "=r"(hw_ax) : "r"(in) : "cc");
        __asm__ volatile("msr nzcv, %1\n\t.inst 0xd500403f\n\tmrs %0, nzcv" : "=r"(hw_xa) : "r"(in) : "cc");

        struct qcom_macos_emu_io io1 = { &q[0][0], 0, (uint32_t)in | 0x3c0U, 0, 0, 0, 0 };
        int h1 = qcom_macos_isa_emu_step(0xd500405fU, &io1);
        if (!h1 || !io1.write_cpsr || (io1.cpsr & 0xf0000000U) != (uint32_t)hw_ax || (io1.cpsr & 0x0fffffffU) != 0x3c0U) {
            fprintf(stderr, "FAIL axflag nzcv=%x hw=%llx emu=%x\n", nzcv, (unsigned long long)hw_ax, io1.cpsr);
            failures++;
        }
        struct qcom_macos_emu_io io2 = { &q[0][0], 0, (uint32_t)in | 0x3c0U, 0, 0, 0, 0 };
        int h2 = qcom_macos_isa_emu_step(0xd500403fU, &io2);
        if (!h2 || !io2.write_cpsr || (io2.cpsr & 0xf0000000U) != (uint32_t)hw_xa || (io2.cpsr & 0x0fffffffU) != 0x3c0U) {
            fprintf(stderr, "FAIL xaflag nzcv=%x hw=%llx emu=%x\n", nzcv, (unsigned long long)hw_xa, io2.cpsr);
            failures++;
        }
    }
}

static void test_fjcvtzs(void) {
    static const uint64_t cases[] = {
        0x0000000000000000ULL, 0x8000000000000000ULL, /* +0, -0 */
        0x7ff8000000000001ULL, 0xfff8000000000001ULL, /* NaN */
        0x7ff0000000000000ULL, 0xfff0000000000000ULL, /* +Inf, -Inf */
        0x0000000000000001ULL, 0x8000000000000001ULL, /* subnormals */
        0x3fe0000000000000ULL, 0xbfe0000000000000ULL, /* +0.5, -0.5 */
        0x4045000000000000ULL, 0xc045000000000000ULL, /* +42, -42 */
        0x41dfffffffc00000ULL, 0x41e0000000000000ULL, /* 2^31-1, 2^31 */
        0xc1e0000000000000ULL, 0xc1e0000000400000ULL, /* -2^31, -2^31-1 */
        0x41f0000000ff999aULL, 0xc1f0000000ff999aULL, /* +- (2^32 + 7.9) */
        0x4330000000000001ULL, 0x4340000000000000ULL, /* 2^52+1, 2^53 */
        0x43e0000000000000ULL, 0x4530000000000000ULL, /* 2^63, 2^84 */
        0x452fffffffffffffULL, 0xc52fffffffffffffULL, /* just below +-2^84 */
    };
    uint64_t q[32][2];
    memset(q, 0, sizeof(q));
    for (size_t i = 0; i < sizeof(cases)/sizeof(cases[0]) + 64; i++) {
        uint64_t bits = (i < sizeof(cases)/sizeof(cases[0])) ? cases[i] : rng64();
        uint64_t hw_w = 0, hw_nzcv = 0;
        __asm__ volatile(
            "fmov d1, %2\n\t"
            ".inst 0x1e7e0020\n\t" /* fjcvtzs w0, d1 */
            "mov %0, x0\n\t"
            "mrs %1, nzcv"
            : "=&r"(hw_w), "=&r"(hw_nzcv) : "r"(bits) : "x0", "d1", "cc");
        q[1][0] = bits;
        struct qcom_macos_emu_io io = { &q[0][0], 0, 0xf0000000U, 0, 0, 0, 0 };
        int h = qcom_macos_isa_emu_step(0x1e7e0020U, &io);
        if (!h || !io.write_gpr || io.gpr_rd != 0 || io.gpr_val != hw_w || (io.cpsr & 0xf0000000U) != (uint32_t)hw_nzcv) {
            fprintf(stderr, "FAIL fjcvtzs bits=%016llx hw=(%llx,%llx) emu=(%llx,%x)\n",
                    (unsigned long long)bits, (unsigned long long)hw_w, (unsigned long long)hw_nzcv,
                    (unsigned long long)io.gpr_val, io.cpsr & 0xf0000000U);
            failures++;
        }
    }
}

static void test_frint(void) {
    static const uint64_t dcases[] = {
        0x0000000000000000ULL, 0x8000000000000000ULL,
        0x7ff8000000000001ULL, 0x7ff0000000000000ULL, 0xfff0000000000000ULL,
        0x0000000000000001ULL, 0x8000000000000001ULL,
        0x3fe0000000000000ULL, 0xbfe0000000000000ULL,
        0x3ff8000000000000ULL, 0xbff8000000000000ULL,
        0x4004000000000000ULL, 0xc004000000000000ULL,
        0x41dfffffffc00000ULL, 0x41dfffffffe00000ULL, 0x41e0000000000000ULL,
        0xc1e0000000000000ULL, 0xc1e0000000200000ULL, 0xc1e0000000400000ULL,
        0x43dfffffffffffffULL, 0x43e0000000000000ULL, 0xc3e0000000000000ULL, 0xc3e0000000000001ULL,
    };
    static const uint32_t fcases[] = {
        0x00000000U, 0x80000000U, 0x7fc00001U, 0x7f800000U, 0xff800000U,
        0x00000001U, 0x80000001U, 0x3f000000U, 0xbf000000U, 0x3fc00000U, 0xbfc00000U,
        0x40200000U, 0xc0200000U, 0x4effffffU, 0x4f000000U, 0xcf000000U, 0xcf000001U,
        0x5effffffU, 0x5f000000U, 0xdf000000U, 0xdf000001U,
    };
    uint64_t q[32][2], hw[2];
    uint64_t orig_fpcr;
    __asm__ volatile("mrs %0, fpcr" : "=r"(orig_fpcr));

    for (unsigned rmode = 0; rmode < 4; rmode++) {
        uint64_t fpcr = (orig_fpcr & ~(3ULL << 22)) | ((uint64_t)rmode << 22);
        __asm__ volatile("msr fpcr, %0" :: "r"(fpcr));

        /* Scalar D: frint32z/x, frint64z/x */
        const uint32_t d_insns[4] = {0x1e684020U, 0x1e68c020U, 0x1e694020U, 0x1e69c020U};
        for (size_t k = 0; k < 4; k++) {
            for (size_t i = 0; i < sizeof(dcases)/sizeof(dcases[0]); i++) {
                memset(q, 0xaa, sizeof(q));
                q[1][0] = dcases[i];
                if (k==0) __asm__ volatile("ldr q1,[%1]\n\t.inst 0x1e684020\n\tstr q0,[%0]" :: "r"(hw),"r"(q[1]) : "v0","v1","memory");
                else if (k==1) __asm__ volatile("ldr q1,[%1]\n\t.inst 0x1e68c020\n\tstr q0,[%0]" :: "r"(hw),"r"(q[1]) : "v0","v1","memory");
                else if (k==2) __asm__ volatile("ldr q1,[%1]\n\t.inst 0x1e694020\n\tstr q0,[%0]" :: "r"(hw),"r"(q[1]) : "v0","v1","memory");
                else __asm__ volatile("ldr q1,[%1]\n\t.inst 0x1e69c020\n\tstr q0,[%0]" :: "r"(hw),"r"(q[1]) : "v0","v1","memory");
                struct qcom_macos_emu_io io = { &q[0][0], (uint32_t)fpcr, 0, 0, 0, 0, 0 };
                check_q("frint_scalar_d", hw, q[0], qcom_macos_isa_emu_step(d_insns[k], &io));
            }
        }

        /* Scalar S: frint32z/x, frint64z/x */
        const uint32_t s_insns[4] = {0x1e284020U, 0x1e28c020U, 0x1e294020U, 0x1e29c020U};
        for (size_t k = 0; k < 4; k++) {
            for (size_t i = 0; i < sizeof(fcases)/sizeof(fcases[0]); i++) {
                memset(q, 0xaa, sizeof(q));
                q[1][0] = fcases[i];
                if (k==0) __asm__ volatile("ldr q1,[%1]\n\t.inst 0x1e284020\n\tstr q0,[%0]" :: "r"(hw),"r"(q[1]) : "v0","v1","memory");
                else if (k==1) __asm__ volatile("ldr q1,[%1]\n\t.inst 0x1e28c020\n\tstr q0,[%0]" :: "r"(hw),"r"(q[1]) : "v0","v1","memory");
                else if (k==2) __asm__ volatile("ldr q1,[%1]\n\t.inst 0x1e294020\n\tstr q0,[%0]" :: "r"(hw),"r"(q[1]) : "v0","v1","memory");
                else __asm__ volatile("ldr q1,[%1]\n\t.inst 0x1e29c020\n\tstr q0,[%0]" :: "r"(hw),"r"(q[1]) : "v0","v1","memory");
                struct qcom_macos_emu_io io = { &q[0][0], (uint32_t)fpcr, 0, 0, 0, 0, 0 };
                check_q("frint_scalar_s", hw, q[0], qcom_macos_isa_emu_step(s_insns[k], &io));
            }
        }

        /* Vector 2S, 4S, 2D */
        const uint32_t v2s[4] = {0x0e21e820U, 0x2e21e820U, 0x0e21f820U, 0x2e21f820U};
        const uint32_t v4s[4] = {0x4e21e820U, 0x6e21e820U, 0x4e21f820U, 0x6e21f820U};
        const uint32_t v2d[4] = {0x4e61e820U, 0x6e61e820U, 0x4e61f820U, 0x6e61f820U};
        for (size_t k = 0; k < 4; k++) {
            memset(q, 0x55, sizeof(q));
            q[1][0] = (uint64_t)fcases[k] | ((uint64_t)fcases[k + 7] << 32);
            q[1][1] = (uint64_t)fcases[k + 11] | ((uint64_t)fcases[k + 15] << 32);
            if (k==0) __asm__ volatile("ldr q1,[%1]\n\t.inst 0x0e21e820\n\tstr q0,[%0]" :: "r"(hw),"r"(q[1]) : "v0","v1","memory");
            else if (k==1) __asm__ volatile("ldr q1,[%1]\n\t.inst 0x2e21e820\n\tstr q0,[%0]" :: "r"(hw),"r"(q[1]) : "v0","v1","memory");
            else if (k==2) __asm__ volatile("ldr q1,[%1]\n\t.inst 0x0e21f820\n\tstr q0,[%0]" :: "r"(hw),"r"(q[1]) : "v0","v1","memory");
            else __asm__ volatile("ldr q1,[%1]\n\t.inst 0x2e21f820\n\tstr q0,[%0]" :: "r"(hw),"r"(q[1]) : "v0","v1","memory");
            struct qcom_macos_emu_io io = { &q[0][0], (uint32_t)fpcr, 0, 0, 0, 0, 0 };
            check_q("frint_v2s", hw, q[0], qcom_macos_isa_emu_step(v2s[k], &io));

            if (k==0) __asm__ volatile("ldr q1,[%1]\n\t.inst 0x4e21e820\n\tstr q0,[%0]" :: "r"(hw),"r"(q[1]) : "v0","v1","memory");
            else if (k==1) __asm__ volatile("ldr q1,[%1]\n\t.inst 0x6e21e820\n\tstr q0,[%0]" :: "r"(hw),"r"(q[1]) : "v0","v1","memory");
            else if (k==2) __asm__ volatile("ldr q1,[%1]\n\t.inst 0x4e21f820\n\tstr q0,[%0]" :: "r"(hw),"r"(q[1]) : "v0","v1","memory");
            else __asm__ volatile("ldr q1,[%1]\n\t.inst 0x6e21f820\n\tstr q0,[%0]" :: "r"(hw),"r"(q[1]) : "v0","v1","memory");
            check_q("frint_v4s", hw, q[0], qcom_macos_isa_emu_step(v4s[k], &io));

            q[1][0] = dcases[k + 7];
            q[1][1] = dcases[k + 15];
            if (k==0) __asm__ volatile("ldr q1,[%1]\n\t.inst 0x4e61e820\n\tstr q0,[%0]" :: "r"(hw),"r"(q[1]) : "v0","v1","memory");
            else if (k==1) __asm__ volatile("ldr q1,[%1]\n\t.inst 0x6e61e820\n\tstr q0,[%0]" :: "r"(hw),"r"(q[1]) : "v0","v1","memory");
            else if (k==2) __asm__ volatile("ldr q1,[%1]\n\t.inst 0x4e61f820\n\tstr q0,[%0]" :: "r"(hw),"r"(q[1]) : "v0","v1","memory");
            else __asm__ volatile("ldr q1,[%1]\n\t.inst 0x6e61f820\n\tstr q0,[%0]" :: "r"(hw),"r"(q[1]) : "v0","v1","memory");
            check_q("frint_v2d", hw, q[0], qcom_macos_isa_emu_step(v2d[k], &io));
        }
    }
    __asm__ volatile("msr fpcr, %0" :: "r"(orig_fpcr));
}

static void test_optional_timing(void) {
    for (unsigned bit = 0; bit <= 1; bit++) {
        for (unsigned rd = 0; rd < 32; rd++) {
            uint32_t saved = 0xa0000000U | (bit << 24);
            struct qcom_macos_emu_io io = { .cpsr = saved };
            if (!qcom_macos_isa_emu_step(0xd53b42a0U | rd, &io) || io.write_cpsr || io.cpsr != saved ||
                io.write_gpr != (rd != 31) || io.gpr_rd != rd || io.gpr_val != (bit << 24)) {
                fprintf(stderr, "FAIL MRS DIT bit=%u rd=%u\n", bit, rd);
                failures++;
            }
        }
    }
    const uint32_t optional[] = {0xd503415fU, 0xd503405fU, 0xd50330ffU};
    for (unsigned i = 0; i < sizeof optional / sizeof optional[0]; i++) {
        struct qcom_macos_emu_io state = {.cpsr = 0xa0000000U};
        if (!qcom_macos_isa_emu_step(optional[i], &state) || state.write_gpr ||
            state.write_cpsr || state.cpsr != 0xa0000000U ||
            !qcom_macos_isa_emu_step(0xd53b42a8U, &state) || state.gpr_val != 0) {
            fprintf(stderr, "FAIL optional timing fallback %08x\n", optional[i]);
            failures++;
        }
        state.cpsr = 5;
        if (qcom_macos_isa_emu_step(optional[i], &state)) failures++;
        state.cpsr = 1U << 24;
        if (i < 2 && qcom_macos_isa_emu_step(optional[i], &state)) failures++;
    }
    struct qcom_macos_emu_io io = {0};
    if (qcom_macos_isa_emu_step(0xd503425fU, &io) || qcom_macos_isa_emu_step(0xd51b42a8U, &io) || qcom_macos_isa_emu_step(0xd53b42c8U, &io)) {
        fprintf(stderr, "FAIL unrelated system register access\n");
        failures++;
    }
    io.cpsr = 5; /* EL1h */
    if (qcom_macos_isa_emu_step(0xd53b42a8U, &io)) {
        fprintf(stderr, "FAIL kernel-mode MRS DIT\n");
        failures++;
    }
}

int main(void) {
    test_optional_timing();
    test_sha3_sha512();
    test_flagm2();
    test_fjcvtzs();
    test_frint();
    if (failures) {
        fprintf(stderr, "FAILED: %d mismatches\n", failures);
        return 1;
    }
    printf("PASS: ISA differential tests and unavailable-feature checks\n");
    return 0;
}
