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
 * Masked vector instructions: arithmetic, slides, loads and stores with
 * v0.t and the tu, mu policy, at SEW 32 with LMUL m1 and m4.
 *
 * Per LMUL and strip, one asm block loads the strip's mask bits into v0
 * (vle8.v with SEW 8), preloads every destination with "old" values and
 * executes, all masked:
 *   vadd.vv        (ALU)
 *   vmacc.vv       (integer multiply-add)
 *   vslide1up.vx   and vslide1down.vx (SlideUnit)
 *   vle32.v        (masked load over old values)
 *   vse32.v        (masked store over a sentinel in memory)
 * RVV 1.0 (edition 20240411), "Vector Masking": with mu, inactive
 * elements keep the destination's value; a masked store does not write
 * the bytes of inactive elements.
 *
 * The mask has whole bytes of zeros and ones and random bytes. ELEMENTS
 * (300) is larger than VLMAX with m1 (128 with VLEN 4096, 8 with VLEN 256)
 * and every VLMAX is a multiple of 8, so every strip starts at a mask
 * byte and the last strip is partial. run.py enables SEW 8 and m4.
 */

#include "vpu_runtime.h"

#ifndef ELEMENTS
#define ELEMENTS 300
#endif

#define ALIGNED __attribute__((aligned(64)))
#define LMULS 2
/* Outputs per LMUL: vadd, vmacc, vslide1up, vslide1down, load, store. */
#define OUTPUTS 6
#define MASK_BYTES ((ELEMENTS + 7) / 8)
#define SENTINEL 0x5eed5eedu
#define UP_SCALAR 0x12345678u
#define DOWN_SCALAR 0x0badcafeu

static const unsigned lmuls[LMULS] = {1, 4};
static const char *const outputNames[OUTPUTS] = {
    "vadd", "vmacc", "vslide1up", "vslide1down", "vle32", "vse32"};

static uint32_t inA[ELEMENTS] ALIGNED;
static uint32_t inB[ELEMENTS] ALIGNED;
static uint32_t inC[ELEMENTS] ALIGNED;
static uint32_t oldValues[ELEMENTS] ALIGNED;
static uint8_t maskBits[MASK_BYTES] ALIGNED;
static uint32_t out[LMULS][OUTPUTS][ELEMENTS] ALIGNED;
/* Strip lengths, to rebuild the slides' strip boundaries. */
static size_t strips[LMULS][ELEMENTS];
static size_t stripCount[LMULS];

/* Deterministic LCG; the low bits are discarded. */
static uint32_t
nextRandom(uint32_t *state)
{
    *state = *state * 1664525u + 1013904223u;
    return *state >> 8;
}

static int
active(size_t i)
{
    return (maskBits[i / 8] >> (i % 8)) & 1;
}

static void
initData(void)
{
    uint32_t state = 4026u;
    for (size_t i = 0; i < ELEMENTS; ++i) {
        inA[i] = nextRandom(&state) ^ (nextRandom(&state) << 16);
        inB[i] = nextRandom(&state) ^ (nextRandom(&state) << 16);
        inC[i] = nextRandom(&state) ^ (nextRandom(&state) << 16);
        oldValues[i] = 0xa0000000u + (uint32_t)i;
    }
    /* Whole bytes of zeros and ones, then random bytes. */
    for (size_t b = 0; b < MASK_BYTES; ++b) {
        if (b % 8 == 1)
            maskBits[b] = 0x00;
        else if (b % 8 == 2)
            maskBits[b] = 0xff;
        else
            maskBits[b] = (uint8_t)nextRandom(&state);
    }
    for (unsigned l = 0; l < LMULS; ++l)
        for (size_t i = 0; i < ELEMENTS; ++i)
            out[l][5][i] = SENTINEL;
}

/*
 * One strip with LMUL lmul. The registers are multiples of 4, so the same
 * block is legal with m1 and m4; v0 only holds the mask. Always inlined
 * into runKernel(), as check_profile.py requires.
 */
