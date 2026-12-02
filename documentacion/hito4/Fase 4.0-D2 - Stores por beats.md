# Fase 4.0-D2: stores vectoriales por beats

Paquete añadido a la [fase 4.0][plan-40] después de la [4.0-D][f40d], que
dejó Pathfinder tiny fuera del criterio por la cola del store de cada fila.
La propuesta se aprobó el 2 de diciembre de 2026 con el diseño
recomendado, incluido el bus sin cabecera.

Estado: **implementado y medido.**
- Con `wt`, Pathfinder tiny pasa de 0 a 2 de 3 razones en el criterio.
- Pathfinder small y AXPY siguen cumpliéndolo.
- El error absoluto baja en todas las cargas con `wt`.
- Todo sigue desactivado por defecto hasta cerrar la 4.0.

## Problema

En Pathfinder tiny, del fin del `vadd` al fin del `vse32` que guarda su
resultado pasaban 34 / 25 / 22 / 19 ciclos con 2 / 4 / 8 / 16 lanes,
frente a 16 / 12 / 11 / 11 en Ara.
- **gem5:** el bloque de store reunía todo su dato del VRF antes de
  enviar el paquete, y después éste cruzaba el bus entero.
- **Ara:** la VSTU emite cada beat W de AXI en cuanto la lane lo tiene.

Partir el store en bloques pequeños no lo resuelve. Lo medí en la
propuesta (`Informes/Hito4/2026-12-02_Propuesta_4.0-D2_stores_por_beats.md`
del espacio de trabajo): con bloques de 64 B, el error de AXPY con 16 lanes
pasaba de +38 % a +83 %, porque cada bloque y cada paquete tienen su
propio coste.

## Restricción de gem5

`SimpleMemory` escribe el dato al recibir el paquete, y el crossbar lo
entrega en el mismo tick en que se envía, sólo con retardos anotados. No se
puede enviar un paquete cuyo dato aún no existe. Pero `Packet::writeData`
respeta los byte enables: una escritura con todos deshabilitados ocupa el
bus y la memoria sin cambiar nada.

## Diseño

| Parámetro | Por defecto | Perfil de Ara | Qué hace |
| --- | --- | --- | --- |
| `vlsu.store_beat_bytes` | 0 (desactivado) | 4·N | Bytes de un beat del puerto. Un bloque de store sale con su primer beat |
| `--vpu-bus-header-cycles` (`riscv_vpu.py`, con `--ara-memory-path`) | 1 (el de `SystemXBar`) | 0 | Ciclos de cabecera de cada paquete en el bus compartido |

El parámetro aprobado como `vlsu.store_beats` lleva el ancho del beat
(`store_beat_bytes`) en lugar de un sí o no. Así decide a la vez si se
adelanta el store y cuántos bytes forman su primer beat.

1. **VLSU.** Un bloque de store se envía al backend, sin dato
   (`deferredData`), en cuanto tiene reunidas las palabras de su primer
   beat, en orden de dirección. Sigue reuniendo. Al completar la reunión
   entrega el dato (`supplyStoreData`) y pasa a esperar a memoria. Un aviso
   de traducción puede llegarle mientras reúne.
2. **Backend.**
   - **Mientras falta el dato:** los paquetes salen igual, pero con todos
     los byte enables a cero. Ocupan el bus, la caché write-through y la
     memoria en su momento real sin escribir nada.
   - **Al llegar el dato:** lo escribe con un acceso funcional por el mismo
     puerto y con la máscara original. Ese acceso cruza
     `AraWriteThroughDCache` (`externalWrite`, que actualiza o invalida su
     copia) o, sin cachés, llega a la L1D como snoop funcional. Un
     fragmento que aún no había salido sale ya con su dato.
3. **Fin del store.** El último beat sale un ciclo después del dato. La
   transferencia reservada acaba tamaño / beat ciclos después del envío. Si
   el último beat llega más tarde, el store termina ese retraso después de
   su respuesta (`memory.storeBeatLagTicks`). Hasta entonces sigue
   pendiente:
   - para el orden de accesos solapados (3.4-C);
   - para su respuesta, aunque sea un fault o una cancelación: la VLSU sólo
     las acepta con el bloque reunido. Un bloque cancelado mientras reúne
     entrega lo reunido, y el backend no lo escribe porque esa transacción
     nunca llegó a enviarse.
4. **Bus sin cabecera.** En AXI las direcciones van por los canales AR y
   AW, así que los beats de datos no pagan cabecera. La opción sólo cambia
   `membus` con `--ara-memory-path`; el enlace de la CPU no cambia.

**Aproximación:** el paquete reserva su transferencia desde que sale. Si el
VRF produce más despacio que el bus, en AXI el canal W seguiría ocupado
hasta el último beat; aquí el bus queda libre antes, y el retraso se paga
al final como `storeBeatLagTicks`.

Estadísticas nuevas:
- `vlsu.earlyStoreRequests`;
- `memory.deferredStores`;
- `memory.deferredPackets`: paquetes que salieron sin dato;
- `memory.storeBeatLagTicks`.

## Verificación

- **Regresión del hito 2 con todo desactivado:** los 14 casos pasan con
  ticks idénticos a los de la 4.0-A desactivada.
