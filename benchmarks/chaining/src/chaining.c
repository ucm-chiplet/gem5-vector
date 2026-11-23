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
 * Producer--consumer chain for range chaining (phase 3.3-A of hito 3).
 *
 * Each strip of vl elements (SEW 32, LMUL from the build) loads a and b,
 * runs a producer and a consumer that reads the producer's result, and
 * stores both results:
 *
 *   vle32  v8, (a)          vle32 v16, (b)
 *   producer  v24 = v8 op v16
 *   consumer  v0  = v24 op v8     (DEPENDENT=1, RAW on v24)
 *             v0  = v16 op v8     (DEPENDENT=0, same mix, no RAW)
 *   vse32  v24, (p)         vse32 v0, (s)
 *
 * VARIANT selects the units:
 *   int    vmul.vv  -> vadd.vv   (ALU -> ALU)
 *   fp     vfmul.vv -> vfadd.vv  (FPU -> FPU, binary32)
 *   mixed  vfmul.vv -> vadd.vv   (FPU -> ALU; integer sum of the bits)
 *   war    vdiv.vv -> vadd.vv (ALU -> ALU), plus a writer in the FPU
 *          that overwrites a source of the consumer (phase 3.3-B, WAR by
 *          ranges):
 *            vfadd.vv v8, v16, v16    then    vse32 v8, (w)
 *          The unpipelined divider makes the consumer read v8 late, at
 *          the rate its RAW on v24 allows, while the writer, in another
 *          unit, could write v8 early. It shows how long a writer waits
 *          per word instead of for the whole reader. b holds small
 *          positive integers: nonzero divisors whose bits are binary32
 *          subnormals for the writer, added exactly.
 *
 * Registers v0, v8, v16 and v24 are aligned for LMUL 1, 4 and 8. Memory
 * is still a barrier in the VPU, so only producer -> consumer can chain.
 *
 * Data come from a scalar LCG: integers in [-1000, 999] and floats that
 * are multiples of 1/8 in [-125, 125). Verification is scalar over every
 * element: integer arithmetic modulo 2^32 and binary32 bit for bit with
 * the scalar F instructions (RNE, -ffp-contract=off so a * b + a is not
 * fused).
 *
 * References: RVV 1.0, edition 20240411, Vector Single-Width Integer Add
 * and Subtract, Vector Single-Width Integer Multiply Instructions, Vector
 * Single-Width Floating-Point Add/Subtract Instructions and Vector
 * Single-Width Floating-Point Multiply/Divide Instructions.
 */

#include "vpu_runtime.h"

#ifndef ELEMENTS
#define ELEMENTS 1024
#endif

#ifndef LMUL
#define LMUL 1
#endif

#ifndef VARIANT_FP
#define VARIANT_FP 0
#endif

#ifndef VARIANT_MIXED
#define VARIANT_MIXED 0
#endif

#ifndef VARIANT_WAR
#define VARIANT_WAR 0
#endif

#ifndef DEPENDENT
#define DEPENDENT 1
#endif

#if VARIANT_WAR && (VARIANT_FP || VARIANT_MIXED)
#error "The war variant has its own integer chain"
#endif

#define STRINGIFY_(x) #x
#define STRINGIFY(x) STRINGIFY_(x)
#define ALIGNED __attribute__((aligned(64)))

#if VARIANT_WAR
#define PRODUCER "vdiv.vv v24, v8, v16\n"
#elif VARIANT_FP || VARIANT_MIXED
#define PRODUCER "vfmul.vv v24, v8, v16\n"
#else
#define PRODUCER "vmul.vv v24, v8, v16\n"
#endif

#if VARIANT_FP
#define CONSUMER_OP "vfadd.vv"
#else
#define CONSUMER_OP "vadd.vv"
#endif

#if DEPENDENT
#define CONSUMER CONSUMER_OP " v0, v24, v8\n"
#else
#define CONSUMER CONSUMER_OP " v0, v16, v8\n"
#endif

/* WAR writer: overwrites v8, which the consumer reads. */
#if VARIANT_WAR
#define WRITER "vfadd.vv v8, v16, v16\n"                                    \
               "vse32.v v8, (%[w])\n"
#else
#define WRITER ""
#endif

/* Raw bit patterns; the FP variants store binary32 values. */
static uint32_t a[ELEMENTS] ALIGNED;
static uint32_t b[ELEMENTS] ALIGNED;
static uint32_t p[ELEMENTS] ALIGNED;
static uint32_t s[ELEMENTS] ALIGNED;
/* Writer output; only stored by the war variant. */
static uint32_t w[ELEMENTS] ALIGNED;

/* Deterministic LCG; the low bits are discarded. */
static uint32_t
nextRandom(uint32_t *state)
{
    *state = *state * 1664525u + 1013904223u;
    return *state >> 8;
}

