/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Pure-integer ARMv8.2+ ISA trap-and-emulate engine for Radxa Dragon Q8B (SC8280XP).
 * Emulates instructions absent on Cortex-A78C/X1C that Apple macOS 27.3 kexts & userland emit:
 *   FEAT_SHA3    : EOR3, BCAX, RAX1, XAR
 *   FEAT_SHA512  : SHA512H, SHA512H2, SHA512SU0, SHA512SU1
 *   FEAT_FlagM2  : AXFLAG, XAFLAG
 *   FEAT_JSCVT   : FJCVTZS Wd, Dn
 *   FEAT_FRINTTS : FRINT32Z/X, FRINT64Z/X (scalar S/D and vector 2S/4S/2D)
 *   EL0 DIT/SB   : optional timing-mode API fallback for the Armv8.2 CPUs
 * Compiled with -mgeneral-regs-only (zero FP/NEON instructions inside the emulator).
 */
#include <stdint.h>

struct qcom_macos_emu_io {
    uint64_t *qregs;      /* 32 x 2 uint64_t: little-endian low/high 64-bit lanes of Q0..Q31 */
    uint32_t  fpcr;       /* context->ns.ns_64.fpcr */
    uint32_t  cpsr;       /* in/out PSR64 (NZCV in bits 31..28) */
    uint32_t  write_gpr;  /* 1 if X[gpr_rd] should be written */
    uint32_t  gpr_rd;     /* 0..30 (skip write if 31) */
    uint64_t  gpr_val;    /* value to write to X[gpr_rd] */
    uint32_t  write_cpsr; /* 1 if CPSR should be updated */
};

volatile uint64_t qcom_macos_isa_emu_count = 0;

static inline uint64_t ror64(uint64_t x, unsigned n) {
    n &= 63U;
    return n == 0U ? x : ((x >> n) | (x << (64U - n)));
}

static inline uint64_t rol64(uint64_t x, unsigned n) {
    n &= 63U;
    return n == 0U ? x : ((x << n) | (x >> (64U - n)));
}

static inline uint64_t maj64(uint64_t a, uint64_t b, uint64_t c) {
    return (a & b) ^ (a & c) ^ (b & c);
}

static inline uint64_t ch64(uint64_t x, uint64_t y, uint64_t z) {
    return (x & y) ^ (~x & z);
}

static inline uint64_t big_sigma0(uint64_t x) {
    return ror64(x, 28) ^ ror64(x, 34) ^ ror64(x, 39);
}

static inline uint64_t big_sigma1(uint64_t x) {
    return ror64(x, 14) ^ ror64(x, 18) ^ ror64(x, 41);
}

static inline uint64_t small_sigma0(uint64_t x) {
    return ror64(x, 1) ^ ror64(x, 8) ^ (x >> 7);
}

static inline uint64_t small_sigma1(uint64_t x) {
    return ror64(x, 19) ^ ror64(x, 61) ^ (x >> 6);
}

/* Pure-integer FJCVTZS Wd, Dn (JavaScript ToInt32 semantics). */
static void emu_fjcvtzs(uint64_t d_bits, uint32_t *out_w, uint32_t *out_z) {
    uint64_t sign = d_bits >> 63;
    int64_t  exp  = (int64_t)((d_bits >> 52) & 0x7ffULL);
    uint64_t frac = d_bits & ((1ULL << 52) - 1ULL);

    /* Zero (+0.0 or -0.0) */
    if (exp == 0 && frac == 0) {
        *out_w = 0U;
        *out_z = sign ? 0U : 1U;
        return;
    }
    /* NaN or Infinity */
    if (exp == 0x7ff) {
        *out_w = 0U;
        *out_z = 0U;
        return;
    }
    /* Subnormals: |x| < 2^-1022 -> truncates to 0, inexact */
    if (exp == 0) {
        *out_w = 0U;
        *out_z = 0U;
        return;
    }

    int64_t  unbiased = exp - 1023;
    uint64_t mant = (1ULL << 52) | frac;

    /* |x| < 1.0 -> truncates to 0, inexact */
    if (unbiased < 0) {
        *out_w = 0U;
        *out_z = 0U;
        return;
    }
    /* |x| >= 2^84 -> every bit of the value is a multiple of 2^32, mod 2^32 == 0, out of int32 range */
    if (unbiased >= 84) {
        *out_w = 0U;
        *out_z = 0U;
        return;
    }

    uint64_t mag32 = 0;
    int exact = 0;
    if (unbiased < 52) {
        unsigned rshift = (unsigned)(52 - unbiased);
        mag32 = (mant >> rshift) & 0xffffffffULL;
        uint64_t lost_mask = (1ULL << rshift) - 1ULL;
        exact = ((mant & lost_mask) == 0ULL);
    } else {
        unsigned lshift = (unsigned)(unbiased - 52);
        mag32 = (lshift >= 32U) ? 0ULL : ((mant << lshift) & 0xffffffffULL);
        exact = 1;
    }

    uint32_t res = sign ? (uint32_t)(0U - (uint32_t)mag32) : (uint32_t)mag32;
    /* Z=1 iff finite && exact && fits in signed 32-bit [-2^31, 2^31-1] (and -0.0 already handled above). */
    int in_i32 = 0;
    if (unbiased < 31) {
        in_i32 = 1;
    } else if (unbiased == 31 && sign && frac == 0ULL) {
        in_i32 = 1; /* exactly -2147483648.0 */
    }
    *out_w = res;
    *out_z = (exact && in_i32) ? 1U : 0U;
}