- **Regresión con el perfil completo** (4.0-A a 4.0-D2, 4 lanes,
  `store_beat_bytes` = 16, bus sin cabecera), sin cachés y con `wt`: pasan
  los 14 casos.
  - Todos los stores salen adelantados. Algunos paquetes salen sin dato:
    109 de 225 en `widths` sin cachés, 184 de 191 en `widths-retry` con
    `wt`.
  - Se ejercitan los stores enmascarados de `widths`, los reintentos del
    puerto y el retraso del último beat (`dependencies`,
    `concurrency-mixed`).
  - `faults` sigue dando el fault y el `vstart` correctos.
- **Límite:** en ninguna prueba una carga posterior espera a un store
  solapado (`orderWaits` = 0). Esa rama, que ahora espera también al dato,
  está revisada pero no ejecutada.
- **Campaña pareada:**
  - configuración: perfil de la 4.0-D (`d256`) con tres modos:
    - `sb_h0`: stores por beats y bus sin cabecera;
    - `sb_h1`: sólo stores por beats;
    - `h0`: sólo bus sin cabecera;
  - cobertura: `wt` y `sin_caches`, cinco puntos y cinco cargas;
  - resultado: 150 ejecuciones sin errores y todos los checksums iguales a
    los de Ara.
  - Scripts y datos: `Informes/Hito4/2026-12-02_Fase_4.0-D2/` del espacio
    de trabajo (`campaign_40d2.py`, `analyze_40d2.py`, `calendar_40d2.py`,
    `resultados.json`, `calendario.json`).

## Resultados

Pathfinder tiny con `wt`, del fin del `vadd` al fin del `vse32`, en ciclos:

| Lanes | Ara | 4.0-D | 4.0-D2 |
| --- | --- | --- | --- |
| 2 | 16 | 34 | **16** |
| 4 | 12 | 25 | **17** |
| 8 | 11 | 22 | 21 |
| 16 | 11 | 19 | 19 |

Razones Δgem5/ΔAra con `wt`. Columnas: 4.0-D → `sb_h0` (`sb_h1` / `h0`):

| Carga | Punto | ΔAra | Razón |
| --- | --- | --- | --- |
| Pathfinder tiny | 2 lanes | +21,7 % | 1,37 → **1,11** (1,11 / 1,37) |
| | 8 lanes | −6,4 % | 2,04 → 1,37 (1,37 / 2,04) |
| | 16 lanes | −14,5 % | 1,43 → **1,01** (1,11 / 1,34) |
| Pathfinder small | 2 / 8 / 16 lanes, VLEN 2048 | | 0,86 / 1,00 / 0,92 / 1,19 → 0,82 / 0,88 / 0,86 / 1,07 |
| AXPY n = 8192 | 2 / 8 / 16 lanes | | 0,86 / 0,98 / 0,92 → 0,87 / 0,99 / 0,93 |

Error de ROI frente a Ara con `wt`, 4.0-D → `sb_h0`:

| Carga | 2 lanes | 4 lanes | 8 lanes | 16 lanes |
| --- | --- | --- | --- | --- |
| Pathfinder tiny | +23,9 → **+12,0 %** | +16,2 → **+9,8 %** | +7,9 → +7,0 % | +7,8 → +9,6 % |
| Pathfinder small | +1,1 → −8,3 % | +6,6 → −1,8 % | +6,7 → +3,1 % | +13,5 → +9,3 % |
| AXPY n = 8192 | +3,8 → +2,8 % | +11,7 → +9,6 % | +14,4 → +10,7 % | +38,1 → +30,7 % |

## Interpretación

- **Los stores por beats arreglan la cola del store**, que con 2 lanes ya
  es la de Ara. Son lo que mueve Pathfinder tiny y Pathfinder small; el bus
  sin cabecera apenas los cambia (`h0` = 4.0-D en tiny).
- **El bus sin cabecera es lo que mejora AXPY** (16 lanes: +38 → +30 %),
  sin cambiar sus razones. En AXPY casi todos los stores tienen ya su dato
  cuando el backend los envía (`deferredPackets` = 0 en la regresión):
  limita el caudal, no la cola.
- **Lo que queda en la cola con 4 a 16 lanes (de 5 a 8 ciclos) es fijo**:
  no depende del ancho del puerto, y corresponde a la 4.0-E.
- **Pathfinder tiny con 8 lanes** sigue en 1,37 porque Ara cambia sólo un
  6,4 %: gem5 cambia un 8,8 %, a 2,4 puntos. El criterio es muy sensible
  con cambios tan pequeños.
- **Pathfinder small con 2 lanes** queda ahora un 8 % por debajo de Ara:
  es el primer punto donde gem5 resulta más rápido que Ara. Lo revisará la
  4.0-E junto con las latencias fijas.
- **`sin_caches` no mejora en Pathfinder tiny**: su ROI lo domina la
  lectura de instrucciones sin L1I, como en la 4.0-C.

## Pendiente

- **Latencias fijas (4.0-E):** enlace de la CPU, bus compartido y memoria,
  con el eje de latencia en Ara. Cierra la fase y decide los valores por
  defecto.
- **Pruebas** del orden entre una carga y un store diferido solapados, de
  slides enmascaradas y de `vslide1down` con vd = vs2, si se piden.

[plan-40]: <../Plan de evolución - Hitos 2 a 5.md#fase-40-fidelidad-temporal-frente-a-ara>
[f40d]: <Fase 4.0-D - SlideUnit al ritmo de Ara.md>
