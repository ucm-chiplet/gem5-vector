# Benchmarks de la VPU

## Regresión de cierre del hito 2

[`run_hito2.py`](run_hito2.py) ejecuta todas las cargas siguientes en
offload (MinorCPU con VPU) y native (RVV de MinorCPU) y devuelve 0 sólo si
todas pasan. Tarda del orden de un minuto con un caso a la vez.

```bash
python3 benchmarks/run_hito2.py --help    # opciones y lista de casos
python3 benchmarks/run_hito2.py           # todos los casos
python3 benchmarks/run_hito2.py -j 4 -v   # en paralelo y con salida detallada
python3 benchmarks/run_hito2.py --only widths --only muldiv
python3 benchmarks/run_hito2.py --profile hito2  # valores anteriores a la 3.8
python3 benchmarks/run_hito2.py -j 8 --config-arg=--no-vpu-range-chaining \
    --results-tag=sin-chaining
```

Desde la fase 3.8, los valores por defecto de `riscv_vpu.py` siguen a Ara:
4 lanes, VLEN 4096, sus colas y todos los mecanismos del hito 3 activados.
`--profile hito2` recupera los anteriores; ambos se registran en
[Valores por defecto - de hito 2 a Ara][valores]. `run_hito2.py --profile`
lo pasa a offload y a native, para que ambos usen el mismo VLEN.

`--config-arg` añade una opción de `riscv_vpu.py` a todos los casos en
offload; por ejemplo, la regresión sin chaining por rangos. `--results-tag` la distingue en el nombre del directorio
(`hito2-<tag>-<fecha>`).

Un caso pasa si compila con el perfil RVV esperado, cada modo imprime
`PASS` con su verificación escalar, las huellas de ambos modos coinciden
y, en offload, la VPU completó todo lo despachado e hizo el trabajo en la
unidad esperada. En `faults` el resultado esperado es el `panic` de gem5
con el fault y el `vstart` correctos, porque en SE no hay manejador de
traps. El resultado queda en
`benchmarks/results/hito2-<fecha>/summary.md`.

| Caso | Carga | Qué comprueba |
| --- | --- | --- |
| `baseline`, `baseline-simple` | [Baseline del hito 1](baseline/README.md) | `vadd.vv` y `vadd.vx` con SEW 32 |
| `examples-int16`, `examples-fp32` | [Ejemplos al cierre](examples/README.md) | Los dos fragmentos del plan de evolución, con sus valores |
| `widths` | [Anchos y grupos](widths/README.md) | Criterios 3 y 10: suma y memoria en 22 combinaciones SEW/LMUL |
| `muldiv` | [Mul/Div/resto](muldiv/README.md) | Criterio 13: `.vv` y `.vx` en SEW 8--64, con división por cero y desbordamiento |
| `concurrency-int`, `concurrency-mixed` | [Concurrencia aritmética](concurrency/README.md) | Criterios 1 y 4: comandos a la vez, ALU y FPU juntas |
| `pathfinder` | [Pathfinder](pathfinder/README.md) | Criterio 16: carga RiVEC con sus 7 tipos RVV |
| `axpy`, `axpy-ramp` | [AXPY](axpy/README.md) | Cierre del hito 3: `vfmacc.vf` FP64 con sus 4 tipos RVV, datos de RiVEC y distintos por elemento |
| `minimum` | [Mínimo entero](minimum/README.md) | `vmin.vv` y `vminu.vv` en SEW 8--64, m1 y m4 |
| `dependencies` | [Cadenas productor--consumidor](dependencies/README.md) | Criterio 2: ningún consumidor lee una palabra antes de que su productor la escriba; sin chaining, tampoco empieza antes de que termine |
| `widths-retry` | [Anchos y grupos](widths/README.md) con `--mem-bandwidth=200MiB/s` | Criterio 11: el resultado no cambia con la memoria rechazando peticiones; exige `memory.portRetries` > 0 |
| `faults` | [Fault de página](faults/README.md) | Criterio 8: fault a mitad de `vle32`/`vse32`, con dirección y `vstart` |
| `masked` | [Instrucciones enmascaradas](masked/README.md) | Fase 4.0-E: `vadd`, `vmacc`, `vslide1up`, `vslide1down`, `vle32` y `vse32` con `v0.t` y `mu`, m1 y m4 |
| `hazards` | [Riesgos con memoria y slides](hazards/README.md) | Fase 4.0-E: WAW carga, ALU y slide en ambos sentidos, `vslide1down` con vd = vs2, carga tras un store solapado y dos stores solapados |
| `scalar-progress`, `scalar-progress-interleaved` | [Progreso escalar](scalar_progress/README.md) | Fase 4.0-E: el mismo trabajo con el escalar fuera o entre las instrucciones vectoriales; con retirada al aceptar exige escalares retiradas con la VPU activa |

Cada carga se puede ejecutar también por separado con su `run.py`.

## Micro-kernels del hito 3

No forman parte de la regresión del hito 2. Miden mecanismos del hito 3
y tienen su propio `sweep.py`.

| Carga | Qué mide |
| --- | --- |
| [Cadena productor--consumidor](chaining/README.md) | Fase 3.3-A: cuánto adelanta el chaining por rangos a un consumidor aritmético, con LMUL 1, 4 y 8 y varias configuraciones |
| [Multiplicación-acumulación](macc/README.md) | Fase 3.1-B: `vmacc` y `vfmacc` con el `vd` previo como acumulador, NaN-boxing, flags y esperas por puerto del VRF |

## Uso común

Todos los `run.py` y `sweep.py` aceptan `--help`, que explica sus
opciones con ejemplos, y `-v`/`--verbose`, que muestra mientras se
ejecuta la salida de `make`, de gem5 y del programa y, al final, las
métricas de la región del kernel. Sin `-v` sólo se imprime el resultado;
los registros completos se guardan siempre en `results/`.
`--require-nonzero=STAT` exige además que una estadística de la VPU en
la región del kernel no sea 0 en offload, por ejemplo
`--require-nonzero=memory.portRetries`.

Cada `Makefile` tiene `make help` con sus variables. `make check` compila
y comprueba con [`check_profile.py`](common/check_profile.py) que el
binario contiene exactamente los tipos RVV del kernel, todos dentro de él.

[`common/`](common/): runner y barrido compartidos (`vpu_bench.py`),
comprobación del perfil RVV (`check_profile.py`), lectura de las trazas
`VectorTimeline` y `VrfArbitration` con la regla por palabra
(`vector_trace.py`) y arranque sin libc con m5ops (`vpu_runtime.h`).

Las fuentes y los scripts se suben a Git. Los binarios y los resultados
permanecen en carpetas locales ignoradas: `*/build/`, `*/results/` y
`results/`. Cada ejecución genera su propia guía `summary.md`.

## Drain con comandos en vuelo

`riscv_vpu.py --drain-at TICK` drena todo el sistema en ese tick (el
`m5.drain()` previo a un checkpoint o a un cambio de CPU) y continúa la
simulación. Sirve para comprobar el drain con comandos vectoriales
pendientes. No escribe checkpoint: `VectorEngine` no serializa su estado.

[valores]: <../documentacion/hito3/Valores por defecto - de hito 2 a Ara.md>
