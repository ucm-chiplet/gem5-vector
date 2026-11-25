# Fase 3.6-C: trabajo colectivo

Tercer paquete de la fase 3.6 del [plan de evolución][plan-36]. El 25 de
noviembre de 2026 se eligió, entre tres opciones, implementar **la
estructura sin activar ninguna instrucción** (opción B):

| Opción | Contenido | Decisión |
| --- | --- | --- |
| A | Sólo contrato documentado | Descartada: el cierre del hito 3 pide recursos de ejecución preparados para lo colectivo |
| **B** | Estructura compilada y conectada, sin instrucción que la active | **Elegida** |
| C | B más `vredsum.vs` adelantada desde la fase 5.3 | Descartada: amplía el repertorio del hito 3 más allá de AXPY |

Estado: implementado, compilado y conectado. La regresión y las pruebas
locales pasan sin cambios de tiempos. **Ningún comando crea todavía un
trabajo colectivo**, así que la unidad no se ha ejecutado. La primera
familia que la use (reducciones del hito 4, o `vcpop.m`/`vfirst.m` del 5)
aportará la evidencia de ejecución.

## Objetivo

La fase 3.6 pide definir trabajos que reúnen resultados de varias lanes:
contribuciones, estado parcial, destino final, terminación y recursos
finitos, con el algoritmo de combinación separado del transporte. El cierre
debe dejar resuelto **dónde vive el estado colectivo, quién lo libera y
cómo drena**. Los requisitos T1–T3 añaden que ese estado no viva en un
punto central fijo, para poder combinar en nodos intermedios.

Atiende O2 (combinación con recursos finitos), O3 (la forma del árbol es
sustituible por clústeres o T1) y O6 (contribuciones y esperas medidas).

## Norma

RVV 1.0, edición 20240411, sección «Vector Reduction Operations» del
[manual][manual-rvv]:

- `vd[0] = op(vs1[0], vs2[*])` sobre los elementos activos de `vs2`.
  `vs1` y `vd` sólo usan el elemento 0.
- `vstart` distinto de cero es ilegal en las reducciones.
- Con `vl = 0` no se escribe `vd`.
- Los elementos de `vd` posteriores al 0 son tail.
- `vredsum` suma módulo 2^SEW; `vredmin[u]`/`vredmax[u]` comparan con y
  sin signo.
- `vfredosum` exige el orden de los elementos; `vfredusum` admite
  cualquier agrupación.

## Referencia en Ara

En el RTL de Ara (`lane/valu.sv`, `lane/vmfpu.sv`):

1. **Dentro de la lane** (`INTRA_LANE_REDUCTION`): la ALU o la MFPU
   acumulan los elementos de su lane.
2. **Entre lanes** (`INTER_LANES_REDUCTION_TX/RX`): un árbol logarítmico
   a través de la SLDU. Combinan primero NrLanes/2 unidades, luego
   NrLanes/4…, y el resultado queda en la lane 0.
3. **Final** (`SIMD_REDUCTION`): reduce las piezas de la palabra de 64
   bits y escribe.
4. **Suma FP ordenada** (`OSUM_REDUCTION`): elemento a elemento, sin
   árbol.

## Diseño

### Descriptor

`CollectiveTask` (`common/backend_task.hh`) describe el trabajo sin
nombrar un opcode:

| Campo | Contenido |
| --- | --- |
| `operation` | Combinación: suma, mín/máx con y sin signo, suma FP, mín/máx FP, recuento, primer índice |
| `order` | `Unordered` (cualquier agrupación) o `Sequential` (orden de elementos) |
| `source` | Grupo cuyos elementos activos `[0, vl)` se combinan |
| `seed` | Grupo cuyo elemento 0 entra en la combinación (`vs1`), opcional |
| `destination` | Elemento 0 de un grupo (`vd`) o `ScalarDestination` (`x[rd]`) |
| `checkAvailability` | Comando registrado en la disponibilidad por palabras |

### CollectiveUnit

`vpu/collective/collective_unit.{hh,cc}` es una unidad global con un agente
por lane, como SlideUnit y MaskUnit:

1. **Dentro de la lane.** El agente lee en orden las palabras fuente que
   posee su lane y combina sus elementos con el parcial de la lane. La
   lane que posee `seed[0]` lo combina igual. Una lane sin elementos tiene
   el parcial vacío, que no altera la combinación.
2. **Entre lanes.** Cuando ha combinado sus palabras y las contribuciones
   de sus hijos, la lane envía su parcial a su padre por la red, con la
   clase `TransferKind::Contribution`.
