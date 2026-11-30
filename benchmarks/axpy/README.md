# AXPY para la VPU (cierre del hito 3)

Adaptación del AXPY de [RiVEC][rivec] en la versión que AraXL ejecuta en
Ara: `dy[i] += a * dx[i]` en binary64. Es la carga del cierre del hito 3
(fase 3.8 del [plan de evolución][plan]). Su kernel usa exactamente los
4 tipos RVV del [plan de benchmarks][bench]: `vsetvli`, `vle64.v`,
`vse64.v` y `vfmacc.vf`, con SEW = 64 y LMUL = m8.

`make check` compila el binario y comprueba su perfil RVV; `run.py` lo
ejecuta en gem5 con la VPU y con el RVV nativo de MinorCPU y contrasta
ambas huellas, que incluyen `fflags`.

## Procedencia

| Dato | Valor |
| --- | --- |
| Repositorio | <https://github.com/pulp-platform/AraXL>, revisión `0d585c85c9` |
| Submódulo | `apps/riscv-vectorized-benchmark-suite`, revisión `04042e9584` (fork de RiVEC para Ara) |
| Fuente adaptada | `_axpy/src/axpy.c` (variante en ensamblador, sin `INTRINSICS`) y `_axpy/src/main.c` |
| Tamaño | `n = 1024`, el valor por defecto de `_axpy/script/gen_data.py` |
| Licencia | [LICENSE-RIVEC](LICENSE-RIVEC) (Barcelona Supercomputing Center) |

El RiVEC original (`32a14ddfb9`, el de Pathfinder) sólo tiene la variante
con intrínsecos y LMUL = m1. Se usa la de AraXL porque es el código que
corre en Ara y no depende de cómo genere el compilador el bucle.

## Cambios respecto al original

- [`src/kernel.c`](src/kernel.c): `axpy_vector()` sin cambios. Se quitan
  los `#include` de libc, la versión serie y la variante con intrínsecos.
- [`src/main.c`](src/main.c): nuevo, sin libc, con
  [`vpu_runtime.h`](../common/vpu_runtime.h).
  - **Datos:** los de RiVEC (`a = 1.53`, `dx[i] = 1.83`, `dy[i] = 2.22`).
    Con `PATTERN=ramp`, distintos por elemento, para que un elemento mal
    colocado cambie el resultado.
  - **Verificación:** la de RiVEC (tolerancia 1e-7 con los datos
    constantes). Además, una comprobación exacta: cada `dy[i]` debe ser
    igual bit a bit a `fmadd.d(a, dx[i], dy[i])`, la misma operación
    fusionada.
  - **ROI y flags:** `m5_reset_stats`/`m5_dump_stats` rodean sólo
    `axpy_vector()`. `fflags` se limpia antes y se lee después del kernel.
- Compilación con `-O2 -fno-vectorize -fno-slp-vectorize`: inicialización
  y verificación escalares. Se usa `-std=gnu11` porque el kernel usa la
  palabra clave `asm`.

## Compilar y comprobar el perfil

```bash
make -C benchmarks/axpy check                    # 1024 elementos, datos de RiVEC
make -C benchmarks/axpy check ELEMENTS=4096 PATTERN=ramp
```

`check` exige que el binario tenga exactamente los 4 tipos RVV, todos en
`axpy_vector`.

## Ejecutar en gem5

```bash
python3 benchmarks/axpy/run.py                          # offload y native
python3 benchmarks/axpy/run.py --pattern ramp --elements 4096
python3 benchmarks/axpy/run.py --config-arg=--profile=hito2
```

`run.py` fija `supported_sews` y `supported_lmuls` para que el kernel
también se admita con `--profile hito2`. En offload exige elementos de FMA
binary64 en la FPU (`multiplyAdd64Elements`) y bloques en la VLSU.

## Salida esperada

Con los valores por defecto (perfil de Ara) y 1024 elementos, ambos modos
dan `sum=5787550660975911936 xor=0 fflags=1` (NX). La ROI de offload
dura unos 2500 ciclos: 8 comandos y 4 inicios encadenados (carga → FMA y
FMA → store).

[rivec]: https://github.com/RALC88/riscv-vectorized-benchmark-suite
[plan]: <../../documentacion/Plan de evolución - Hitos 2 a 5.md#fase-38-consolidación-de-la-arquitectura-y-entrega-al-hito-4>
[bench]: <../../documentacion/Plan de benchmarks.md>
