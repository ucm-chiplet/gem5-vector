/*
 * Copyright (c) 2026 Félix Garcia Narocki (UCM)
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met: redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer;
 * redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution;
 * neither the name of the copyright holders nor the names of its
 * contributors may be used to endorse or promote products derived from
 * this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

/*
 * Multiply-add with the previous vd as accumulator (phase 3.1-B of
 * hito 3): vmacc.vv/.vx and vfmacc.vv/.vf with SEW 8..64 and m1.
 *
 * Sections, each strip-mined over ELEMENTS elements:
 *
 *   I8..I64  vmacc.vv acc, x, y and vmacc.vx acc, K, y per SEW:
 *            acc[i] = (x[i] | K) * y[i] + acc[i], low SEW bits. K is a
 *            64-bit constant, truncated to SEW by the instruction.
 *   FVV      vfmacc.vv acc, x, y in binary32, single rounding.
 *   FVF      vfmacc.vf acc, f, y with a NaN-boxed binary32 scalar.
 *   FBOX     vfmacc.vf with f[rs1] = 0x000000003fc00000, not NaN-boxed:
 *            RVV uses the canonical NaN, so every result is 0x7fc00000.
 *   CHAIN    vmul.vv t, x, y -> vmacc.vv acc, t, y (RAW on t, SEW 32).
 *   WAW      vmacc.vv acc, x, y -> vmacc.vv acc, y, x (RAW and WAW on
 *            acc, SEW 32): the second one still waits for the whole
 *            first one, because WAW stays conservative.
 *
 * fflags is cleared before the kernel and read right after it, before
 * the scalar checks, which use fmadd.s and would change it. The FP data
 * are multiples of 1/1024 with up to 21 bits, so products need more than
 * 24 bits and the kernel must raise NX and nothing else.
 *
 * References: RVV 1.0, edition 20240411, Vector Single-Width Integer
 * Multiply-Add Instructions, Vector Single-Width Floating-Point Fused
 * Multiply-Add Instructions and Vector Floating-Point Instructions
 * (NaN-boxing of scalar operands).
 */

#include "vpu_runtime.h"

#ifndef ELEMENTS
#define ELEMENTS 64
#endif

#define ALIGNED __attribute__((aligned(64)))
#define SCALAR_K 0x9e3779b97f4a7c15ull
#define UNBOXED_BITS 0x000000003fc00000ull
#define CANONICAL_NAN 0x7fc00000u
#define FLAG_NX 0x1u

/* Integer inputs and accumulators per SEW; outputs per form. */
#define INTEGER_ARRAYS(bits)                                               \
    static uint##bits##_t x##bits[ELEMENTS] ALIGNED;                       \
    static uint##bits##_t y##bits[ELEMENTS] ALIGNED;                       \
    static uint##bits##_t acc##bits[ELEMENTS] ALIGNED;                     \
    static uint##bits##_t vv##bits[ELEMENTS] ALIGNED;                      \
    static uint##bits##_t vx##bits[ELEMENTS] ALIGNED;

INTEGER_ARRAYS(8)
INTEGER_ARRAYS(16)
INTEGER_ARRAYS(32)
INTEGER_ARRAYS(64)

/* binary32 bit patterns. */
static uint32_t fx[ELEMENTS] ALIGNED;
static uint32_t fy[ELEMENTS] ALIGNED;
static uint32_t facc[ELEMENTS] ALIGNED;
static uint32_t fvv[ELEMENTS] ALIGNED;
static uint32_t fvf[ELEMENTS] ALIGNED;
static uint32_t fbox[ELEMENTS] ALIGNED;
static uint32_t fscalar;

/* Chained and WAW sections, SEW 32. */
static uint32_t chain[ELEMENTS] ALIGNED;
static uint32_t waw[ELEMENTS] ALIGNED;

static uint32_t kernelFlags;

/* Deterministic LCG; the low bits are discarded. */
static uint32_t
nextRandom(uint32_t *state)
{
    *state = *state * 1664525u + 1013904223u;
    return *state >> 8;
}

static uint64_t
nextRandom64(uint32_t *state)
{
    const uint64_t high = nextRandom(state);
    const uint64_t middle = nextRandom(state);
    const uint64_t low = nextRandom(state);
    return (high << 48) ^ (middle << 24) ^ low;
}

static uint32_t
floatBits(float value)
{
    union
    {
        float f;
        uint32_t u;
    } bits;
    bits.f = value;
    return bits.u;
}

static float
bitsFloat(uint32_t value)
{
    union
    {
        float f;
        uint32_t u;
    } bits;
    bits.u = value;
    return bits.f;
}

/* Multiple of 1/1024 with up to 21 significant bits. */
static uint32_t
randomFloat(uint32_t *state)
{
    const int32_t value = (int32_t)(nextRandom(state) % (1u << 21)) -
                          (int32_t)(1u << 20);
    return floatBits((float)value / 1024.0f);
}