/* Round a finite non-zero magnitude (mant * 2^(unbiased - frac_bits)) to an integer magnitude
 * according to rmode: 0=RN(even), 1=RP(+inf), 2=RM(-inf), 3=RZ(zero).
 * Returns rounded integer as uint64_t (caller bounds-checks against signed N-bit limits).
 */
static uint64_t round_shift_right(uint64_t mant, unsigned rshift, uint64_t sign, unsigned rmode, int *overflow_u64) {
    *overflow_u64 = 0;
    if (rshift == 0U) return mant;
    if (rshift > 64U) {
        /* 0 < |x| < 0.5 */
        if (rmode == 1U && !sign) return 1ULL;
        if (rmode == 2U &&  sign) return 1ULL;
        return 0ULL;
    }
    if (rshift == 64U) {
        /* 0 < |x| < 1.0 (mant < 2^64) */
        uint64_t half = 1ULL << 63;
        if (rmode == 0U) return (mant > half) ? 1ULL : 0ULL;
        if (rmode == 1U) return sign ? 0ULL : 1ULL;
        if (rmode == 2U) return sign ? 1ULL : 0ULL;
        return 0ULL;
    }
    uint64_t q = mant >> rshift;
    uint64_t rem = mant & ((1ULL << rshift) - 1ULL);
    if (rem != 0ULL) {
        int inc = 0;
        if (rmode == 0U) {
            uint64_t half = 1ULL << (rshift - 1U);
            if (rem > half || (rem == half && (q & 1ULL))) inc = 1;
        } else if (rmode == 1U) {
            inc = !sign;
        } else if (rmode == 2U) {
            inc = (int)sign;
        }
        if (inc) q++;
    }
    return q;
}

/* Encode signed integer magnitude with sign bit into IEEE-754 binary64 bits.
 * Caller guarantees 0 <= mag <= (1ULL << 63).
 */
static uint64_t u64_mag_to_f64_bits(uint64_t sign, uint64_t mag) {
    if (mag == 0ULL) return sign << 63;
    int msb = 63 - __builtin_clzll(mag);
    uint64_t exp = (uint64_t)(msb + 1023);
    uint64_t frac;
    if (msb <= 52) {
        frac = (mag << (52 - msb)) & ((1ULL << 52) - 1ULL);
    } else {
        /* For FRINT64, msb can be 53..63; round to nearest-even is exact for int64->f64?
         * Wait: ARM FRINT64Z/X rounds to exact 64-bit integer ONLY when result fits in f64;
         * actually f64 mantissa is 53 bits, so any value >= 2^53 in binary64 already has LSB=0!
         * (Only overflow sentinel -2^63 has msb=63, frac=0.)
         */
        unsigned rs = (unsigned)(msb - 52);
        frac = (mag >> rs) & ((1ULL << 52) - 1ULL);
    }
    return (sign << 63) | (exp << 52) | frac;
}

/* Encode signed integer magnitude with sign bit into IEEE-754 binary32 bits.
 * Caller guarantees 0 <= mag <= (1ULL << 63) and mag fits cleanly (all f32 >= 2^24 are even integers).
 */
