# Fase 3.2-A: unidad de máscaras y aritmética predicada

Primer paquete de la fase 3.2 del [plan de evolución][plan-32]. Propuesta
aprobada el 23 de noviembre de 2026 con estas decisiones:

- La fase siguiente es la 3.2, no la 3.4.
- Las máscaras viajan por `VectorInterconnect` con su propia clase de
  tráfico.
- El retorno escalar (3.2-D) se deja documentado, sin implementarlo
  todavía.
- La memoria con predicado parcial (3.2-C) usará byte enable por bloque.

Estado: implementado, compilado y ejecutado con las comprobaciones de la
última sección. Las slides (3.2-B), la memoria (3.2-C) y el contrato del
retorno escalar (3.2-D) siguen pendientes. No se declara cerrada la
fase 3.2.

## Objetivo, alcance y referencia normativa

Ejecutar con máscara (`vm=0`, `v0.t`) las operaciones aritméticas del
perfil admitido, y servir la máscara con un recurso finito y con
contrapresión, como la MASKU de Ara. Atiende O2 y O6:

- **O2:** mide la entrega de los bits de `v0` a las lanes con capacidad
  finita.
- **O6:** separa las esperas por máscara de las demás.

Cubre todas las operaciones que admite la lane:

- suma, multiplicación, división, resto y mínimo enteros, de 8 a 64 bits;
- FP32;
- `vmacc` y `vfmacc`;
- formas `.vv` y `.vx`/`.vf`.

Se mantienen los grupos, perfiles SEW/LMUL y tail de las fases anteriores.

Referencia: RVV 1.0, [manual oficial, edición 20240411][rvv], secciones
*Vector Masking*, *Prestart, Active, Inactive, Body, and Tail Element
Definitions* y *Mask Register Layout*. Reglas aplicadas:

| Regla | Texto comprobado | Implementación |
| --- | --- | --- |
| La máscara es siempre `v0` | «always supplied by vector register `v0`» | `describeOperands` declara `v0` como `Predicate` (3.1-D) |
| El destino no puede solapar `v0`, salvo máscaras y escalar de reducción | «These instruction encodings are reserved» | La admisión rechaza `InvalidRegisterGroup` y Minor eleva instrucción ilegal |
| Los inactivos no se actualizan salvo con `vma=1`, que permite unos | «do not update … unless masked agnostic» / «may be overwritten with 1s» | Se conservan con `mu` y con `ma` |
| Los inactivos no lanzan excepciones | «The inactive elements do not raise exceptions» | La FPU no los calcula ni acumula sus flags |
| Con `vstart>=vl` no se actualiza nada | «no elements are updated» | Sin tareas, como antes |
| Bit *i* de `v0` para el elemento *i* | Consulta del texto pendiente | Coincide con la referencia RVV nativa de gem5 en las pruebas t1–t5 |

Las citas se tomaron el 23 de noviembre de 2026. La sección *Mask
Register Layout* no se pudo leer en esa consulta; queda pendiente
registrar su texto.

## Diseño

```text
AraSequencer ──MaskTask (TaskId 1)──► MaskUnit ──lectura v0──► LRF dueño de v0
     │                                   │
     └──ArithmeticTask (TaskId 0)──►     └──Predicate──► red / entrega local
         TaskDistributor ──► AraLane ◄── cola de predicados de la lane
```

### MaskUnit

Es una unidad global con un agente por lane, como SlideUnit. Vive en
`vpu/mask/`, no en `future/masku`.

**Plan de una tarea:**

- Las palabras de `v0` son los bytes `[vstart/8, ceil(vl/8))`, cortados
  por el mapper.
- Cada palabra destino (cada fragmento de lane) recibe los bytes de `v0`
  con los bits de sus elementos.
- Los elementos de una palabra destino están alineados a
  `laneWordBytes/EEW`, que divide a los `8·laneWordBytes` bits de una
  palabra de `v0`. Por eso sus bits caben siempre en una sola palabra de
  `v0`.

**Transporte:**

- Los bytes de `v0` viajan sin reordenar, como `TransferKind::Predicate`,
  desde la lane que posee `v0` hasta la del destino.
- Si las dos lanes coinciden, se entregan sin pasar por la red, pero
  ocupan igualmente su entrada de cola.

**Recursos finitos:**

| Parámetro | Valor por defecto | Ciclo de vida |
| --- | --- | --- |
| `mask.vrf_inputs_per_lane` | 1 | Lectura de `v0` ofrecida hasta la concesión |
| `mask.task_entries` | 2 | Tarea aceptada hasta que salen todos sus predicados; sólo avanza la más antigua |
| `mask.v0_buffer_words` | 2 | De la publicación de la lectura hasta enviar todos los predicados de esa palabra |
| `lane.predicate_entries` | 4 | Por lane, desde la reserva en la red hasta que el fragmento toma su predicado |

