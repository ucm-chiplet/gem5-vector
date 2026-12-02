# Fase 4.0-D: SlideUnit al ritmo de la SLDU de Ara

Cuarto paquete de la [fase 4.0][plan-40]. La propuesta se aprobó el 2 de
diciembre de 2026 con el diseño recomendado: dos mecanismos nuevos en
`SlideUnit` y los buffers existentes con valores derivados de Ara.

Estado: **implementado y medido.** Cada slide cuesta ahora lo mismo que en
Ara (dentro del 10 %) con 2, 4, 8 y 16 lanes. Pathfinder small pasa el
criterio pareado en sus cuatro puntos. Todo sigue desactivado por defecto
hasta cerrar la 4.0.

## Problema

En el [contraste pareado][pareado], Ara tarda unos 7 + 2·w ciclos por
slide, siendo w las palabras de 64 bits por lane. gem5 tardaba entre
4,2·w y 4,7·w, y por eso exageraba el efecto de quitar lanes en
Pathfinder. El freno era una espera palabra a palabra:
- 1 buffer de fuente por lane;
- 2 buffers de ensamblado por lane, que sólo se liberan con el `WriteAck`.

## Referencia: la SLDU de Ara

`sldu.sv`, `operand_queues_stage.sv` y `operand_requester.sv` (commit
`b97e5e7dd0`):

1. **Una fila por paso.** La SLDU es una unidad central que procesa una
   fila de palabras, una por lane: los bytes [r·8·N, (r+1)·8·N) del grupo.
   Cada paso copia lo que falta para cerrar la fila fuente o la destino, la
   que antes se complete (`in_pnt`, `out_pnt`). Con un desplazamiento de
   un elemento las filas no están alineadas, y cada fila destino cuesta 2
   pasos: de ahí los 2·w ciclos.
2. **Fuentes desacopladas.** Delante de la SLDU, cada lane tiene una cola
   de operandos de 2 palabras (`DataBufDepth` = 2) y un registro de 2
   entradas (`spill_register`): unas 4 palabras fuente por lane.
3. **Resultados.** La cola de resultados tiene 2 filas
   (`ResultQueueDepth`) y cada lane añade un registro de 1 entrada
   (`stream_register`). Una fila sale de la cola cuando la lane la acepta;
   sólo la última espera a la escritura real (`final_gnt`), para no liberar
   antes de tiempo la dependencia.

## Diseño

| Parámetro (`--vpu-set`) | Por defecto | Perfil de Ara | Qué hace |
| --- | --- | --- | --- |
| `slide.row_steps` | `false` | `true` | Paso de la SLDU por filas (abajo) |
| `slide.release_on_grant` | `false` | `true` | El buffer de ensamblado se libera al conceder el LRF la escritura, no con el `WriteAck` |
| `slide.source_buffers_per_lane` | 1 | 4 | Cola de operandos (2) más registro de la SLDU (2) |
| `slide.assembly_buffers_per_lane` | 2 | 7 | Véase abajo |
| `interconnect.packets_per_destination` | 1 | 4 | Para que la red no limite lo que en Ara es una conexión directa |

1. **Pasos por fila** (`row_steps`).
   - **Plan.** Al planificar la tarea, las palabras destino se agrupan en
     filas de L·W bytes del grupo. Cada fila gasta un paso por cada fila
     fuente distinta que la alimenta, contada con las piezas del plan:
     2 si el desplazamiento no está alineado, 1 si lo está o si sólo
     lleva el escalar. Así sirve también para futuras slides de más
     elementos.
   - **Ejecución.** Las filas se forman en orden y a razón de un paso por
     ciclo de la VPU. Una fila sólo se forma cuando todas sus palabras
     tienen sus piezas y, si la slide va enmascarada, su predicado.
     Ninguna escritura de una fila se publica antes de formarla.
2. **Liberación al conceder** (`release_on_grant`). El LRF ya ha copiado el
   dato, como la lane de Ara cuando acepta la fila de la cola de resultados.
   La tarea sigue terminando con el último `WriteAck`, que hace el papel del
   `final_gnt`.
3. **Siete buffers de ensamblado.** Derivé primero 3 de Ara (2 filas de la
   cola más el registro de la lane), pero la medida quedó en 32,5 ciclos
   con 2 lanes frente a 23,5. En gem5 el ensamblado se reserva *antes* de
   leer la fuente, así que también tiene que cubrir las palabras que en Ara
   están en la ruta de fuentes: 4 + 3 = 7. Con 6 a 8 la ley ya coincide
   (tabla de abajo).

No cambian el orden de las lecturas ni la red. Tampoco la predicación, el
solapamiento de `vslide1down` con vd = vs2 ni la disponibilidad por
palabras: las tres comprobaciones se hacen antes de la del paso.

Estadísticas nuevas:
- `slide.rowSteps`: pasos de la SLDU gastados;
- `slide.rowStepWaits`: evaluaciones con una palabra completa que espera a
  que se forme su fila.

## Verificación

- **Regresión del hito 2 con todo desactivado:** los 14 casos pasan con
  ticks idénticos a los de la 4.0-A desactivada.
- **Regresión con el perfil completo** (4.0-A a 4.0-D, ruta de Ara y
  paquetes de 256 B), sin cachés y con `wt`: pasan los 14 casos. Usan
  slides `pathfinder`, `dependencies` (chaining hacia y desde la slide) y
  `examples-int16`.
- **Límite:** ninguna prueba actual tiene slides enmascaradas ni
  `vslide1down` con vd = vs2. Su lógica no cambia, pero con la 4.0-D activa
  esos dos caminos sólo están revisados, no ejecutados.
