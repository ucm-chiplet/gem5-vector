# Fase 3.2-B: slides enmascaradas

Segundo paquete de la fase 3.2 del [plan de evolución][plan-32]. Forma
parte de la propuesta aprobada el 23 de noviembre de 2026 y se apoya en
la [3.2-A](<Fase 3.2-A - Unidad de máscaras y aritmética predicada.md>):
MaskUnit, cola de predicados y reglas de admisión.

Estado: implementado, compilado y ejecutado con las comprobaciones de la
última sección. Siguen pendientes la memoria (3.2-C) y el contrato del
retorno escalar (3.2-D). La fase 3.2 no está cerrada.

## Objetivo, alcance y referencia normativa

Ejecutar `vslide1up.vx` y `vslide1down.vx` con máscara, en los anchos y
grupos que ya admiten sin ella. Atiende O2 y O6: el reparto de la máscara
a la unidad global de slides se modela con recursos finitos y con
estadísticas propias.

Referencia: RVV 1.0, [manual oficial, edición 20240411][rvv]. Texto
comprobado el 23 de noviembre de 2026:

| Sección | Texto | Implementación |
| --- | --- | --- |
| *Vector Slide Instructions* | «The slide instructions may be masked, with mask element *i* controlling whether *destination* element *i* is written» | La máscara se aplica a las palabras destino; las fuentes se leen igual |
| *Vector Slide Instructions* | «The mask undisturbed/agnostic policy is followed for inactive elements» | Los inactivos se conservan con `mu` y con `ma` |
| *Vector Slide1up* | «provided that element 0 is active, otherwise the destination element update follows the current mask agnostic/undisturbed policy» | El escalar sólo se escribe si el elemento 0 está activo |
| *Vector Slide1down Instruction* | «provided that element `vl-1` is active, otherwise …» | El escalar sólo se escribe si el elemento `vl-1` está activo |
| *Vector Masking* | Destino que solapa `v0` en una instrucción enmascarada: codificación reservada | Rechazo `InvalidRegisterGroup`; Minor eleva instrucción ilegal |

*Mask Register Layout* sigue sin cita textual registrada (véase 3.2-A).
La implementación usa el bit *i* de `v0` para el elemento *i*, y la
referencia RVV nativa de gem5 da los mismos resultados en las pruebas.

## Diseño

**Entrega del predicado.** Para una slide, MaskUnit no usa la red:
entrega el predicado de cada palabra destino a SlideUnit por un canal
directo. SlideUnit es otra unidad global, como la SLDU de Ara, que recibe
la máscara directamente de la MASKU. `MaskTask::consumer` indica a quién
se entrega:

- `Lanes`: por la red a la cola de cada lane (3.2-A);
- `Slide`: por el canal directo.

Los paquetes siguen siendo `TransferKind::Predicate` con la misma
identidad: `TransferKey` = (tarea de máscara, índice de palabra destino).

**Recurso finito.** SlideUnit sólo reserva la recepción en una palabra
que ya tiene buffer de ensamblado. Los bits ocupan ese buffer, así que no
hace falta otro recurso. Si la slide aún no ha llegado, o su palabra no
tiene buffer, MaskUnit reintenta en el ciclo siguiente.

**Escritura.** Una palabra destino enmascarada se escribe cuando tiene
todas sus piezas, sus fuentes de alias leídas y además su predicado
(`predicateWriteStalls` cuenta esas esperas). Sólo habilita los bytes de
los elementos activos, incluido el del escalar. Una palabra sin elementos
activos se escribe sin bytes habilitados.

**Disponibilidad por palabras.** Las slides no se registran en ella. La
tarea de máscara lleva `checkAvailability = false`, y el scoreboard
resuelve el RAW sobre `v0` esperando al productor completo, como el resto
de riesgos de las slides. `checkAvailability` sólo vale `true` en
comandos registrados, es decir, aritméticos con riesgos por rangos.