**Dependencias de `v0`:**

- **Con riesgos por rangos:** antes de leer cada palabra de `v0`, la
  unidad consulta `WordAvailability::readable` en la lane que la posee
  (RAW por palabra, también entre lanes).
- **Sin rangos:** el scoreboard espera al productor completo, como con
  cualquier fuente.

### Lane

- La cola de predicados es común a ALU y FPU. Cada predicado se
  identifica por `(CommandKey, destinationRange.offset)`.
- Un fragmento enmascarado no entra en la unidad sin su predicado. Espera
  en la cabeza de su clase (`maskWaitCycles`), como en Ara, donde
  `mask_valid` es condición de emisión.
- `ExecutionBundle::active` marca los elementos activos. ALU y FPU
  saltan los inactivos: quedan a cero y no acumulan flags FP.
- El writeback sólo habilita los bytes activos. Una palabra sin elementos
  activos se escribe sin bytes habilitados (`emptyWrites`), para cerrar
  su orden WAR/WAW sin crear otra ruta.

### Disponibilidad por palabras

- Las lecturas de `v0` se declaran aparte (`expectMaskRead`) y no tienen
  palabra resultado.
- Con las dos políticas de `range_war_release`, una lectura de `v0` queda
  libre al leerse. Con `result` es una desviación documentada respecto a
  Ara: un byte de `v0` controla elementos de varias palabras destino.
- Publicar la escritura de una palabra cierra todos los bytes declarados.
  Cada comando escribe cada palabra una sola vez, y los bytes inactivos
  ya tienen su valor definitivo para ese comando.

### Progreso

MaskUnit envía a cada lane en orden de tarea y de palabra. Dentro de cada
clase de unidad, ése es el orden en que la lane consume los predicados.

Un predicado retenido en la cola pertenece a un fragmento cuyos
anteriores de la misma clase ya tienen el suyo. Las esperas de `v0` sólo
apuntan a comandos anteriores. La tarea más antigua siempre avanza,
también con una sola entrada en cada recurso (configuración `tiny` de la
comprobación).

### Secuenciador

- Un comando aritmético enmascarado con rango no vacío crea también una
  `MaskTask`, que se envía antes que la tarea de las lanes.
- El comando se cierra con las dos finalizaciones.
- La de MaskUnit puede llegar antes de que las lanes acepten su tarea.

## Interfaces y datos que cruzan entre módulos

| De → a | Dato | Identidad |
| --- | --- | --- |
| Secuenciador → MaskUnit | `MaskTask`: configuración, grupo destino y bytes, EEW | `TaskKey{cmd, 1}` |
| MaskUnit ↔ LRF | Lectura de `v0` (`VrfRequesterKind::Mask`, grupo `mask`, prioridad baja) | `VrfAccessKey`, `accessId` = palabra |
| MaskUnit → red → lane | `InterconnectPacket` con `kind = Predicate` | `TransferKey{TaskKey, palabra destino}` |
| Red → lane | `EndpointDemux` reparte por `kind` entre SlideUnit y la cola de predicados | — |
| Lane → ALU/FPU | `ExecutionBundle::active` | `LaneFragmentKey` |
| MaskUnit → secuenciador | `UnitCompletion` | `TaskKey{cmd, 1}` |

`InterconnectReceiver::reserveReception` recibe ahora también el
`TransferKind`. `InterconnectPacket::valid` exige el mismo tamaño en
fuente y destino sólo para `RegisterMove`.

## Archivos

Archivos nuevos:

- `vpu/mask/mask_unit.{hh,cc}`
- `vpu/interconnect/endpoint_demux.hh`

Archivos modificados, bajo `src/cpu/vector_engine/`:

- **Tipos comunes:** `common/backend_task.hh` (`MaskTask`,
  `MaskTaskId`), `execution_types.hh`, `interconnect_types.hh`,
  `lane_task.hh`, `vector_types.hh`, `vrf_types.hh` y `vpu_parameters.hh`.
- **Admisión:** `common/vector_support.{hh,cc}` admite `vm=0` en la
  aritmética, rechaza el solapamiento con `v0` y sigue rechazando slides
  y memoria enmascaradas.
- **Frontend:** `frontend/ara_sequencer.{hh,cc}` y
  `frontend/task_distributor.cc`.
- **Lanes:** `vpu/lanes/ara_lane.{hh,cc}`, `alu.cc` y `fpu.cc`.
- **VRF:** `vpu/register_file/word_availability.{hh,cc}`,
  `lane_register_file.{hh,cc}`, `vrf_port.hh` y
  `vrf_arbiter_policy.{hh,cc}`.
- **Red:** `vpu/interconnect/vector_interconnect.{hh,cc}` y
  `crossbar_interconnect.cc`.