- **Ley por slide** en Pathfinder tiny (100 repeticiones, 6 200 slides; la
  ocupación `slide.busyTicks` entre 6 200, como en el informe pareado):

| Lanes | w | Ara | Sin la 4.0-D | Sólo buffers 4/3 | Sólo pasos | 4.0-D, ensamblado 3 | **4.0-D** (7) |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 2 | 8 | 23,5 | 40,0 | 26,5 | 56,0 | 32,5 | **23,0** |
| 4 | 4 | 15,5 | 21,5 | 16,5 | 28,0 | 18,0 | **15,0** |
| 8 | 2 | 12,0 | 12,5 | 10,5 | 14,5 | 12,0 | **12,0** |
| 16 | 1 | 10,0 | 10,0 | 10,0 | 10,0 | 9,0 | **9,0** |

- **Campaña pareada:** perfil de la 4.0-C con 256 B más la 4.0-D, `wt` y
  `sin_caches`, cinco puntos de lanes y VLEN y cinco cargas: 50
  ejecuciones sin errores y todos los checksums iguales a los de Ara. La
  referencia sin la 4.0-D es el modo `c256` de la campaña de la 4.0-C.
  Scripts y datos: `Informes/Hito4/2026-12-02_Fase_4.0-D/` del espacio de
  trabajo (`campaign_40d.py`, `analyze_40d.py`, `calendar_40d.py`,
  `resultados.json`, `calendario.json`).

## Resultados

Razones Δgem5/ΔAra, sin → con la 4.0-D:

| Carga | Punto | ΔAra | `wt` | `sin_caches` |
| --- | --- | --- | --- | --- |
| Pathfinder small | 2 lanes | +58,9 % | 1,44 → **0,86** | 1,42 → **0,89** |
| | 8 lanes | −30,3 % | 1,09 → **1,00** | 1,09 → **0,94** |
| | 16 lanes | −45,2 % | 1,10 → **0,92** | 1,09 → **0,91** |
| | VLEN 2048 | +33,6 % | 0,98 → **1,19** | 0,93 → **1,05** |
| Pathfinder tiny | 2 lanes | +21,7 % | 1,81 → 1,37 | 0,66 → 0,36 |
| | 8 lanes | −6,4 % | 2,75 → 2,04 | 1,12 → 1,33 |
| | 16 lanes | −14,5 % | 1,67 → 1,43 | 0,43 → 0,66 |

AXPY no usa slides y no cambia: sus razones siguen en 0,84–1,00.

ROI con `wt` frente a Ara:

| Carga | Lanes | Ara | Sin la 4.0-D | Con la 4.0-D |
| --- | --- | --- | --- | --- |
| Pathfinder small | 2 | 346 495 | +46,9 % | **+1,1 %** |
| | 4 | 217 992 | +26,4 % | **+6,6 %** |
| | 8 | 151 952 | +21,3 % | **+6,7 %** |
| | 16 | 119 440 | +16,2 % | **+13,5 %** |
| Pathfinder tiny | 2 | 469 755 | +40,4 % | +23,9 % |
| | 4 | 386 089 | +22,6 % | +16,2 % |
| | 8 | 361 286 | +7,9 % | +7,9 % |
| | 16 | 330 297 | +8,7 % | +7,8 % |

## Interpretación

- **La SlideUnit ya no es la causa.** La ley por slide coincide con la de
  Ara, y Pathfinder small cumple el criterio en sus cuatro puntos con los
  dos modelos.
- **Lo que queda en Pathfinder tiny es el store del final de la fila.** En
  el calendario medio de una fila con `wt` (ciclos desde el primer
  `vle32`), las slides terminan como en Ara: `vslide1down` en 89 frente a
  88 con 2 lanes, y en 66 frente a 67 con 4. Lo que sobra está entre el
  fin del `vadd` y el fin del `vse32`:

  | Lanes | Ara | gem5 |
  | --- | --- | --- |
  | 2 | 16 | 34 |
  | 4 | 12 | 25 |
  | 8 | 11 | 22 |
  | 16 | 11 | 19 |

  El store de una fila de Pathfinder tiny son 128 B, que caben en un solo
  paquete. En gem5 el paquete no sale hasta tener todos sus bytes, es
  decir, hasta que termina el `vadd`, y después se transfiere entero. En
  Ara los beats salen a medida que el `vadd` produce el dato. Es la
  versión del lado de los stores de la entrega por beats de la 4.0-C. Se
  nota sobre todo en tiny porque sus vectores son cortos y la fila es
  corta.
- **Las cargas tardan unos 6 ciclos fijos más** que en Ara (fin del primer
  `vle32`: 36 frente a 30 con 2 lanes, 23 frente a 16 con 16). Es el ajuste
  de latencias de la 4.0-E.
- **Pathfinder tiny `sin_caches`** sigue lejos en valor absoluto (+33 a
  +59 %) por la lectura de instrucciones sin L1I por el enlace de 8 B, como
  se vio en la 4.0-C. No se usa para la sensibilidad.

## Pendiente

- **Stores por beats:** enviar el paquete de un store vectorial cuando
  tiene sus primeros bytes y pagar el resto como `payloadDelay` según los
  va produciendo el VRF. Hace falta una propuesta propia; encaja antes de
  la 4.0-E o dentro de ella.
- **Latencias fijas (4.0-E):** enlace de la CPU, bus compartido y memoria,
  con el eje de latencia en Ara.
- **Pruebas** de slides enmascaradas y de `vslide1down` con vd = vs2, si se
  piden.
- **Valores por defecto** de la 4.0: al cerrar la fase.

[plan-40]: <../Plan de evolución - Hitos 2 a 5.md#fase-40-fidelidad-temporal-frente-a-ara>
[pareado]: <README.md#sensibilidad-pareada-con-ara>
