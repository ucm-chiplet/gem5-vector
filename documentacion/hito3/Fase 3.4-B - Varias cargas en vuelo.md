# Fase 3.4-B: varias cargas en vuelo

Segundo paquete de la fase 3.4 del [plan de evolución][plan-34], dentro de
la propuesta aprobada el 23 de noviembre de 2026 (véase la
[3.4-A](<Fase 3.4-A - Varios bloques y paquetes en vuelo.md>)). Minor no se
modifica; sus tareas están en
[Pendientes de Minor - Fase 3.4](<Pendientes de Minor - Fase 3.4.md>).

Estado: implementado y compilado en la VPU. La regresión y las pruebas
locales pasan con varias tareas habilitadas, pero **la concurrencia entre
instrucciones no se ha ejecutado**: Minor todavía envía un único comando
de memoria cada vez (tareas M1–M4 de los pendientes). La fase 3.4 no está
cerrada.

## Objetivo y alcance

Permitir que la VPU tenga varias instrucciones de carga en vuelo a la vez,
con faults precisos, y definir qué ocurre con los comandos posteriores a
un fault. Atiende O2 y O6.

| Capacidad | Parámetro | Valor por defecto |
| --- | --- | --- |
| Instrucciones de memoria aceptadas por la VLSU | `vlsu.task_entries` (`memory_task_entries`, nuevo) | 1 |
| Bloques en vuelo, comunes a todas las tareas | `vlsu.active_blocks` | 1 |
| Paquetes físicos en vuelo | `memory.max_outstanding_packets` | 1 |

Los stores siguen sin convivir con otras instrucciones de memoria hasta la
3.4-C. La memoria sigue sin convivir con aritmética ni slides hasta la 3.5.

## Diseño

### Secuenciador

- **Barrera de memoria:** separa memoria de no memoria. Varias cargas
  pueden estar activas a la vez; la VLSU limita cuántas acepta con
  `Retry`. Un store sigue empezando solo.
- **Al cerrar un comando con `MemoryFault`**, ningún comando posterior
  puede tener efectos:
  - los activos cuya tarea ya aceptó la VLSU los cancela ella;
  - los que no la entregaron se cierran aquí, sin tareas;
  - si su tarea de máscara ya está en MaskUnit, la tarea se entrega
    marcada (`MemoryTask::cancelled`) para que la VLSU descarte sus
    predicados;
  - los que esperan en la cola se cierran sin empezar (`pendingKeys()` de
    `CommandQueue`), sin reserva en el scoreboard;
  - todos terminan con `CompletionStatus::Cancelled` (estadística
    `cancelledCommands`).
- **Orden de llegada:** la cancelación de la VLSU puede llegar antes de
  que el secuenciador cierre el fault anterior; se acepta igual.

### VLSU

- **Varias tareas:** acepta hasta `task_entries` tareas, en orden de
  programa. Hasta la 3.4-C exige que todas las que conviven sean cargas.
- **Planificación en orden**, como el addrgen de Ara: sólo la tarea más
  antigua con elementos pendientes forma bloques. Los bloques de varias
  tareas pueden estar en vuelo a la vez, con la capacidad de bloques
  común, y se entregan al backend en orden de programa.
- **Precisión:** el backend traduce en ese orden, así que una carga joven
  sólo traduce cuando las anteriores ya no pueden fallar por traducción.
  Por eso puede escribir el VRF y terminar antes que una anterior.
- **Dependencias entre cargas:** las de registro (dos cargas al mismo
  `vd`) siguen resueltas por el scoreboard.
- **Fault de una tarea:** se cancelan sus bloques posteriores y las tareas
  más jóvenes. Los bloques ya entregados vuelven `Cancelled` del backend,
  que cancela todo lo posterior al fault sin distinguir tarea; los demás
  se descartan. Una tarea aceptada mientras otra tiene un fault abierto, o
  marcada por el secuenciador, nace cancelada.
- **Cierre de una tarea cancelada:** cuando ya no tiene bloques y ha
  recibido y descartado todos sus predicados. Responde `Cancelled`
  (estadística `cancelledTasks`).
- **Predicados (3.2-C):** cada tarea guarda los suyos, y la capacidad
  `predicate_entries` es común. MaskUnit los entrega en orden de comando y
  la tarea que planifica ya recibió todos los suyos antes que las
  siguientes, así que la cola no puede retener el predicado que falta.
- **Cierre en cualquier orden:** las tareas terminadas se sacan de la
  lista antes de notificar.
- **Estadística:** `peakTasks`.

## Interfaces

| Cambio | Archivo |
| --- | --- |
| `UnitCompletionStatus::Cancelled` | `common/unit_completion.hh` |
| `MemoryTask::cancelled` | `common/backend_task.hh` |
| `VlsuParameters::taskEntries` | `common/vpu_parameters.hh`, `VectorEngine.py`, `configuration.py`, `vector_engine.cc` |
| `CommandQueue::pendingKeys()` | `frontend/command_queue.{hh,cc}` |
| Barrera, cancelación y estado `cancelled`/`reserved` | `frontend/ara_sequencer.{hh,cc}` |
| `CpuVectorInterface::completed` acepta `Cancelled` sin fault, flags ni `vstart` | `interface/cpu_vector_interface.cc` |
| Lista de tareas, planificador en orden, cancelación entre tareas | `vpu/vlsu/ara_vlsu.{hh,cc}` |

## Fuera de este paquete

- **3.4-C:** stores junto a otras instrucciones de memoria, con
  comparación de rangos físicos.
- **3.5:** memoria con aritmética y retención.
- **Tareas de Minor M1–M5:** sin ellas, lo nuevo de este paquete no se
  ejecuta desde un programa.

## Comprobación registrada el 23 de noviembre de 2026

`scons build/RISCV/gem5.opt` compila sin errores ni warnings nuevos, y
clang-format no añade avisos en las líneas cambiadas.

**Regresión del hito 2:**

| Configuración | Resultado | Tiempos |
| --- | --- | --- |
| Por defecto | 13/13 PASS | 28 `stats.txt` idénticos a `hito2-f31c-alu-20261120…` |
| Chaining + WAR + WAW | 13/13 PASS | Idénticos a la referencia de la 3.2-A |
| 4 tareas, 4 bloques, 4 paquetes | 13/13 PASS | Idénticos a los de la 3.4-A con 4 bloques y 4 paquetes |

La igualdad de la última fila es la esperada: con Minor sin cambios no
llegan dos cargas a la vez, así que estas ejecuciones no prueban la
convivencia de tareas.

**Pruebas locales** (scratchpad):

- Prueba de máscaras t1–t15: PASS en 12 configuraciones, incluida
  `task_entries=4`.
- Faults en carga y store, enmascarados y e8 m8, con 4 tareas, 4 bloques
  y 4 paquetes: fault en `element=5` y `element=64` respectivamente.

**Evidencia que falta**, una vez completadas las tareas M1–M4 de Minor:

- dos cargas independientes solapadas en el tiempo (el ejemplo del plan
  con `vle32 v1`, `vle32 v2`);
- una carga joven que termina antes que la anterior;
- un fault en la primera de dos cargas, con la segunda `Cancelled` y su
  `vd` sin cambios.

[plan-34]: <../Plan de evolución - Hitos 2 a 5.md#fase-34-varias-instrucciones-de-memoria-en-vuelo>