static uint32_t u64_mag_to_f32_bits(uint64_t sign, uint64_t mag) {
    if (mag == 0ULL) return (uint32_t)(sign << 31);
    int msb = 63 - __builtin_clzll(mag);
    uint32_t exp = (uint32_t)(msb + 127);
    uint32_t frac;
    if (msb <= 23) {
        frac = (uint32_t)((mag << (23 - msb)) & ((1ULL << 23) - 1ULL));
    } else {
        unsigned rs = (unsigned)(msb - 23);
        frac = (uint32_t)((mag >> rs) & ((1ULL << 23) - 1ULL));
    }
    return ((uint32_t)sign << 31) | (exp << 23) | frac;
}

static uint64_t emu_frint_f64(uint64_t bits, int is_64, unsigned rmode) {
    uint64_t sign = bits >> 63;
    int64_t  exp  = (int64_t)((bits >> 52) & 0x7ffULL);
    uint64_t frac = bits & ((1ULL << 52) - 1ULL);
    /* Out-of-range sentinel: -2^(N-1) as binary64 */
    const uint64_t sentinel = is_64 ? 0xc3e0000000000000ULL : 0xc1e0000000000000ULL;

    if (exp == 0 && frac == 0) return bits; /* preserve signed zero */
    if (exp == 0x7ff) return sentinel;      /* NaN or Inf -> -2^(N-1) */

    int64_t  unbiased = (exp == 0) ? -1022 : (exp - 1023);
    uint64_t mant = (exp == 0) ? frac : ((1ULL << 52) | frac);
    const int64_t max_exp = is_64 ? 63 : 31;

    if (unbiased > max_exp) {
        return sentinel;
    }
    /* For binary64 with unbiased >= 52, it is already an exact integer! */
    if (unbiased >= 52) {
        if (!sign && unbiased == max_exp) {
            return sentinel; /* +2^(N-1) or higher -> out of range */
        }
        if (sign && unbiased == max_exp && frac != 0ULL) {
            return sentinel; /* < -2^(N-1) -> out of range */
        }
        return bits;
    }

    int64_t rshift_s = 52 - unbiased;
    int ov = 0;
    uint64_t mag = round_shift_right(mant, (unsigned)rshift_s, sign, rmode, &ov);
    uint64_t pos_lim = is_64 ? ((1ULL << 63) - 1ULL) : ((1ULL << 31) - 1ULL);
    uint64_t neg_lim = is_64 ? (1ULL << 63) : (1ULL << 31);
    if (ov || (!sign && mag > pos_lim) || (sign && mag > neg_lim)) {
        return sentinel;
    }
    return u64_mag_to_f64_bits(sign, mag);
}

static uint32_t emu_frint_f32(uint32_t bits, int is_64, unsigned rmode) {
    uint64_t sign = (uint64_t)(bits >> 31);
    int64_t  exp  = (int64_t)((bits >> 23) & 0xffU);
    uint64_t frac = (uint64_t)(bits & ((1U << 23) - 1U));
    /* Out-of-range sentinel: -2^(N-1) as binary32 */
    const uint32_t sentinel = is_64 ? 0xdf000000U : 0xcf000000U;

    if (exp == 0 && frac == 0) return bits; /* preserve signed zero */
    if (exp == 0xff) return sentinel;       /* NaN or Inf -> -2^(N-1) */

    int64_t  unbiased = (exp == 0) ? -126 : (exp - 127);
    uint64_t mant = (exp == 0) ? frac : ((1ULL << 23) | frac);
    const int64_t max_exp = is_64 ? 63 : 31;

    if (unbiased > max_exp) {
        return sentinel;
    }
    if (unbiased >= 23) {
        if (!sign && unbiased == max_exp) {
            return sentinel; /* >= +2^(N-1) */
        }
        if (sign && unbiased == max_exp && frac != 0ULL) {
            return sentinel; /* < -2^(N-1) */
        }
        return bits;
    }

    int64_t rshift_s = 23 - unbiased;
    int ov = 0;
    uint64_t mag = round_shift_right(mant, (unsigned)rshift_s, sign, rmode, &ov);
    uint64_t pos_lim = is_64 ? ((1ULL << 63) - 1ULL) : ((1ULL << 31) - 1ULL);
    uint64_t neg_lim = is_64 ? (1ULL << 63) : (1ULL << 31);
    if (ov || (!sign && mag > pos_lim) || (sign && mag > neg_lim)) {
        return sentinel;
    }
    return u64_mag_to_f32_bits(sign, mag);
}