- **Defensa en las unidades:** `vpu/slide/slide_unit.{hh,cc}` y
  `vpu/vlsu/ara_vlsu.cc` rechazan tareas enmascaradas.
- **Construcción:** `vector_engine.{hh,cc}`, `VectorEngine.py`,
  `configuration.py` (`MaskConfiguration`,
  `LaneConfiguration.predicate_entries`) y `SConscript`.

Minor no cambia: ya capturaba `vm`, `vta` y `vma` y convierte un rechazo
de la VPU en instrucción ilegal.

## Fuera de este paquete

- **3.2-B:** slides enmascaradas, incluida la inserción del escalar.
  Implementada después en su
  [propio paquete](<Fase 3.2-B - Slides enmascaradas.md>).
- **3.2-C:** memoria enmascarada, con byte enable por bloque, bloques sin
  elementos activos y faults sólo de elementos activos.
- **3.2-D:** contrato del retorno escalar, sólo documentado.
- **Hitos 4–5:** operaciones que producen máscaras y `ma` con unos.
- Bypass de máscara.
- Prefetch de `v0` de la tarea siguiente: hoy sólo avanza la más antigua.

## Comprobación registrada el 23 de noviembre de 2026

Base: `478759cafe` con los cambios de este paquete. `scons
build/RISCV/gem5.opt` compila sin errores ni warnings nuevos, y
clang-format no añade avisos en las líneas cambiadas.

**Regresión del hito 2** (`benchmarks/run_hito2.py -j 8`): 13/13 PASS en
tres modos. Los `simTicks` de los 28 `stats.txt` coinciden con las
ejecuciones guardadas:

| Modo | Referencia | Resultado |
| --- | --- | --- |
| Sin rangos | `hito2-f31c-alu-20261120…` | Idénticos |
| `--vpu-range-chaining` | `hito2-chaining-20261116…` | Idénticos |
| Chaining + WAR + WAW | Mismo modo antes y después del formateo final | Idénticos |

**Prueba funcional local:** un programa del scratchpad de la sesión, no
añadido al repositorio. Contrasta cada caso con una referencia escalar:

| Caso | Contenido |
| --- | --- |
| t1 | Ejemplo del plan, C=[11,9,33,9] |
| t2 | e8 m8, `vl=200`: cuatro palabras de `v0` en dos lanes |
| t3 | `vmacc.vv` e32 m2 |
| t4 | `vfdiv.vv` con divisor cero sólo en inactivos, sin DZ, más un control con DZ y `vfmacc.vf` |
| t5 | `v0` producido por `vadd.vv` (RAW) y reescrito después (WAR) |
| t6 | `vstart=3` |
| t7 | `ta, ma` |
| t8 | `vmul.vx` e16 m4 |

Las ocho configuraciones de offload dan PASS:

- por defecto;
- RAW+WAR+WAW por rangos;
- lo mismo con liberación `result`;
- `per_class` con chaining;
- recursos mínimos (`mask.task_entries=1`, `mask.v0_buffer_words=1`,
  `lane.predicate_entries=1`, con rangos);
- 4 lanes con VLEN 512;
- `integer_multiply_unit=fpu`;
- árbitro `priority`.

El modo nativo de gem5 coincide en todo salvo en t6: con `vstart`
escrito por CSR, la ejecución RVV propia de gem5 actualiza también los
elementos anteriores a `vstart`. Es un límite de esa referencia, no de la
VPU.

**Estadísticas (configuración RAW+WAR+WAW):**

- `mask.v0RangeWaitCycles` > 0 y `sequencer.chainedStarts` > 0: el RAW
  sobre `v0` se resolvió por palabra.
- `rangeWarStarts` > 0: también el WAR posterior sobre `v0`.
- `predicatesLocal` y `predicatesRemote` reparten los predicados a partes
  iguales, y aparecen `emptyWrites` y `inactiveElements`.

**Codificación reservada:** `vadd.vv v0, v1, v2, v0.t` produce
`IllegalInstFault` («VPU rejected vector command (InvalidRegisterGroup)»).

Estas pruebas acreditan corrección funcional y que los recursos actúan.
No son una evaluación temporal de la predicación. Se sugiere al equipo,
como prueba del proyecto, un micro-kernel `masking` con:

- densidades de máscara del 0, 50 y 100 %;
- LMUL 1 y 8;
- coste frente a la versión sin máscara (`maskWaitCycles`,
  `predicateRetries`, `groupGrants::mask`).

[plan-32]: <../Plan de evolución - Hitos 2 a 5.md#fase-32-predicación-y-escrituras-parciales>
[rvv]: https://riscv.github.io/riscv-unified-db/manual/html/isa/isa_20240411/chapters/v-st-ext.html