**Progreso.** MaskUnit envía en orden de palabra destino, y SlideUnit
reserva el ensamblado en ese mismo orden. Las palabras anteriores a la
que espera su predicado ya lo recibieron, así que pueden escribirse y
liberar buffers.

Si la tarea de máscara de una slide está en cabeza mientras SlideUnit
termina una slide anterior, las tareas de máscara posteriores esperan.
Eso no puede bloquear: la slide anterior no depende de ellas.

## Interfaces y archivos

- **`common/backend_task.hh`:** `MaskTask::consumer` y
  `MaskTask::checkAvailability`.
- **`vpu/mask/mask_unit.{hh,cc}`:** `UnitReceiver`, canal directo hacia
  una unidad global, y estadística `predicatesDirect`. La consulta de
  disponibilidad depende de `checkAvailability`.
- **`vpu/slide/slide_unit.{hh,cc}`:**
  - `predicateReceiver()` y reserva ligada al ensamblado;
  - `writeEnable` por palabra destino;
  - espera del predicado antes de escribir;
  - estadísticas `predicatesReceived`, `predicateWriteStalls` e
    `inactiveElements`;
  - `scalarInsertions` sólo cuenta escalares escritos.
- **`frontend/ara_sequencer.{hh,cc}`:** tarea de máscara también para las
  slides.
- **`common/vector_support.cc`:** admite slides con `vm=0` y rechaza el
  destino `v0`.
- **`vector_engine.cc`:** conecta el canal directo MaskUnit → SlideUnit.
- Comentarios de `operand_types.hh` y `operation_traits.cc` actualizados.

Minor no cambia: ya decodificaba `vm` en las slides.

## Fuera de este paquete

- **3.2-C:** memoria enmascarada.
- **3.2-D:** contrato del retorno escalar.
- **Fase 3.6:** chaining y WAR/WAW por rangos con slides.
- Slides de distancia arbitraria y demás permutaciones (hitos 4–5).

## Comprobación registrada el 23 de noviembre de 2026

`scons build/RISCV/gem5.opt` compila sin errores ni warnings nuevos, y
clang-format no añade avisos en las líneas cambiadas.

**Regresión del hito 2:** 13/13 PASS sin rangos y con chaining+WAR+WAW.
Los `simTicks` de los 28 `stats.txt` coinciden con las ejecuciones de
referencia de la 3.2-A.

**Prueba funcional local** (scratchpad de la sesión, no añadida al
repositorio). A los casos t1–t8 de la 3.2-A se añaden:

| Caso | Contenido |
| --- | --- |
| t9 | `vslide1up.vx` e32 m1 con el elemento 0 activo (`0x5b`) e inactivo (`0xb6`) |
| t10 | `vslide1down.vx` con `vd == vs2`, e16 m4, `vl=61` |
| t11 | `vslide1down.vx` e8 m8, `vl=200`, máscara aleatoria |

PASS en las ocho configuraciones de offload de la 3.2-A, incluida la de
recursos mínimos. La referencia RVV nativa de gem5 coincide en t9–t11.
Sólo discrepa en t6 (`vstart` escrito por CSR), por el límite ya
registrado de esa referencia.

**Estadísticas:**

- Los predicados de las slides llegan todos por el canal directo
  (`mask.predicatesDirect` = `slide.predicatesReceived`).
- `slide.predicateWriteStalls` > 0.
- `scalarInsertions` sólo cuenta los escalares con elemento activo.

**Codificación reservada:** una slide enmascarada con destino `v0` produce
`IllegalInstFault` («InvalidRegisterGroup»).

Estas pruebas acreditan corrección funcional y que el recurso actúa; no
son una evaluación temporal.

[plan-32]: <../Plan de evolución - Hitos 2 a 5.md#fase-32-predicación-y-escrituras-parciales>
[rvv]: https://riscv.github.io/riscv-unified-db/manual/html/isa/isa_20240411/chapters/v-st-ext.html