int qcom_macos_isa_emu_step(uint32_t w, struct qcom_macos_emu_io *io) {
    uint64_t *q = io->qregs;
    io->write_gpr = 0U;
    io->gpr_rd = 31U;
    io->gpr_val = 0ULL;
    io->write_cpsr = 0U;

    /* The macOS arm64e build of libplatform assumes v8.4 or newer. Match
     * its optional timing API on cores without DIT: report only real saved
     * state and use its portable speculation barrier. Never advertise DIT
     * or invent an enabled bit. Only undefined EL0 instructions get here. */
    if ((w & 0xffffffe0U) == 0xd53b42a0U && (io->cpsr & 0x1fU) == 0) {
        io->gpr_rd = w & 31U;
        io->write_gpr = io->gpr_rd != 31U;
        io->gpr_val = io->cpsr & (1U << 24);
        __atomic_fetch_add(&qcom_macos_isa_emu_count, 1ULL, __ATOMIC_RELAXED);
        return 1;
    }

    if ((io->cpsr & 0x1fU) == 0 && (w == 0xd50330ffU ||
        ((w == 0xd503415fU || w == 0xd503405fU) && !(io->cpsr & (1U << 24))))) {
        /* SB, or the immediate timing-mode requests. An unavailable
         * hardware feature stays unavailable. Preserve all exception state. */
        __asm__ volatile("dsb sy\n\tisb" ::: "memory");
        __atomic_fetch_add(&qcom_macos_isa_emu_count, 1ULL, __ATOMIC_RELAXED);
        return 1;
    }

    /* FEAT_SHA3: EOR3 Vd.16B, Vn.16B, Vm.16B, Va.16B */
    if ((w & 0xffe08000U) == 0xce000000U) {
        unsigned rd = w & 31U, rn = (w >> 5) & 31U, ra = (w >> 10) & 31U, rm = (w >> 16) & 31U;
        uint64_t r0 = q[rn * 2]     ^ q[rm * 2]     ^ q[ra * 2];
        uint64_t r1 = q[rn * 2 + 1] ^ q[rm * 2 + 1] ^ q[ra * 2 + 1];
        q[rd * 2]     = r0;
        q[rd * 2 + 1] = r1;
        __atomic_fetch_add(&qcom_macos_isa_emu_count, 1ULL, __ATOMIC_RELAXED);
        return 1;
    }

    /* FEAT_SHA3: BCAX Vd.16B, Vn.16B, Vm.16B, Va.16B */
    if ((w & 0xffe08000U) == 0xce200000U) {
        unsigned rd = w & 31U, rn = (w >> 5) & 31U, ra = (w >> 10) & 31U, rm = (w >> 16) & 31U;
        uint64_t r0 = q[rn * 2]     ^ (q[rm * 2]     & ~q[ra * 2]);
        uint64_t r1 = q[rn * 2 + 1] ^ (q[rm * 2 + 1] & ~q[ra * 2 + 1]);
        q[rd * 2]     = r0;
        q[rd * 2 + 1] = r1;
        __atomic_fetch_add(&qcom_macos_isa_emu_count, 1ULL, __ATOMIC_RELAXED);
        return 1;
    }

    /* FEAT_SHA3: RAX1 Vd.2D, Vn.2D, Vm.2D */
    if ((w & 0xffe0fc00U) == 0xce608c00U) {
        unsigned rd = w & 31U, rn = (w >> 5) & 31U, rm = (w >> 16) & 31U;
        uint64_t r0 = q[rn * 2]     ^ rol64(q[rm * 2], 1);
        uint64_t r1 = q[rn * 2 + 1] ^ rol64(q[rm * 2 + 1], 1);
        q[rd * 2]     = r0;
        q[rd * 2 + 1] = r1;
        __atomic_fetch_add(&qcom_macos_isa_emu_count, 1ULL, __ATOMIC_RELAXED);
        return 1;
    }

    /* FEAT_SHA3: XAR Vd.2D, Vn.2D, Vm.2D, #imm6 */
    if ((w & 0xffe00000U) == 0xce800000U) {
        unsigned rd = w & 31U, rn = (w >> 5) & 31U, imm6 = (w >> 10) & 63U, rm = (w >> 16) & 31U;
        uint64_t r0 = ror64(q[rn * 2]     ^ q[rm * 2],     imm6);
        uint64_t r1 = ror64(q[rn * 2 + 1] ^ q[rm * 2 + 1], imm6);
        q[rd * 2]     = r0;
        q[rd * 2 + 1] = r1;
        __atomic_fetch_add(&qcom_macos_isa_emu_count, 1ULL, __ATOMIC_RELAXED);
        return 1;
    }

    /* FEAT_SHA512: SHA512H Qd, Qn, Vm.2D */
    if ((w & 0xffe0fc00U) == 0xce608000U) {
        unsigned rd = w & 31U, rn = (w >> 5) & 31U, rm = (w >> 16) & 31U;
        uint64_t x0 = q[rd * 2], x1 = q[rd * 2 + 1];
        uint64_t y0 = q[rn * 2], y1 = q[rn * 2 + 1];
        uint64_t w0 = q[rm * 2], w1 = q[rm * 2 + 1];
        uint64_t msig = w1;
        uint64_t t1 = x1 + ch64(msig, y0, y1) + big_sigma1(msig);
        uint64_t msig2 = t1 + w0;
        uint64_t t0 = x0 + ch64(msig2, msig, y0) + big_sigma1(msig2);
        q[rd * 2]     = t0;
        q[rd * 2 + 1] = t1;
        __atomic_fetch_add(&qcom_macos_isa_emu_count, 1ULL, __ATOMIC_RELAXED);
        return 1;
    }

    /* FEAT_SHA512: SHA512H2 Qd, Qn, Vm.2D */
    if ((w & 0xffe0fc00U) == 0xce608400U) {
        unsigned rd = w & 31U, rn = (w >> 5) & 31U, rm = (w >> 16) & 31U;
        uint64_t x0 = q[rd * 2], x1 = q[rd * 2 + 1];
        uint64_t y0 = q[rn * 2];
        uint64_t w0 = q[rm * 2], w1 = q[rm * 2 + 1];
        uint64_t t1 = x1 + maj64(w0, w1, y0) + big_sigma0(w0);
        uint64_t t0 = x0 + maj64(t1, w0, w1) + big_sigma0(t1);
        q[rd * 2]     = t0;
        q[rd * 2 + 1] = t1;
        __atomic_fetch_add(&qcom_macos_isa_emu_count, 1ULL, __ATOMIC_RELAXED);
        return 1;
    }

    /* FEAT_SHA512: SHA512SU1 Vd.2D, Vn.2D, Vm.2D */
    if ((w & 0xffe0fc00U) == 0xce608800U) {
        unsigned rd = w & 31U, rn = (w >> 5) & 31U, rm = (w >> 16) & 31U;
        uint64_t d0 = q[rd * 2], d1 = q[rd * 2 + 1];
        uint64_t n0 = q[rn * 2], n1 = q[rn * 2 + 1];
        uint64_t m0 = q[rm * 2], m1 = q[rm * 2 + 1];
        q[rd * 2]     = d0 + m0 + small_sigma1(n0);
        q[rd * 2 + 1] = d1 + m1 + small_sigma1(n1);
        __atomic_fetch_add(&qcom_macos_isa_emu_count, 1ULL, __ATOMIC_RELAXED);
        return 1;
    }

    /* FEAT_SHA512: SHA512SU0 Vd.2D, Vn.2D */
    if ((w & 0xfffffc00U) == 0xcec08000U) {
        unsigned rd = w & 31U, rn = (w >> 5) & 31U;
        uint64_t d0 = q[rd * 2], d1 = q[rd * 2 + 1];
        uint64_t n0 = q[rn * 2];
        q[rd * 2]     = d0 + small_sigma0(d1);
        q[rd * 2 + 1] = d1 + small_sigma0(n0);
        __atomic_fetch_add(&qcom_macos_isa_emu_count, 1ULL, __ATOMIC_RELAXED);
        return 1;
    }

    /* FEAT_FlagM2: AXFLAG / XAFLAG */
    if (w == 0xd500405fU || w == 0xd500403fU) {
        uint32_t cpsr = io->cpsr;
        uint32_t N = (cpsr >> 31) & 1U;
        uint32_t Z = (cpsr >> 30) & 1U;
        uint32_t C = (cpsr >> 29) & 1U;
        uint32_t V = (cpsr >> 28) & 1U;
        uint32_t N2, Z2, C2, V2;
        (void)N;
        if (w == 0xd500405fU) { /* AXFLAG */
            N2 = 0U;
            Z2 = Z | V;
            C2 = C & (V ^ 1U);
            V2 = 0U;
        } else { /* XAFLAG */
            N2 = (C ^ 1U) & (Z ^ 1U);
            Z2 = Z & C;
            C2 = C | Z;
            V2 = (C ^ 1U) & Z;
        }
        io->cpsr = (cpsr & 0x0fffffffU) | (N2 << 31) | (Z2 << 30) | (C2 << 29) | (V2 << 28);
        io->write_cpsr = 1U;
        __atomic_fetch_add(&qcom_macos_isa_emu_count, 1ULL, __ATOMIC_RELAXED);
        return 1;
    }

    /* FEAT_JSCVT: FJCVTZS Wd, Dn */
    if ((w & 0xfffffc00U) == 0x1e7e0000U) {
        unsigned rd = w & 31U, rn = (w >> 5) & 31U;
        uint32_t res = 0U, z = 0U;
        emu_fjcvtzs(q[rn * 2], &res, &z);
        if (rd != 31U) {
            io->write_gpr = 1U;
            io->gpr_rd = rd;
            io->gpr_val = (uint64_t)res;
        }
        io->cpsr = (io->cpsr & 0x0fffffffU) | (z << 30);
        io->write_cpsr = 1U;
        __atomic_fetch_add(&qcom_macos_isa_emu_count, 1ULL, __ATOMIC_RELAXED);
        return 1;
    }

    /* FEAT_FRINTTS scalar: FRINT32Z/X, FRINT64Z/X S/D */
    if ((w & 0xffbe7c00U) == 0x1e284000U) {
        unsigned rd = w & 31U, rn = (w >> 5) & 31U;
        int is_double = (int)((w >> 22) & 1U);
        int is_64     = (int)((w >> 16) & 1U);
        int is_exact  = (int)((w >> 15) & 1U);
        unsigned rmode = is_exact ? ((io->fpcr >> 22) & 3U) : 3U; /* Z=RZ(3), X=FPCR.RMode */
        if (is_double) {
            q[rd * 2] = emu_frint_f64(q[rn * 2], is_64, rmode);
        } else {
            q[rd * 2] = (uint64_t)emu_frint_f32((uint32_t)q[rn * 2], is_64, rmode);
        }
        q[rd * 2 + 1] = 0ULL; /* Scalar FP write zeroes upper bits of Q[rd] */
        __atomic_fetch_add(&qcom_macos_isa_emu_count, 1ULL, __ATOMIC_RELAXED);
        return 1;
    }

    /* FEAT_FRINTTS vector: FRINT32Z/X, FRINT64Z/X 2S/4S/2D */
    if ((w & 0x9fbfec00U) == 0x0e21e800U) {
        unsigned rd = w & 31U, rn = (w >> 5) & 31U;
        int qbit     = (int)((w >> 30) & 1U);
        int is_exact = (int)((w >> 29) & 1U);
        int sz       = (int)((w >> 22) & 1U);
        int is_64    = (int)((w >> 12) & 1U);
        if (sz && !qbit) return 0; /* 1D unallocated */
        unsigned rmode = is_exact ? ((io->fpcr >> 22) & 3U) : 3U;
        if (sz) {
            uint64_t r0 = emu_frint_f64(q[rn * 2], is_64, rmode);
            uint64_t r1 = emu_frint_f64(q[rn * 2 + 1], is_64, rmode);
            q[rd * 2]     = r0;
            q[rd * 2 + 1] = r1;
        } else {
            uint32_t lo_a = emu_frint_f32((uint32_t)(q[rn * 2]), is_64, rmode);
            uint32_t lo_b = emu_frint_f32((uint32_t)(q[rn * 2] >> 32), is_64, rmode);
            uint64_t r0 = (uint64_t)lo_a | ((uint64_t)lo_b << 32);
            uint64_t r1 = 0ULL;
            if (qbit) {
                uint32_t hi_a = emu_frint_f32((uint32_t)(q[rn * 2 + 1]), is_64, rmode);
                uint32_t hi_b = emu_frint_f32((uint32_t)(q[rn * 2 + 1] >> 32), is_64, rmode);
                r1 = (uint64_t)hi_a | ((uint64_t)hi_b << 32);
            }
            q[rd * 2]     = r0;
            q[rd * 2 + 1] = r1;
        }
        __atomic_fetch_add(&qcom_macos_isa_emu_count, 1ULL, __ATOMIC_RELAXED);
        return 1;
    }

    return 0;
}