#define MASKED_BLOCK(lmul)                                                 \
    __asm__ volatile (                                                     \
        "vsetvli zero, %[mbytes], e8, m1, ta, ma\n"                        \
        "vle8.v v0, (%[m])\n"                                              \
        "vsetvli %[vl], %[avl], e32, m" #lmul ", tu, mu\n"                 \
        "vle32.v v4, (%[a])\n"                                             \
        "vle32.v v8, (%[b])\n"                                             \
        "vle32.v v12, (%[old])\n"                                          \
        "vle32.v v16, (%[old])\n"                                          \
        "vle32.v v20, (%[old])\n"                                          \
        "vle32.v v24, (%[old])\n"                                          \
        "vle32.v v28, (%[old])\n"                                          \
        "vadd.vv v12, v4, v8, v0.t\n"                                      \
        "vmacc.vv v16, v4, v8, v0.t\n"                                     \
        "vslide1up.vx v20, v4, %[up], v0.t\n"                              \
        "vslide1down.vx v24, v8, %[down], v0.t\n"                          \
        "vle32.v v28, (%[c]), v0.t\n"                                      \
        "vse32.v v12, (%[o5]), v0.t\n"                                     \
        "vse32.v v12, (%[o0])\n"                                           \
        "vse32.v v16, (%[o1])\n"                                           \
        "vse32.v v20, (%[o2])\n"                                           \
        "vse32.v v24, (%[o3])\n"                                           \
        "vse32.v v28, (%[o4])\n"                                           \
        : [vl] "=&r" (vl)                                                  \
        : [avl] "r" (ELEMENTS - done),                                     \
          [mbytes] "r" ((ELEMENTS - done + 7) / 8),                        \
          [m] "r" (&maskBits[done / 8]), [a] "r" (&inA[done]),             \
          [b] "r" (&inB[done]), [c] "r" (&inC[done]),                      \
          [old] "r" (&oldValues[done]), [up] "r" (UP_SCALAR),              \
          [down] "r" (DOWN_SCALAR), [o0] "r" (&out[l][0][done]),           \
          [o1] "r" (&out[l][1][done]), [o2] "r" (&out[l][2][done]),        \
          [o3] "r" (&out[l][3][done]), [o4] "r" (&out[l][4][done]),        \
          [o5] "r" (&out[l][5][done])                                      \
        : "v0", "v4", "v5", "v6", "v7", "v8", "v9", "v10", "v11", "v12",   \
          "v13", "v14", "v15", "v16", "v17", "v18", "v19", "v20", "v21",   \
          "v22", "v23", "v24", "v25", "v26", "v27", "v28", "v29", "v30",   \
          "v31", "memory")

#define RUN(lmul, l_index)                                                 \
    {                                                                      \
        const unsigned l = (l_index);                                      \
        size_t vl;                                                         \
        for (size_t done = 0; done < ELEMENTS; done += vl) {               \
            MASKED_BLOCK(lmul);                                            \
            strips[l][stripCount[l]++] = vl;                               \
            if (vl == 0)                                                   \
                break;                                                     \
        }                                                                  \
    }

/* Region of interest: m1 and then m4. */
static __attribute__((noinline)) void
runKernel(void)
{
    RUN(1, 0)
    RUN(4, 1)
}

/* Scalar reference of output o for element first + i of a strip of vl. */
static uint32_t
reference(unsigned o, size_t first, size_t i, size_t vl)
{
    const size_t g = first + i;
    if (o == 5)
        return active(g) ? inA[g] + inB[g] : SENTINEL;
    if (!active(g))
        return oldValues[g];
    switch (o) {
      case 0: return inA[g] + inB[g];
      case 1: return oldValues[g] + inA[g] * inB[g];
      case 2: return i == 0 ? UP_SCALAR : inA[g - 1];
      case 3: return i + 1 == vl ? DOWN_SCALAR : inB[g + 1];
      default: return inC[g];
    }
}

static int
reportFailure(unsigned lmul, const char *what, size_t i, uint32_t got,
              uint32_t expected)
{
    printText("[masked] FAIL: m");
    printInt(lmul);
    printText(" ");
    printText(what);
    printText("[");
    printInt((long)i);
    printText("]=");
    printInt((long)got);
    printText(", expected=");
    printInt((long)expected);
    printText("\n");
    return 1;
}

static int
verify(void)
{
    for (unsigned l = 0; l < LMULS; ++l) {
        size_t first = 0;
        for (size_t s = 0; s < stripCount[l]; ++s) {
            const size_t vl = strips[l][s];
            for (size_t i = 0; i < vl; ++i) {
                for (unsigned o = 0; o < OUTPUTS; ++o) {
                    const uint32_t expected = reference(o, first, i, vl);
                    const uint32_t got = out[l][o][first + i];
                    if (got != expected)
                        return reportFailure(lmuls[l], outputNames[o],
                                             first + i, got, expected);
                }
            }
            first += vl;
        }
        if (first != ELEMENTS)
            return reportFailure(lmuls[l], "vl total", 0, (uint32_t)first,
                                 ELEMENTS);
    }
    return 0;
}

/* Fingerprint of all outputs, to compare modes. */
static void
printChecksum(void)
{
    uint64_t sum = 0;
    uint32_t xor_value = 0;
    for (unsigned l = 0; l < LMULS; ++l) {
        for (unsigned o = 0; o < OUTPUTS; ++o) {
            for (size_t i = 0; i < ELEMENTS; ++i) {
                sum += (uint64_t)out[l][o][i] * (i % 251 + 1);
                xor_value ^= out[l][o][i] << (i % 7);
            }
        }
    }
    printText("[masked] checksum: sum=");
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
    printText("[masked] PASS: masked vadd/vmacc/vslide1up/vslide1down/"
              "vle32/vse32, m1 and m4, ");
    printInt(ELEMENTS);
    printText(" elements\n");
    return 0;
}
