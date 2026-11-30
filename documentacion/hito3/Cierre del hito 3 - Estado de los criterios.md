# Cierre del hito 3: estado de los criterios

Estado del 30 de noviembre de 2026, al terminar la fase 3.8, sobre los
[criterios de cierre del hito 3][criterios]. Recoge, para cada criterio,
la evidencia registrada y lo que falta. Es una propuesta de veredicto para
el equipo: el cierre lo decide el equipo.

## Veredicto propuesto

El hito 3 puede cerrarse con **dos reservas**, que no requieren nuevos
mecanismos:

1. **Fase 3.7:** el equipo debe revisar los contratos de la
   [revisión de las fronteras][revision-37].
2. **Rutas sin ejecutar en SE:** la retirada de comandos cancelados tras
   un trap (M4), las interrupciones con comandos en vuelo y el error de
   acceso tardío (N9 y 3.5-C) se acreditan sólo por revisión de código.
   En SE no hay manejadores de traps, y la memoria no responde con error.

Un fallo de Minor en SE, previo a este hito, se encontró y corrigió durante
la 3.8 (sección «Hallazgos»).

## Estados

| Estado | Significado |
| --- | --- |
| Cumplido | Implementado y ejecutado desde un programa, con resultado contrastado |
| Parcial | Implementado; parte de la evidencia falta o es sólo revisión de código |
| Pendiente del equipo | Necesita una revisión o decisión del equipo |

## Estado por criterio

| # | Criterio | Estado | Evidencia |
| --- | --- | --- | --- |
| 1 | AXPY ejecuta sus 4 tipos RVV, con inicialización escalar, resultado contrastado y efectos FP | Cumplido | [`benchmarks/axpy`](../../benchmarks/axpy/README.md): `make check` comprueba los 4 tipos; offload y native dan PASS con huellas iguales, `fflags` = NX incluido, con datos de RiVEC y en rampa, en los perfiles de Ara y `hito2`. La FMA FP64 coincide bit a bit con native en 15 combinaciones de valores especiales y redondeos (prueba local) |
| 2 | Semántica del hito 2 y predicación en sus variantes | Parcial | Regresión de 15 casos en PASS en ambos perfiles. La predicación sólo tiene las pruebas locales de las 3.2-A/B/C, en 8 configuraciones; no hay casos enmascarados en la regresión |
| 3 | Chaining por rangos, también con slide productora; WAR por rangos; operandos leídos de forma independiente | Cumplido | `dependencies` con el analizador actualizado (C1): las cadenas desde memoria y slides se solapan y ninguna lectura se adelanta a su escritura. Sin chaining, Pathfinder pasa de 6026 a 7289 ciclos; sin WAR, a 6824 |
| 4 | WAW por rangos, con memoria y slides, con evidencia funcional y temporal | Parcial | Activado por defecto y ejercitado por la regresión (resultados correctos). Sin WAW, Pathfinder pasa de 6026 a 6762 ciclos y AXPY de 9892 a 10052. No hay un caso dedicado de escritores desde carga, slide y aritmética sobre el mismo `vd` |
| 5 | Varias memorias simultáneas, con capacidades separadas | Cumplido | AXPY con 4096 elementos: 1 tarea, bloque y paquete, 33116 ciclos; 2, 16812; 4 (por defecto), 9892; 8, 9716. Pathfinder: 9384, 6898, 6026 y 5952 |
| 6 | Memoria y aritmética juntas, con retirada, faults, flags, interrupciones y drain | Parcial | Solapamiento: sin `memory_compute_overlap`, AXPY pasa de 9892 a 13116 ciclos. Faults precisos (`faults`, PASS). Flags asíncronos comprobados (lectura de `fflags` que espera al `completed`). Drain con comandos en vuelo: `--drain-at` en mitad de la ROI de AXPY drena en 446 ciclos y el resultado no cambia. M4, N9 e interrupciones sin ejecutar (reserva 2) |
| 7 | Progreso escalar: Minor despacha comandos que usan resultados escalares mientras sigue un comando anterior | Cumplido | Retirada como CVA6 con Ara. Sin ella, Pathfinder pasa de 6026 a 6976 ciclos y AXPY de 9892 a 13073. Con el perfil de Ara, en la ROI de Pathfinder tiny se retiran 247 instrucciones escalares con comandos aún en la VPU (`vectorScalarOverlapInsts`); el seguimiento de 8 entradas nunca se llena. Falta la comparación consecutiva frente a intercalada propuesta, que requiere un micro-kernel nuevo |
| 8 | Contratos de las familias de los hitos 4 y 5 | Cumplido (revisión) | [Entrega al hito 4][entrega-h4], sección 2: cada familia tiene representación en la 3.1-D, la 3.2-D o la 3.6-C, o una ampliación local identificada |
| 9 | Un clúster usa interfaces que separan control global, ubicación y recursos locales | Pendiente del equipo | Tiempos idénticos con 1 y 2 grupos en la regresión, en AXPY y en Pathfinder; falta la revisión del equipo (reserva 1) |
| 10 | Ningún mecanismo global nuevo por instrucción en los hitos 4 y 5 | Cumplido (revisión) | Mismo análisis que el criterio 8 |

