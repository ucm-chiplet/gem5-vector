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
 * Register and memory hazards around memory and slides, at SEW 32, m1.
 *
 * Per strip, one asm block runs these sequences in program order:
 *   1. WAW load -> ALU:   vle32.v v12; vadd.vv v12          (v12 = a + b)
 *   2. WAW ALU -> load:   vmul.vv v16; vle32.v v16          (v16 = c)
 *   3. WAW slide -> ALU:  vslide1down.vx v20; vadd.vv v20   (v20 = b + b)
 *   4. WAW ALU -> slide:  vdiv.vv v24; vslide1up.vx v24     (slide of b)
 *   5. vslide1down.vx with vd = vs2 (v28), legal in RVV 1.0
 *   6. store -> overlapping load: vdiv.vv v1, then vse32.v v1 and
 *      vle32.v v2 from the same addresses (v2 = a / b). The store's data
 *      comes from a long division, so with stores by beats (phase 4.0-D2)
 *      it leaves before its data and the load must wait for it.
 *   7. WAW in memory: two vse32.v to the same addresses; the second
 *      (v20) must remain.
 * The younger writer must win in every WAW, and every value is checked
 * against a scalar reference. b is never zero and |a| is small, so vdiv
 * has no special cases. ELEMENTS (300) gives several strips and a partial
 * last one, so the slides cross strip boundaries.
 */

#include "vpu_runtime.h"

#ifndef ELEMENTS
#define ELEMENTS 300
#endif

#define ALIGNED __attribute__((aligned(64)))
/* Outputs: sequences 1 to 6, then the memory WAW of sequence 7. */
#define OUTPUTS 7
#define SLIDE_SCALAR 0x7e57ab1e

static const char *const outputNames[OUTPUTS] = {
    "load-alu", "alu-load", "slide-alu", "alu-slide", "slide1down-vd-vs2",
    "store-load", "store-store"};

static int32_t inA[ELEMENTS] ALIGNED;
static int32_t inB[ELEMENTS] ALIGNED;
static int32_t inC[ELEMENTS] ALIGNED;
static int32_t bounce[ELEMENTS] ALIGNED;
static int32_t out[OUTPUTS][ELEMENTS] ALIGNED;
static size_t strips[ELEMENTS];
static size_t stripCount;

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
    uint32_t state = 7026u;
    for (size_t i = 0; i < ELEMENTS; ++i) {
        inA[i] = (int32_t)(nextRandom(&state) % 2000001u) - 1000000;
        const int32_t magnitude = (int32_t)(nextRandom(&state) % 1000u) + 1;
        inB[i] = (nextRandom(&state) & 1) ? magnitude : -magnitude;
        inC[i] = (int32_t)nextRandom(&state);
        bounce[i] = -1;
    }
}

/* One strip. Always inlined into runKernel(), as check_profile.py
 * requires. */
