# Multiplicación-acumulación (`vmacc`, `vfmacc`)

Micro-kernel de la [fase 3.1-B][f31b]: las instrucciones que leen el valor
previo de `vd` como acumulador, con su tercer flujo de lectura en la lane
(`AluC`, `FpuC`). Cubre también la fila «Lectura desacoplada de
operandos» de la ficha de campaña de la [entrega al hito 3][entrega].

## Kernel

Todas las secciones usan m1 y recorren `ELEMENTS` elementos por tiras:

| Sección | Instrucciones | Qué comprueba |
| --- | --- | --- |
| Enteros | `vmacc.vv` y `vmacc.vx` con SEW 8, 16, 32 y 64 | `vd = vs1·vs2 + vd` y `x[rs1]·vs2 + vd`, SEW bits bajos; el escalar es una constante de 64 bits que la instrucción trunca a SEW |
| FP | `vfmacc.vv` y `vfmacc.vf` en binary32 | Un solo redondeo, contra `fmadd.s` escalar bit a bit |
| NaN-boxing | `vfmacc.vf` con `f[rs1] = 0x000000003fc00000` | El escalar no está NaN-boxed: RVV usa la NaN canónica y todo el resultado vale `0x7fc00000` |
| Cadena | `vmul.vv` → `vmacc.vv` | RAW sobre una fuente, encadenable con `--vpu-range-chaining` |
| WAW | dos `vmacc.vv` sobre el mismo `vd` | RAW y WAW sobre el acumulador: la segunda espera a la primera entera |

- `fflags` se borra antes del kernel y se lee justo después. Los datos FP
  son múltiplos de 1/1024 con hasta 21 bits, así que los productos se
  redondean: el programa exige NX y ningún otro flag, y la huella incluye
  `fflags` para compararla entre modos.
- Verificación escalar de todos los elementos; los enteros se calculan en
  64 bits sin signo y se truncan a SEW.
- `run.py` habilita SEW 8 y 64 y sube la ventana de Minor a 4.

Referencia: RVV 1.0, edición 20240411, *Vector Single-Width Integer
Multiply-Add Instructions*, *Vector Single-Width Floating-Point Fused
Multiply-Add Instructions* y *Vector Floating-Point Instructions*
(NaN-boxing de escalares).

## Comprobación y métricas

En offload exige trabajo de `vmacc` en la ALU (`multiplyAddElements`) o en
la FPU (`integerMultiplyAddElements`, por defecto desde la fase 3.8, como
en Ara) y de `vfmacc` en la FPU (`multiplyAdd32Elements`). Con las trazas `VectorTimeline` y
`VrfArbitration`, [`analyze.py`](analyze.py) aplica la regla por palabra
de [`common/vector_trace.py`](../common/vector_trace.py) a cada
dependencia, incluida la lectura del acumulador, y cuenta en
`offload/macc-analysis.json` los ciclos denegados por puerto del VRF.

[`sweep.py`](sweep.py) compara `base`, `q1` (una entrada por cola de
operandos), `ports2` (dos puertos por banco) y `chaining`.

## Resultados del 16 de noviembre de 2026

64 elementos, configuración por defecto. Offload y native dan la misma
huella (`fflags=1`, sólo NX) y el escalar mal NaN-boxed produce la NaN
canónica en ambos modos.

| Configuración | Ticks del kernel | Ciclos denegados `AluB` / `AluC` / `FpuB` / `FpuC` | Espera por RAW | Espera por WAW |
| --- | --- | --- | --- | --- |
| `base` | 22.729.000 | 124 / 276 / 16 / 64 | 312.000 | 160.000 |
| `q1` | 22.771.000 (+0,2 %) | 248 / 552 / 32 / 128 | 320.000 | 168.000 |
| `ports2` | 22.611.000 (−0,5 %) | 32 / 76 / 0 / 16 | 296.000 | 152.000 |
| `chaining` | 22.647.000 (−0,4 %) | 108 / 244 / 16 / 64 | 0 | 160.000 |

- El flujo del acumulador (`AluC`) es el que más espera: los tres
  operandos de una palabra caen en el mismo banco.
- El tiempo total apenas cambia porque domina la memoria, que es una
  barrera (VLSU ocupada 14,8 de 22,7 millones de ticks).
- La espera por WAW no cambia con chaining: dos `vmacc` sobre el mismo
  `vd` siguen serializados, porque WAW es conservador.

## Uso

```bash
python3 benchmarks/macc/run.py --help
python3 benchmarks/macc/run.py --config-arg=--vpu-range-chaining
python3 benchmarks/macc/sweep.py
```

[f31b]: <../../documentacion/hito3/Fase 3.1-B - Lectura del destino como acumulador.md>
[entrega]: <../../documentacion/hito2/Entrega al hito 3 - Contratos y campaña.md>