#if VARIANT_FP || VARIANT_MIXED || VARIANT_WAR
/* Bits of a float and back, without type punning through pointers. */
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
#endif

static void
initData(void)
{
    uint32_t state = 2026u;
    for (size_t i = 0; i < ELEMENTS; ++i) {
        const int32_t x = (int32_t)(nextRandom(&state) % 2000u) - 1000;
        const int32_t y = (int32_t)(nextRandom(&state) % 2000u) - 1000;
#if VARIANT_FP || VARIANT_MIXED
        a[i] = floatBits((float)x / 8.0f);
        b[i] = floatBits((float)y / 8.0f);
#elif VARIANT_WAR
        a[i] = (uint32_t)x;
        b[i] = (uint32_t)(y + 1001); /* 1..2000: nonzero divisor. */
#else
        a[i] = (uint32_t)x;
        b[i] = (uint32_t)y;
#endif
    }
}

/*
 * Strip-mined chain. Fixed registers keep the compiler from reusing a
 * source as destination, which would add a WAR and hide the RAW chain.
 */
static __attribute__((noinline)) void
runKernel(void)
{
    size_t vl;
    for (size_t n = 0; n < ELEMENTS; n += vl) {
        __asm__ volatile(
            "vsetvli %[vl], %[avl], e32, m" STRINGIFY(LMUL) ", ta, ma\n"
            "vle32.v v8, (%[a])\n"
            "vle32.v v16, (%[b])\n"
            PRODUCER
            CONSUMER
            WRITER
            "vse32.v v24, (%[p])\n"
            "vse32.v v0, (%[s])\n"
            : [vl] "=&r"(vl)
            : [avl] "r"(ELEMENTS - n), [a] "r"(&a[n]), [b] "r"(&b[n]),
              [p] "r"(&p[n]), [s] "r"(&s[n]), [w] "r"(&w[n])
            : "v0", "v8", "v16", "v24", "memory");
    }
}

/* Expected producer and consumer results of element i. */
static void
expected(size_t i, uint32_t *product, uint32_t *sum)
{
#if VARIANT_FP || VARIANT_MIXED
    const float fa = bitsFloat(a[i]);
    const float fb = bitsFloat(b[i]);
    const float fp = fa * fb;
    *product = floatBits(fp);
#if VARIANT_FP
#if DEPENDENT
    *sum = floatBits(fp + fa);
#else
    *sum = floatBits(fb + fa);
#endif
#else
#if DEPENDENT
    *sum = *product + a[i];
#else
    *sum = b[i] + a[i];
#endif
#endif
#elif VARIANT_WAR
    /* vdiv.vv: signed division rounding toward zero, as in C. */
    *product = (uint32_t)((int32_t)a[i] / (int32_t)b[i]);
#if DEPENDENT
    *sum = *product + a[i];
#else
    *sum = b[i] + a[i];
#endif
#else
    *product = a[i] * b[i];
#if DEPENDENT
    *sum = *product + a[i];
#else
    *sum = b[i] + a[i];
#endif
#endif
}

/* Prints the first mismatch of one output and returns 1, or returns 0. */
static int
checkOutput(const char *name, size_t i, uint32_t got, uint32_t want)
{
    if (got == want)
        return 0;
    printText("[chaining] FAIL: ");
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

static int
verify(void)
{
    for (size_t i = 0; i < ELEMENTS; ++i) {
        uint32_t product;
        uint32_t sum;
        expected(i, &product, &sum);
        if (checkOutput("p", i, p[i], product) ||
            checkOutput("s", i, s[i], sum)) {
            return 1;
        }
#if VARIANT_WAR
        const float fb = bitsFloat(b[i]);
        if (checkOutput("w", i, w[i], floatBits(fb + fb))) {
            return 1;
        }
#endif
    }
    return 0;
}

/* Fingerprint of both outputs, to compare modes beyond PASS. */
static void
printChecksum(void)
{
    uint64_t sum = 0;
    uint32_t xor_value = 0;
    for (size_t i = 0; i < ELEMENTS; ++i) {
        sum += (uint64_t)p[i] + s[i];
        xor_value ^= p[i] ^ s[i];
#if VARIANT_WAR
        sum += w[i];
        xor_value ^= w[i];
#endif
    }
    printText("[chaining] checksum: sum=");
    printInt((long)sum);
    printText(" xor=");
    printInt((long)xor_value);
    printText("\n");
}

int
main(void)
{
    initData();
    vpuRoiBegin();
    runKernel();
    vpuRoiEnd();

    printChecksum();
    if (verify() != 0)
        return 1;
    printText("[chaining] PASS: elements=");
    printInt(ELEMENTS);
    printText(", lmul=");
    printInt(LMUL);
    printText(DEPENDENT ? ", dependent\n" : ", independent\n");
    return 0;
}
