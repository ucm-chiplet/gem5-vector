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
 * Scalar progress with pending vector commands (hito 3 pending item,
 * criteria 2, 4 and 7): the same vector work with its scalar work
 * outside or between the vector instructions.
 *
 * Per strip (SEW 32, m1), the vector work is
 *   vle32.v a; vle32.v b; vdiv.vv q = a / b; vadd.vx r = a + s;
 *   vse32.v q; vse32.v r
 * and the scalar work computes the strip's scalar s from the previous one
 * (s = ((s * 31 + 7) ^ k) & 1023) and advances the four pointers.
 * - INTERLEAVED=0 (consecutive): s is computed before the vector
 *   instructions, which run back to back, and the pointers advance after
 *   them.
 * - INTERLEAVED=1: s is computed while the vdiv is executing and is used
 *   by the vadd.vx that follows it, and each pointer advances right after
 *   its last vector use.
 * After each strip a scalar load reads the last element just stored by
 * vse32.v, so the CPU must wait for that vector store, and the loop
 * control depends on the vl of vsetvli. Both variants produce the same
 * outputs.
 */

#include "vpu_runtime.h"

#ifndef ELEMENTS
#define ELEMENTS 1024
#endif
#ifndef INTERLEAVED
#define INTERLEAVED 0
#endif

#define ALIGNED __attribute__((aligned(64)))
#define SEED 2026

static int32_t inA[ELEMENTS] ALIGNED;
static int32_t inB[ELEMENTS] ALIGNED;
static int32_t quotient[ELEMENTS] ALIGNED;
static int32_t shifted[ELEMENTS] ALIGNED;
static size_t strips[ELEMENTS];
static size_t stripCount;
static int64_t probe;

/* Deterministic LCG; the low bits are discarded. */
static uint32_t
nextRandom(uint32_t *state)
{
    *state = *state * 1664525u + 1013904223u;
    return *state >> 8;
}

static void
initData(void)
{
    uint32_t state = 9026u;
    for (size_t i = 0; i < ELEMENTS; ++i) {
        inA[i] = (int32_t)(nextRandom(&state) % 2000001u) - 1000000;
        const int32_t magnitude = (int32_t)(nextRandom(&state) % 1000u) + 1;
        inB[i] = (nextRandom(&state) & 1) ? magnitude : -magnitude;
    }
}

/* Scalar work: the strip's scalar and the pointer advances. */
#define NEXT_SCALAR                                                        \
    "li %[t], 31\n"                                                        \
    "mul %[s], %[s], %[t]\n"                                               \
    "addi %[s], %[s], 7\n"                                                 \
    "xor %[s], %[s], %[k]\n"                                               \
    "andi %[s], %[s], 1023\n"
#define ADVANCE(pointer)                                                   \
    "slli %[t], %[vl], 2\n"                                                \
    "add %[" #pointer "], %[" #pointer "], %[t]\n"

#if INTERLEAVED
#define STRIP_CODE                                                         \
    "vsetvli %[vl], %[avl], e32, m1, ta, ma\n"                             \
    "vle32.v v4, (%[pa])\n"                                                \
    ADVANCE(pa)                                                            \
    "vle32.v v8, (%[pb])\n"                                                \
    ADVANCE(pb)                                                            \
    "vdiv.vv v12, v4, v8\n"                                                \
    NEXT_SCALAR                                                            \
    "vadd.vx v16, v4, %[s]\n"                                              \
    "vse32.v v12, (%[pq])\n"                                               \
    ADVANCE(pq)                                                            \
    "vse32.v v16, (%[pr])\n"                                               \
    ADVANCE(pr)
#else
#define STRIP_CODE                                                         \
    NEXT_SCALAR                                                            \
    "vsetvli %[vl], %[avl], e32, m1, ta, ma\n"                             \
    "vle32.v v4, (%[pa])\n"                                                \
    "vle32.v v8, (%[pb])\n"                                                \
    "vdiv.vv v12, v4, v8\n"                                                \
    "vadd.vx v16, v4, %[s]\n"                                              \
    "vse32.v v12, (%[pq])\n"                                               \
    "vse32.v v16, (%[pr])\n"                                               \
    ADVANCE(pa)                                                            \
    ADVANCE(pb)                                                            \
    ADVANCE(pq)                                                            \
    ADVANCE(pr)
#endif

/* Region of interest. */
static __attribute__((noinline)) void
runKernel(void)
{
    const int32_t *pa = inA;
    const int32_t *pb = inB;
    int32_t *pq = quotient;
    int32_t *pr = shifted;
    long s = SEED;
    size_t vl;
    for (size_t done = 0, k = 0; done < ELEMENTS; done += vl, ++k) {
        long t;
        __asm__ volatile (STRIP_CODE
                          : [vl] "=&r" (vl), [t] "=&r" (t), [s] "+r" (s),
                            [pa] "+r" (pa), [pb] "+r" (pb), [pq] "+r" (pq),
                            [pr] "+r" (pr)
                          : [avl] "r" (ELEMENTS - done), [k] "r" (k)
                          : "v4", "v8", "v12", "v16", "memory");
        strips[stripCount++] = vl;
        if (vl == 0)
            break;
        /* Scalar load of the last element just stored by vse32.v. */
        probe += shifted[done + vl - 1];
    }
}

static int
reportFailure(const char *what, size_t i, long got, long expected)
{
    printText("[scalar_progress] FAIL: ");
    printText(what);
    printText("[");
    printInt((long)i);
    printText("]=");
    printInt(got);
    printText(", expected=");
    printInt(expected);
    printText("\n");
    return 1;
}

static int
verify(void)
{
    long s = SEED;
    int64_t expected_probe = 0;
    size_t first = 0;
    for (size_t k = 0; k < stripCount; ++k) {
        const size_t vl = strips[k];
        s = ((s * 31 + 7) ^ (long)k) & 1023;
        for (size_t i = first; i < first + vl; ++i) {
            if (quotient[i] != inA[i] / inB[i])
                return reportFailure("vdiv", i, quotient[i],
                                     inA[i] / inB[i]);
            if (shifted[i] != inA[i] + (int32_t)s)
                return reportFailure("vadd.vx", i, shifted[i],
                                     inA[i] + (int32_t)s);
        }
        first += vl;
        if (vl != 0)
            expected_probe += shifted[first - 1];
    }
    if (first != ELEMENTS)
        return reportFailure("vl total", 0, (long)first, ELEMENTS);
    if (probe != expected_probe)
        return reportFailure("scalar probe", 0, (long)probe,
                             (long)expected_probe);
    return 0;
}

/* Fingerprint of all outputs, to compare modes. */
static void
printChecksum(void)
{
    uint64_t sum = (uint64_t)probe;
    uint32_t xor_value = 0;
    for (size_t i = 0; i < ELEMENTS; ++i) {
        sum += (uint64_t)(uint32_t)quotient[i] * (i % 251 + 1);
        sum += (uint64_t)(uint32_t)shifted[i] * (i % 241 + 1);
        xor_value ^= ((uint32_t)quotient[i] ^ (uint32_t)shifted[i]) <<
                     (i % 7);
    }
    printText("[scalar_progress] checksum: sum=");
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
    printText(INTERLEAVED ? "[scalar_progress] PASS: interleaved, "
                          : "[scalar_progress] PASS: consecutive, ");
    printInt(ELEMENTS);
    printText(" elements\n");
    return 0;
}
