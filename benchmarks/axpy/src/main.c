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
 * AXPY de RiVEC (cierre del hito 3): dy[i] += a * dx[i] en binary64 con el
 * kernel de kernel.c (vsetvli, vle64.v, vfmacc.vf y vse64.v).
 *
 * Como el main.c de RiVEC/AraXL: ELEMENTS = 1024 por defecto (gen_data.py
 * de AraXL), a = 1.53, dx[i] = 1.83 y dy[i] = 2.22. La inicialización y
 * la verificación son escalares (-fno-vectorize -fno-slp-vectorize) y
 * quedan fuera de la ROI, que cubre sólo axpy_vector().
 *
 * PATTERN=ramp (opcional) varía dx e dy por elemento para que un elemento
 * mal colocado cambie el resultado; con los datos constantes de RiVEC no
 * se notaría.
 *
 * Verificación:
 * - la de RiVEC: |dy[i] - (a * dx[0] + dy[0])| <= 1e-7 con PATTERN=ara;
 * - exacta: cada dy[i] es igual bit a bit a fmadd.d(a, dx[i], dy[i]), la
 *   misma operación fusionada con un único redondeo, en el redondeo por
 *   defecto (RNE).
 * fflags se limpia antes del kernel y se lee justo después, antes de la
 * verificación, y forma parte de la huella.
 *
 * Referencia: RVV 1.0, edición 20240411, Vector Single-Width
 * Floating-Point Fused Multiply-Add Instructions.
 */

#include "axpy.h"
#include "vpu_runtime.h"

#ifndef ELEMENTS
#define ELEMENTS 1024
#endif

#define PATTERN_ARA 0
#define PATTERN_RAMP 1
#ifndef PATTERN
#define PATTERN PATTERN_ARA
#endif

static const double scalarA = 1.53;

static double dx[ELEMENTS] __attribute__((aligned(64)));
static double dy[ELEMENTS] __attribute__((aligned(64)));
static double dyInitial[ELEMENTS] __attribute__((aligned(64)));

static uint64_t
bitsOf(double value)
{
    union
    {
        double value;
        uint64_t bits;
    } convert = {.value = value};
    return convert.bits;
}

/* a * x + y con un único redondeo, como vfmacc.vf. */
static double
fusedMultiplyAdd(double a, double x, double y)
{
    double result;
    __asm__ volatile("fmadd.d %0, %1, %2, %3"
                     : "=f"(result)
                     : "f"(a), "f"(x), "f"(y));
    return result;
}

#if PATTERN == PATTERN_ARA
static double
absolute(double value)
{
    return value < 0 ? -value : value;
}
#endif

static void
initVectors(void)
{
    for (long i = 0; i < ELEMENTS; ++i) {
#if PATTERN == PATTERN_RAMP
        dx[i] = 1.83 + (double)i / 1024.0;
        dy[i] = 2.22 - (double)i / 2048.0;
#else
        dx[i] = 1.83;
        dy[i] = 2.22;
#endif
        dyInitial[i] = dy[i];
    }
}

int
main(void)
{
    initVectors();

    unsigned long flags;
    __asm__ volatile("csrw fflags, zero");
    vpuRoiBegin();
    axpy_vector(scalarA, dx, dy, ELEMENTS);
    vpuRoiEnd();
    __asm__ volatile("csrr %0, fflags" : "=r"(flags));

    /* Huella: suma y xor de los bits de dy y fflags del kernel. */
    uint64_t sum = 0;
    uint64_t xor = 0;
    long exact_errors = 0;
    long rivec_errors = 0;
#if PATTERN == PATTERN_ARA
    /* Referencia de RiVEC: todos los elementos valen lo mismo. */
    const double rivec_reference = scalarA * dx[0] + dyInitial[0];
#endif
    for (long i = 0; i < ELEMENTS; ++i) {
        const uint64_t bits = bitsOf(dy[i]);
        sum += bits;
        xor ^= bits;
        const double expected =
            fusedMultiplyAdd(scalarA, dx[i], dyInitial[i]);
        if (bits != bitsOf(expected)) {
            if (exact_errors < 8) {
                printText("[axpy] mismatch at ");
                printInt(i);
                printText("\n");
            }
            ++exact_errors;
        }
#if PATTERN == PATTERN_ARA
        if (absolute(dy[i] - rivec_reference) > 0.0000001) {
            ++rivec_errors;
        }
#endif
    }

    printText("[axpy] checksum: sum=");
    printInt((long)sum);
    printText(" xor=");
    printInt((long)xor);
    printText(" fflags=");
    printInt((long)flags);
    printText("\n");

    if (exact_errors || rivec_errors) {
        printText("[axpy] FAIL: exact_errors=");
        printInt(exact_errors);
        printText(" rivec_errors=");
        printInt(rivec_errors);
        printText("\n");
        return 1;
    }
    printText("[axpy] PASS: elements=");
    printInt(ELEMENTS);
    printText("\n");
    return 0;
}