3. **Final.** La raíz es la lane que posee el elemento 0 del destino
   vectorial, para escribir sin red. Si el destino es escalar, es la lane
   del elemento 0 de la fuente.
   - Destino vectorial: escribe sólo los SEW/8 bytes de `vd[0]`; el resto
     es tail y se conserva (válido con `vta=0` y `vta=1`).
   - Destino escalar: extiende el signo hasta XLEN (contrato de la 3.2-D)
     y devuelve el valor en `UnitCompletion::scalarValue`.

**Desviación respecto a Ara.** La fase local la hace el combinador del
agente, no la ALU o la MFPU de la lane. Así no se toca el pipeline de las
lanes sin una instrucción que lo ejercite. La primera familia que active
la unidad decidirá si la fase local se traslada a las FU de la lane, que es
lo que necesita la plantilla T1, con FUs compartidas.

### Forma de la combinación

`CollectiveCombinePlan` separa el algoritmo del transporte: dice a quién
envía cada lane y cuántas contribuciones espera, no cómo viajan. Numera las
lanes relativas a la raíz y forma el árbol binario de Ara: en el paso *s*,
la lane con índice relativo múltiplo impar de 2^s envía a la de índice
2^s menor. Con N no potencia de dos se omiten los hijos inexistentes.

**Recorrido en dos niveles (requisito T1–T3).** Con ocho lanes en dos
grupos de cuatro, `{0–3}` y `{4–7}`, y raíz en la lane 0:

| Paso | Envíos | Ámbito |
| --- | --- | --- |
| 1 | 1→0, 3→2, 5→4, 7→6 | Dentro de cada grupo |
| 2 | 2→0, 6→4 | Dentro de cada grupo |
| 3 | 4→0 | **Entre grupos**: un único mensaje |

Con la raíz en la lane 0 y grupos contiguos, el árbol binario ya es de dos
niveles: los pasos 1 y 2 son locales, y el 3 reúne la raíz local de cada
grupo. Con la raíz en otra lane (el elemento 0 del destino puede caer en
cualquiera), el reetiquetado mezclaría grupos. Un `CollectiveCombinePlan`
por clústeres (3.7) combinaría primero hacia una raíz local por grupo y
después entre raíces; también podría ser un anillo, como AraXL. Ese cambio
sustituye la clase del plan sin tocar CollectiveUnit, los mensajes ni la
contabilidad.

### Recursos y ciclo de vida

| Recurso | Se reserva | Se libera |
| --- | --- | --- |
| Buffer de fuente (`source_buffers_per_lane` por lane) | Al publicar la lectura | Al combinar la palabra |
| Combinador de la lane | `combine_latency` ciclos por palabra o contribución | Al pasar ese tiempo |
| Parcial de la lane | Al combinar la primera entrada | Cuando la red acepta su contribución |
| Hueco de recepción de un hijo | En la tarea, uno por hijo del plan (≤ log2 N) | Al combinar su contribución |
| La tarea | Al aceptarla; una a la vez, otra recibe `Retry` | Con el `WriteAck` de `vd[0]` o con el valor escalar |

**Progreso.** Un nodo sólo espera a sus hijos, que no dependen de él. Su
recepción está reservada desde el inicio, así que la red siempre puede
entregar. Las esperas de disponibilidad apuntan sólo a comandos anteriores.

**Drain.** La unidad está libre cuando no tiene tarea; la red, cuando no
quedan contribuciones. La tarea no termina antes de que todas las lanes
hayan combinado y enviado lo suyo: ninguna lane da por terminada la
instrucción.

**Disponibilidad.** Con `checkAvailability`, una lectura sólo se publica si
su palabra es `readable`, y la escritura final si es `writable`. El
registro del comando en `WordAvailability` lo hará `openCommandRanges`
cuando exista su payload.

### Ruta del retorno escalar

Se implementan los puntos de la [3.2-D](<Fase 3.2-D - Contrato del retorno escalar.md>)
que corresponden a la VPU:

- `UnitCompletion::scalarValue`: el valor ya adaptado, sólo con `Success`.
  El secuenciador rechaza un valor que no venga de una tarea colectiva.
- El secuenciador busca el `ScalarDestination` del comando
  (`describeOperands`) y rellena `VectorCompletion::scalarResult`.
- `CpuVectorInterface::completed` sigue rechazando un resultado escalar
  hasta que Minor lo publique al retirar (tarea N4 de la 3.5).

### Conexión

- **Secuenciador:** `CollectiveTask` entra en su variante de tareas, con su
  envío a CollectiveUnit. `makeTask` no la crea todavía.
- **VRF:** nuevo peticionario `Collective`, grupo de árbitro `collective`
  en el nivel bajo (en Ara la fase entre lanes usa la SLDU) y un puerto de
  respuesta propio en cada LRF.
- **Red:** clase `Contribution`, repartida por `EndpointDemux` al agente
  de cada lane. Las estadísticas por clase de la 3.6-B la cuentan sin
  cambios.

