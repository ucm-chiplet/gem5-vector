# Cadena productor--consumidor

Micro-kernel de la fila «Cadena productor--consumidor» de la ficha de
campaña de la [entrega al hito 3][entrega]: ¿empieza el consumidor antes
de terminar el productor, y cuánto se gana? Mide el chaining por rangos
de la [fase 3.3-A][f33a], desactivado por defecto en la VPU.

## Kernel

Cada tira de `vl` elementos (SEW 32, LMUL 1, 4 u 8) carga `a` y `b`,
ejecuta un productor y un consumidor, y guarda ambos resultados:

| Variante | Productor | Consumidor (`--dependent 1`) | Unidades |
| --- | --- | --- | --- |
| `int` | `vmul.vv v24, v8, v16` | `vadd.vv v0, v24, v8` | ALU → ALU |
| `fp` | `vfmul.vv v24, v8, v16` | `vfadd.vv v0, v24, v8` | FPU → FPU |
| `mixed` | `vfmul.vv v24, v8, v16` | `vadd.vv v0, v24, v8` | FPU → ALU |
| `war` | `vdiv.vv v24, v8, v16`, y después un escritor `vfadd.vv v8, v16, v16` | `vadd.vv v0, v24, v8`; el escritor sobrescribe `v8`, que lee el consumidor: WAR de la [fase 3.3-B][f33b] | ALU → ALU, escritor en la FPU |

- Con `--dependent 0` el consumidor lee `v16` en lugar de `v24`: misma
  mezcla de instrucciones, sin RAW. Es el control: lo más que el chaining
  podría acercar.
- La memoria sigue siendo una barrera en la VPU: sólo encadenan productor
  y consumidor, no las cargas ni los stores.
- Datos de un LCG escalar: enteros en [−1000, 999] y floats múltiplos de
  1/8 en [−125, 125). Verificación escalar de todos los elementos: enteros
  módulo 2^32 y binary32 bit a bit con F escalar (RNE, sin contracción).
- `run.py` sube la ventana de Minor a 4 y habilita m4 y m8
  (`supported_lmuls=0,2,3`).

Referencia: RVV 1.0, edición 20240411, *Vector Single-Width Integer Add
and Subtract*, *Vector Single-Width Integer Multiply Instructions*,
*Vector Single-Width Floating-Point Add/Subtract Instructions* y *Vector
Single-Width Floating-Point Multiply/Divide Instructions*.

## Comprobación y métricas

En offload, `run.py` activa las trazas `VectorTimeline` y
`VrfArbitration`. [`analyze.py`](analyze.py):

- Aplica las reglas por palabra de
  [`common/vector_trace.py`](../common/vector_trace.py) a cada
  dependencia: en RAW, cada lectura de un consumidor sigue a la última
  escritura de su productor en esa palabra; en WAR, cada escritura sigue
  a la última lectura del lector anterior. Son las únicas comprobaciones
  que fallan la ejecución.
- Escribe en `offload/chaining-analysis.json`, por par productor y
  consumidor (medias y totales, en ticks):

| Métrica | Definición |
| --- | --- |
| `pair_span` | Fin del consumidor menos inicio del productor: lo que acorta el chaining |
| `start_gap` | Inicio del consumidor menos inicio del productor |
| `overlap` | Tiempo con ambos activos |
| `first_result` | Primera escritura concedida al consumidor menos su inicio |
| `trio_span` (`war`) | Fin del escritor menos inicio del productor: lo que acorta el WAR por rangos |
| `writer_start_gap` (`war`) | Inicio del escritor menos inicio del consumidor |
| `writer_first_write` (`war`) | Primera escritura concedida al escritor menos su inicio; incluye su espera por palabra |

[`sweep.py`](sweep.py) ejecuta cada configuración sin y con
`--vpu-range-chaining` y escribe, además del `summary.md` común,
`chaining.md` con estas métricas y la variación de `pair_span`.
Configuraciones: `base`, `q1` (una entrada por cola de operandos),
`ports2` (dos puertos por banco), `ara` (VLEN 4096, 4 lanes, 8 bancos),
`perclass` y `perclass2` (contextos por clase de unidad, 4 + 4 y 2 + 2) y
`ara-perclass`. Con `--variant war` cada geometría (`base`, `perclass`,
`ara`) se ejecuta sin WAR por rangos y con las políticas `read` y
`result`, y `chaining.md` compara el trío con la misma configuración sin
WAR por rangos.

## Resultados del 16 de noviembre de 2026

1024 elementos, `pair_span` medio con chaining frente a sin él (todas las
ejecuciones PASS, con la regla por palabra cumplida):

| Variante | LMUL | `base` | `q1` | `ports2` | `ara` |
| --- | --- | --- | --- | --- | --- |
| `int` | 1 | −28,6 % | −27,8 % | −27,3 % | −6,8 % |
| `int` | 4 | −8,1 % | −11,1 % | −12,2 % | −1,9 % |
| `int` | 8 | −4,5 % | −6,2 % | −6,8 % | −1,0 % |
| `fp` | 1 | −23,3 % | −23,3 % | −22,0 % | −4,7 % |
| `fp` | 4 | −8,7 % | −8,7 % | −8,0 % | −1,3 % |
| `fp` | 8 | −4,7 % | −4,7 % | −4,3 % | −0,6 % |
| `mixed` | 1 | −29,7 % | −31,6 % | −28,6 % | −12,3 % |
| `mixed` | 4 | −20,2 % | −18,4 % | −23,3 % | −3,4 % |
| `mixed` | 8 | −11,2 % | −10,1 % | −12,9 % | −1,7 % |

- Con `mixed` y m8, la versión dependiente con chaining tarda lo mismo
  que el control sin dependencia (17.944.000 ticks en `base`): en esa
  configuración el chaining alcanza el límite.
- **Límite observado con grupos largos.** Con la geometría de Ara y m8 el
  consumidor empieza un ciclo después del productor, pero su primer
  resultado llega 761 ciclos después, y `rangeWaitCycles` vale 0: el
  consumidor no espera palabras, espera a entrar en la lane. El
  distribuidor envía a cada lane todos los fragmentos del productor antes
  que los del consumidor, y los cuatro contextos por lane los ocupa el
  productor. El chaining por palabras funciona, pero lo limita el orden
  de admisión por lane.
- **Admisión por clase** ([fase 3.3-A2][f33a2], ejes `perclass`,
  `perclass2` y `ara-perclass`): con FPU → ALU y m8 en la geometría de
  Ara, el primer resultado del consumidor baja de 761 a 15 ciclos y el
  tramo un 33 %. Las cadenas dentro de una misma unidad no cambian, como
  en Ara. Tabla en el documento de la fase.

## Uso

```bash
python3 benchmarks/chaining/run.py --help
python3 benchmarks/chaining/run.py --variant mixed --lmul 8 \
    --config-arg=--vpu-range-chaining
python3 benchmarks/chaining/run.py --dependent 0          # control
python3 benchmarks/chaining/sweep.py --variant fp --lmul 4
python3 benchmarks/chaining/analyze.py RUN_DIR/offload BINARIO.disasm
```

[entrega]: <../../documentacion/hito2/Entrega al hito 3 - Contratos y campaña.md>
[f33a]: <../../documentacion/hito3/Fase 3.3-A - Chaining aritmético por palabras.md>
[f33a2]: <../../documentacion/hito3/Fase 3.3-A2 - Admisión por clase de unidad.md>
[f33b]: <../../documentacion/hito3/Fase 3.3-B - WAR por rangos.md>
