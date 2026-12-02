# Riesgos con memoria y slides

Micro-kernel de riesgos entre registros y en memoria alrededor de las
cargas, los stores y las slides, con SEW 32 y m1. Cubre:
- **pendiente del [cierre del hito 3][cierre3]:** WAW con memoria y slides;
- **huecos de la [fase 4.0-D][f40d]:** `vslide1down` con vd = vs2;
- **huecos de la [fase 4.0-D2][f40d2]:** una carga que solapa un store
  diferido.

## Kernel

Cada tira ejecuta, en orden de programa:

| # | Secuencia | Resultado esperado |
| --- | --- | --- |
| 1 | WAW carga → ALU: `vle32.v v12`; `vadd.vv v12` | a + b |
| 2 | WAW ALU → carga: `vmul.vv v16`; `vle32.v v16` | c |
| 3 | WAW slide → ALU: `vslide1down.vx v20`; `vadd.vv v20` | b + b |
| 4 | WAW ALU → slide: `vdiv.vv v24`; `vslide1up.vx v24` | b desplazado un elemento |
| 5 | `vslide1down.vx v28, v28` (vd = vs2, permitido en RVV 1.0) | a + b desplazado |
| 6 | `vdiv.vv v1`; `vse32.v v1`; `vle32.v v2` de las mismas direcciones | a / b |
| 7 | Dos `vse32.v` a las mismas direcciones | el segundo (`v20`) |

- **Secuencia 6:** el dato del store sale de una división larga. Con
  stores por beats (fase 4.0-D2), el store sale antes que su dato, y la
  carga tiene que esperarlo.
- **Datos:** b nunca vale 0 y |a| es pequeño, así que `vdiv` no tiene
  casos especiales.
- **Tiras:** `ELEMENTS` (300) da varias tiras y una final parcial, así que
  las slides cruzan los límites de tira.

## Uso

```bash
python3 benchmarks/hazards/run.py --help
python3 benchmarks/hazards/run.py                 # ambos modos
python3 benchmarks/hazards/run.py --elements 100 -v
```

La verificación escalar exige que gane siempre el escritor más joven. El
resumen muestra:
- las esperas WAW (`sequencer.wawWaitTicks` y `rangeWawStarts`);
- las esperas de orden de memoria (`memory.orderWaits`);
- los stores adelantados y diferidos.

[cierre3]: <../../documentacion/hito3/Cierre del hito 3 - Estado de los criterios.md>
[f40d]: <../../documentacion/hito4/Fase 4.0-D - SlideUnit al ritmo de Ara.md>
[f40d2]: <../../documentacion/hito4/Fase 4.0-D2 - Stores por beats.md>