## Fuera de esta versión

`validateTask` rechaza con `panic`, para que una activación prematura no
pase desapercibida:

- operaciones FP y de máscara: su combinación llega con su fase (4 y 5);
- orden `Sequential` (`vfredosum`): necesita un recorrido por elementos,
  no parciales por lane, como `OSUM_REDUCTION` en Ara;
- predicación: añadiría a MaskUnit un consumidor `Collective` por canal
  directo, como la VLSU y SlideUnit;
- `vstart != 0`, ilegal en RVV para las reducciones;
- destino escalar en registro `f`.

Tampoco forman parte de este paquete: el payload de comando y la
decodificación en Minor de ninguna familia, el registro en
`openCommandRanges`, el plan por clústeres y el uso de las FU de la lane.

## Interfaces

| Cambio | Archivo |
| --- | --- |
| `CollectiveOperation`, `CollectiveOrder`, `CollectiveTask` | `common/backend_task.hh` |
| `CollectiveCombinePlan` y `CollectiveUnit` | `vpu/collective/collective_unit.{hh,cc}` (nuevos) |
| `VectorUnitClass::Collective` | `common/vector_types.hh` |
| `VrfRequesterKind::Collective` | `common/vrf_types.hh` |
| Grupo `collective` en el árbitro, nivel bajo | `vpu/register_file/vrf_port.hh`, `vrf_arbiter_policy.cc` |
| Puerto de respuesta y nombre en trazas | `vpu/register_file/lane_register_file.{hh,cc}` |
| `TransferKind::Contribution` | `common/interconnect_types.hh`, `vector_interconnect.cc`, `endpoint_demux.hh` |
| `UnitCompletion::scalarValue` | `common/unit_completion.hh` |
| Tarea, envío y resultado escalar | `frontend/ara_sequencer.{hh,cc}` |
| Construcción y conexión | `vector_engine.{hh,cc}`, `SConscript` |
| Parámetros | `common/vpu_parameters.hh`, `VectorEngine.py`, `configuration.py` |

**Parámetros nuevos** (`collective.*` con `--vpu-set`):

| Parámetro | Por defecto |
| --- | --- |
| `vrf_inputs_per_lane` | 1 |
| `source_buffers_per_lane` | 2 |
| `combine_latency` | 1 ciclo VPU |

**Estadísticas nuevas** en `collective`: `sourceReads`,
`elementsCombined`, `contributionsSent`, `contributionsReceived`,
`contributionRetries`, `combineBusyStalls`, `rangeReadStalls`,
`rangeWriteStalls`, `vectorResults` y `scalarResults`. En la red, el
subíndice `contribution` de las estadísticas `kind*`; en los LRF, el grupo
`collective` de las estadísticas por grupo.

La traza `VrfArbitration` nombra ahora `mask` y `collective`; antes
mostraba las lecturas de MaskUnit como `slide`.

## Comprobación registrada el 25 de noviembre de 2026

`scons build/RISCV/gem5.opt` compila sin errores ni warnings, y
clang-format no propone cambios.

| Ejecución | Resultado | Frente a la 3.6-B |
| --- | --- | --- |
| Regresión del hito 2, por defecto | 13/13 PASS | 28 `stats.txt` idénticos salvo las estadísticas nuevas |
| Regresión, rangos, solapamiento, 4 tareas, 4 bloques y 4 paquetes | 13/13 PASS | Idénticos salvo las nuevas |
| Lo anterior + `range_slides` | 13/13 PASS | Idénticos salvo las nuevas |
| Prueba de máscaras t1–t15, 23 configuraciones de la VPU | PASS | 24 `stats.txt` idénticos salvo las nuevas |

Las estadísticas de `collective` valen cero en todas las ejecuciones. Las
entradas nuevas del LRF no cambian el arbitraje: nunca ofrecen nada, y el
round-robin y la prioridad las saltan. La ejecución `native` (sin VPU)
sigue fallando en t6 y t15, como en las fases anteriores.

**Evidencia que falta**, al activar la primera familia:

- `vredsum.vs` en SEW 8–64 con `vl` que deje lanes sin elementos y con
  N no potencia de dos: resultado y tail de `vd` contrastados;
- `vredmin`/`vredmax` con y sin signo en los extremos de cada ancho;
- el número de contribuciones (N − 1) y la profundidad del árbol en las
  estadísticas;
- chaining desde el productor de `vs2` y hacia el consumidor de `vd`.

[plan-36]: <../Plan de evolución - Hitos 2 a 5.md#fase-36-ejecución-colectiva-e-interconexión>
[manual-rvv]: https://riscv.github.io/riscv-unified-db/manual/html/isa/isa_20240411/chapters/v-st-ext.html