## Campaña ejecutada

Todo con los valores por defecto de Ara salvo donde se indica. Resultados
locales en `benchmarks/results/hito2-c4-*` y en el scratchpad de la sesión.

| Ejecución | Resultado |
| --- | --- |
| Regresión, perfil de Ara (15 casos) | PASS |
| Regresión, `--profile hito2` | PASS. Antes de la corrección de Minor, los 12 casos con ROI tenían los mismos ticks que antes del cambio de valores por defecto; con ella, 10 siguen iguales y 2 suben (`examples-int16` +1 %, Pathfinder +11 ciclos) |
| Regresiones con la corrección de Minor: perfil de Ara, `hito2` y memoria a 200 MiB/s | PASS las tres. La de memoria lenta corrompía los mensajes antes de la corrección |
| Regresión con todas las capacidades a 2 | PASS: sin bloqueos de protocolo |
| Regresión con todas las capacidades a 1 | PASS salvo el control de solapamiento de `dependencies`, esperable con un solo comando activo |
| Barrido de mecanismos en AXPY (4096, rampa) y Pathfinder tiny | 32/32 PASS; ciclos en la tabla siguiente |
| `macc` y `chaining` | PASS |

Ciclos de la ROI medidos antes de la corrección de Minor. Con ella, la ROI
puede alargarse unos pocos ciclos, porque el m5op que la cierra espera al
store buffer.

| Configuración | AXPY | Pathfinder |
| --- | --- | --- |
| Ara (por defecto) | 9892 | 6026 |
| `--profile hito2` | 100737 | 48943 |
| Sin chaining | 13116 | 7289 |
| Sin WAR por rangos | 9892 | 6824 |
| Sin WAW por rangos | 10052 | 6762 |
| Sin slides por rangos | 9892 | 7108 |
| Sin memoria y cálculo a la vez | 13116 | 7041 |
| Sin retirada temprana | 13073 | 6976 |
| Sin ventana mixta | 9900 | 6242 |
| Árbitro `round_robin` | 9892 | 6026 |
| `vmul` en la ALU | 9892 | 6026 |
| Memoria en vuelo 1 / 2 / 8 | 33116 / 16812 / 9716 | 9384 / 6898 / 5952 |
| Dos puertos por banco | 9884 | 6026 |
| Dos grupos de lanes | 9892 | 6026 |

Dos puertos por banco casi no cambian el tiempo con 8 bancos por lane:
los conflictos del hito 2 (2 bancos) eran el coste que medía el
[estudio de bancos][bancos]. El árbitro tampoco cambia el tiempo en estas
cargas.

## Hallazgos

- **Minor leía memoria en un `ecall` antes de vaciar el store buffer
  (corregido).** Un programa que escribe dígitos en la pila y llama a
  `write` podía imprimir valores viejos: `printInt(65536)` imprimía
  «6\0\0\06». Ocurría también en `7434d76f89` y con VLEN 256, así que es
  previo a la 3.8 y propio del Minor de gem5 en SE. Con memoria lenta
  (`--mem-bandwidth`) corrompía los mensajes de la regresión.
  - **Corrección** (aprobada por el usuario el 30 de noviembre de 2026):
    `Execute::mustWaitForScalarStores()` hace que las instrucciones no
    especulativas que no son CSR (`ecall`, `ebreak`, retornos de trap y
    m5ops) esperen a `lsq.storeBuffer.isDrained()`. Los CSR no esperan:
    no leen memoria.
  - **Estadística:** `storeBufferSyncWaits`.
  - **Comprobación:** `printInt` correcto en native, en offload y con
    memoria lenta.
- **`VectorEngine` no serializa su estado.** Un checkpoint termina en
  `fatal`; por eso la prueba de drain usa `--drain-at`, que drena y
  continúa sin escribir checkpoint.

## Pendientes que pasan al hito 4

- Casos enmascarados y de WAW con memoria y slides en la regresión, y el
  micro-kernel de progreso escalar intercalado (criterios 2, 4 y 7): se
  acuerdan con el equipo.
- Serialización de `VectorEngine` si se necesitan checkpoints.
- Calibración temporal frente a Ara RTL con la nueva geometría (la
  [comparación de Pathfinder][pathfinder] usaba 2 lanes y VLEN 256).

[criterios]: <../Plan de evolución - Hitos 2 a 5.md#criterios-de-cierre-del-hito-3>
[revision-37]: <Fase 3.7 - Revisión de las fronteras de clúster.md>
[entrega-h4]: <Entrega al hito 4 - Contratos y campaña.md>
[bancos]: <../hito2/Pathfinder - conflictos de bancos del VRF.md>
[pathfinder]: <../hito2/Pathfinder - comparación con Ara RTL.md>
