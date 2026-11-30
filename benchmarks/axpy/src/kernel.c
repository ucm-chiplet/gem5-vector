/*************************************************************************
* Vectorized Axpy Kernel
* Author: Jesus Labarta
* Barcelona Supercomputing Center
*************************************************************************/

/*
 * Adaptación para gem5 (ver README.md y LICENSE-RIVEC). Procede de la
 * copia de RiVEC que usa AraXL para Ara (pulp-platform/AraXL `0d585c85c9`,
 * submódulo apps/riscv-vectorized-benchmark-suite `04042e9584`,
 * _axpy/src/axpy.c). Se conserva sin cambios la variante en ensamblador
 * en línea, la que se compila sin INTRINSICS: e64, m8, vle64.v,
 * vfmacc.vf y vse64.v. Se quitan los #include de libc, la versión serie y
 * la variante con intrínsecos, que no se usan.
 */

#include "axpy.h"

void axpy_vector(double a, double *dx, double *dy, int n) {
  int i;

  long gvl;
  for (i = 0; i < n;) {
    asm volatile ("vsetvli %0, %1, e64, m8, ta, ma" : "=r"(gvl) : "r"(n-i));
    asm volatile ("vle64.v v8, (%0)"::"r"(&dx[i]));
    asm volatile ("vle64.v v16, (%0)"::"r"(&dy[i]));
    asm volatile ("vfmacc.vf v16, %0, v8"::"f"(a));
    asm volatile ("vse64.v v16, (%0)"::"r"(&dy[i]));
    i += gvl;
  }
}