#define HAZARD_BLOCK()                                                     \
    __asm__ volatile (                                                     \
        "vsetvli %[vl], %[avl], e32, m1, tu, mu\n"                         \
        "vle32.v v4, (%[a])\n"                                             \
        "vle32.v v8, (%[b])\n"                                             \
        "vle32.v v12, (%[c])\n"                                            \
        "vadd.vv v12, v4, v8\n"                                            \
        "vmul.vv v16, v4, v8\n"                                            \
        "vle32.v v16, (%[c])\n"                                            \
        "vslide1down.vx v20, v4, %[s]\n"                                   \
        "vadd.vv v20, v8, v8\n"                                            \
        "vdiv.vv v24, v4, v8\n"                                            \
        "vslide1up.vx v24, v8, %[s]\n"                                     \
        "vadd.vv v28, v4, v8\n"                                            \
        "vslide1down.vx v28, v28, %[s]\n"                                  \
        "vdiv.vv v1, v4, v8\n"                                             \
        "vse32.v v1, (%[t])\n"                                             \
        "vle32.v v2, (%[t])\n"                                             \
        "vse32.v v12, (%[o6])\n"                                           \
        "vse32.v v20, (%[o6])\n"                                           \
        "vse32.v v12, (%[o0])\n"                                           \
        "vse32.v v16, (%[o1])\n"                                           \
        "vse32.v v20, (%[o2])\n"                                           \
        "vse32.v v24, (%[o3])\n"                                           \
        "vse32.v v28, (%[o4])\n"                                           \
        "vse32.v v2, (%[o5])\n"                                            \
        : [vl] "=&r" (vl)                                                  \
        : [avl] "r" (ELEMENTS - done), [a] "r" (&inA[done]),               \
          [b] "r" (&inB[done]), [c] "r" (&inC[done]),                      \
          [t] "r" (&bounce[done]), [s] "r" (SLIDE_SCALAR),                 \
          [o0] "r" (&out[0][done]), [o1] "r" (&out[1][done]),              \
          [o2] "r" (&out[2][done]), [o3] "r" (&out[3][done]),              \
          [o4] "r" (&out[4][done]), [o5] "r" (&out[5][done]),              \
          [o6] "r" (&out[6][done])                                         \
        : "v1", "v2", "v4", "v8", "v12", "v16", "v20", "v24", "v28",       \
          "memory")

/* Region of interest. */
static __attribute__((noinline)) void
runKernel(void)
{
    size_t vl;
    for (size_t done = 0; done < ELEMENTS; done += vl) {
        HAZARD_BLOCK();
        strips[stripCount++] = vl;
        if (vl == 0)
            break;
    }
}

/* Scalar reference of output o for element first + i of a strip of vl,
 * in uint32_t arithmetic (RVV wraps modulo 2^32). */
static int32_t
reference(unsigned o, size_t first, size_t i, size_t vl)
{
    const size_t g = first + i;
    const uint32_t a = (uint32_t)inA[g];
    const uint32_t b = (uint32_t)inB[g];
    switch (o) {
      case 0: return (int32_t)(a + b);
      case 1: return inC[g];
      case 2: return (int32_t)(b + b);
      case 3: return i == 0 ? SLIDE_SCALAR : inB[g - 1];
      case 4:
        return i + 1 == vl ? SLIDE_SCALAR
                           : (int32_t)((uint32_t)inA[g + 1] +
                                       (uint32_t)inB[g + 1]);
      case 5: return inA[g] / inB[g];
      default: return (int32_t)(b + b);
    }
}

static int
reportFailure(const char *what, size_t i, int32_t got, int32_t expected)
{
    printText("[hazards] FAIL: ");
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
    size_t first = 0;
    for (size_t s = 0; s < stripCount; ++s) {
        const size_t vl = strips[s];
        for (size_t i = 0; i < vl; ++i) {
            for (unsigned o = 0; o < OUTPUTS; ++o) {
                const int32_t expected = reference(o, first, i, vl);
                if (out[o][first + i] != expected)
                    return reportFailure(outputNames[o], first + i,
                                         out[o][first + i], expected);
            }
        }
        first += vl;
    }
    if (first != ELEMENTS)
        return reportFailure("vl total", 0, (int32_t)first, ELEMENTS);
    return 0;
}

/* Fingerprint of all outputs, to compare modes. */
static void
printChecksum(void)
{
    uint64_t sum = 0;
    uint32_t xor_value = 0;
    for (unsigned o = 0; o < OUTPUTS; ++o) {
        for (size_t i = 0; i < ELEMENTS; ++i) {
            sum += (uint64_t)(uint32_t)out[o][i] * (i % 251 + 1);
            xor_value ^= (uint32_t)out[o][i] << (i % 7);
        }
    }
    printText("[hazards] checksum: sum=");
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
    printText("[hazards] PASS: WAW with memory and slides, vslide1down "
              "with vd = vs2, store-load and store-store overlap, ");
    printInt(ELEMENTS);
    printText(" elements\n");
    return 0;
}