static void
initData(void)
{
    uint32_t state = 31u;
    for (size_t i = 0; i < ELEMENTS; ++i) {
        x8[i] = (uint8_t)nextRandom64(&state);
        y8[i] = (uint8_t)nextRandom64(&state);
        acc8[i] = (uint8_t)nextRandom64(&state);
        x16[i] = (uint16_t)nextRandom64(&state);
        y16[i] = (uint16_t)nextRandom64(&state);
        acc16[i] = (uint16_t)nextRandom64(&state);
        x32[i] = (uint32_t)nextRandom64(&state);
        y32[i] = (uint32_t)nextRandom64(&state);
        acc32[i] = (uint32_t)nextRandom64(&state);
        x64[i] = nextRandom64(&state);
        y64[i] = nextRandom64(&state);
        acc64[i] = nextRandom64(&state);
        fx[i] = randomFloat(&state);
        fy[i] = randomFloat(&state);
        facc[i] = randomFloat(&state);
    }
    fscalar = randomFloat(&state);
}

/*
 * vmacc.vv and vmacc.vx for one SEW. v1 = x, v2 = y, v3 = accumulator;
 * the accumulator is reloaded for each form so both start from acc.
 */
#define INTEGER_SECTION(bits)                                              \
    for (size_t n = 0; n < ELEMENTS; n += vl) {                            \
        __asm__ volatile(                                                  \
            "vsetvli %[vl], %[avl], e" #bits ", m1, ta, ma\n"              \
            "vle" #bits ".v v1, (%[x])\n"                                  \
            "vle" #bits ".v v2, (%[y])\n"                                  \
            "vle" #bits ".v v3, (%[acc])\n"                                \
            "vmacc.vv v3, v1, v2\n"                                        \
            "vse" #bits ".v v3, (%[vv])\n"                                 \
            "vle" #bits ".v v3, (%[acc])\n"                                \
            "vmacc.vx v3, %[k], v2\n"                                      \
            "vse" #bits ".v v3, (%[vx])\n"                                 \
            : [vl] "=&r"(vl)                                               \
            : [avl] "r"(ELEMENTS - n), [x] "r"(&x##bits[n]),               \
              [y] "r"(&y##bits[n]), [acc] "r"(&acc##bits[n]),              \
              [vv] "r"(&vv##bits[n]), [vx] "r"(&vx##bits[n]),              \
              [k] "r"(SCALAR_K)                                            \
            : "v1", "v2", "v3", "memory");                                 \
    }

static __attribute__((noinline)) void
runKernel(void)
{
    size_t vl;
    INTEGER_SECTION(8)
    INTEGER_SECTION(16)
    INTEGER_SECTION(32)
    INTEGER_SECTION(64)

    const float scalar = bitsFloat(fscalar);
    for (size_t n = 0; n < ELEMENTS; n += vl) {
        __asm__ volatile(
            "vsetvli %[vl], %[avl], e32, m1, ta, ma\n"
            "vle32.v v1, (%[x])\n"
            "vle32.v v2, (%[y])\n"
            "vle32.v v3, (%[acc])\n"
            "vfmacc.vv v3, v1, v2\n"
            "vse32.v v3, (%[vv])\n"
            "vle32.v v3, (%[acc])\n"
            "vfmacc.vf v3, %[f], v2\n"
            "vse32.v v3, (%[vf])\n"
            /* FBOX: upper 32 bits are zero, so f is not NaN-boxed. */
            "fmv.d.x ft0, %[unboxed]\n"
            "vle32.v v3, (%[acc])\n"
            "vfmacc.vf v3, ft0, v2\n"
            "vse32.v v3, (%[box])\n"
            : [vl] "=&r"(vl)
            : [avl] "r"(ELEMENTS - n), [x] "r"(&fx[n]), [y] "r"(&fy[n]),
              [acc] "r"(&facc[n]), [vv] "r"(&fvv[n]), [vf] "r"(&fvf[n]),
              [box] "r"(&fbox[n]), [f] "f"(scalar),
              [unboxed] "r"(UNBOXED_BITS)
            : "v1", "v2", "v3", "ft0", "memory");
    }

    for (size_t n = 0; n < ELEMENTS; n += vl) {
        __asm__ volatile(
            "vsetvli %[vl], %[avl], e32, m1, ta, ma\n"
            "vle32.v v1, (%[x])\n"
            "vle32.v v2, (%[y])\n"
            "vle32.v v3, (%[acc])\n"
            /* CHAIN: the accumulation reads the product (RAW on v4). */
            "vmul.vv v4, v1, v2\n"
            "vmacc.vv v3, v4, v2\n"
            "vse32.v v3, (%[chain])\n"
            /* WAW: both accumulate into v3. */
            "vle32.v v3, (%[acc])\n"
            "vmacc.vv v3, v1, v2\n"
            "vmacc.vv v3, v2, v1\n"
            "vse32.v v3, (%[waw])\n"
            : [vl] "=&r"(vl)
            : [avl] "r"(ELEMENTS - n), [x] "r"(&x32[n]), [y] "r"(&y32[n]),
              [acc] "r"(&acc32[n]), [chain] "r"(&chain[n]),
              [waw] "r"(&waw[n])
            : "v1", "v2", "v3", "v4", "memory");
    }
}

/* Scalar reference: rs1 * rs2 + rs3 with a single rounding. */
static uint32_t
fusedMultiplyAdd(uint32_t a, uint32_t b, uint32_t c)
{
    float result;
    __asm__ volatile("fmadd.s %0, %1, %2, %3"
                     : "=f"(result)
                     : "f"(bitsFloat(a)), "f"(bitsFloat(b)),
                       "f"(bitsFloat(c)));
    return floatBits(result);
}

static int
mismatch(const char *name, size_t i, uint64_t got, uint64_t want)
{
    if (got == want)
        return 0;
    printText("[macc] FAIL: ");
    printText(name);
    printText("[");
    printInt((long)i);
    printText("]=");
    printInt((long)got);
    printText(", expected=");
    printInt((long)want);
    printText("\n");
    return 1;
}

/*
 * vmacc.vv and .vx of one SEW, modulo 2^SEW. The arithmetic is done in
 * uint64_t: uint16_t operands would otherwise be promoted to int and the
 * product could overflow.
 */
static uint64_t
multiplyAdd(uint64_t a, uint64_t b, uint64_t c)
{
    return a * b + c;
}

#define CHECK_INTEGER(bits)                                                \
    if (mismatch("vv" #bits, i, vv##bits[i],                               \
                 (uint##bits##_t)multiplyAdd(x##bits[i], y##bits[i],       \
                                             acc##bits[i])) ||             \
        mismatch("vx" #bits, i, vx##bits[i],                               \
                 (uint##bits##_t)multiplyAdd(SCALAR_K, y##bits[i],         \
                                             acc##bits[i])))               \
        return 1;

static int
verify(void)
{
    if (kernelFlags != FLAG_NX) {
        printText("[macc] FAIL: fflags=");
        printInt((long)kernelFlags);
        printText(", expected NX only\n");
        return 1;
    }
    for (size_t i = 0; i < ELEMENTS; ++i) {
        CHECK_INTEGER(8)
        CHECK_INTEGER(16)
        CHECK_INTEGER(32)
        CHECK_INTEGER(64)
        const uint32_t product = x32[i] * y32[i];
        const uint32_t first = x32[i] * y32[i] + acc32[i];
        if (mismatch("fvv", i, fvv[i], fusedMultiplyAdd(fx[i], fy[i],
                                                        facc[i])) ||
            mismatch("fvf", i, fvf[i], fusedMultiplyAdd(fscalar, fy[i],
                                                        facc[i])) ||
            mismatch("fbox", i, fbox[i], CANONICAL_NAN) ||
            mismatch("chain", i, chain[i], product * y32[i] + acc32[i]) ||
            mismatch("waw", i, waw[i], y32[i] * x32[i] + first)) {
            return 1;
        }
    }
    return 0;
}

/* Fingerprint of every output and the kernel flags. */
#define ADD_OUTPUT(array)                                                  \
    sum += (uint64_t)array[i];                                             \
    xor_value ^= (uint64_t)array[i];

static void
printChecksum(void)
{
    uint64_t sum = 0;
    uint64_t xor_value = 0;
    for (size_t i = 0; i < ELEMENTS; ++i) {
        ADD_OUTPUT(vv8) ADD_OUTPUT(vx8) ADD_OUTPUT(vv16) ADD_OUTPUT(vx16)
        ADD_OUTPUT(vv32) ADD_OUTPUT(vx32) ADD_OUTPUT(vv64) ADD_OUTPUT(vx64)
        ADD_OUTPUT(fvv) ADD_OUTPUT(fvf) ADD_OUTPUT(fbox)
        ADD_OUTPUT(chain) ADD_OUTPUT(waw)
    }
    printText("[macc] checksum: sum=");
    printInt((long)sum);
    printText(" xor=");
    printInt((long)xor_value);
    printText(" fflags=");
    printInt((long)kernelFlags);
    printText("\n");
}

int
main(void)
{
    initData();
    __asm__ volatile("csrw fflags, zero");
    vpuRoiBegin();
    runKernel();
    vpuRoiEnd();
    __asm__ volatile("csrr %0, fflags" : "=r"(kernelFlags));

    printChecksum();
    if (verify() != 0)
        return 1;
    printText("[macc] PASS: elements=");
    printInt(ELEMENTS);
    printText("\n");
    return 0;
}
