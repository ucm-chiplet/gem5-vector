# Fase 3.4-A: varios bloques y paquetes en vuelo

Primer paquete de la fase 3.4 del [plan de evolución][plan-34]. La
propuesta se aprobó el 23 de noviembre de 2026 con estas decisiones:

- Paquetes A → B → C.
- La preparación de varios puertos (antigua 3.4-D) se aplaza con el resto
  de lo relativo a T1–T3; ahora se trabaja sobre Ara.
- `panic` ante errores de acceso imprecisos, con su retirada documentada
  como tarea de la 3.5.
- Capacidades por defecto a 1 hasta el final de la fase 3.
- Minor no se modifica: sus tareas quedan en
  [Pendientes de Minor - Fase 3.4](<Pendientes de Minor - Fase 3.4.md>).

Estado: implementado, compilado y ejecutado con las comprobaciones de la
última sección. La fase 3.4 no está cerrada: falta la concurrencia entre
instrucciones (3.4-B y 3.4-C).

## Objetivo y alcance

Desacoplar dentro de la VLSU y del backend la generación de direcciones,
la traducción, el acceso a memoria y el reparto en el VRF. Así varios
bloques de una misma instrucción pueden estar en vuelo a la vez, con dos
capacidades independientes:

- **Bloques activos** (`vlsu.active_blocks`): desde la planificación
  hasta el cierre, cada uno con su buffer de `max_block_bytes`.
- **Paquetes físicos sin respuesta** (`memory.max_outstanding_packets`).

Es la base de 3.4-B/C: el plan advierte que dividir una sola instrucción
en paquetes concurrentes no basta para su cierre.

Atiende O2 (capacidades finitas de memoria y orden) y O6. Con ambas
capacidades a 1, el recorrido es el del hito 2, evento a evento.

## Diseño

### VLSU

- **Bloques en vuelo:** la tarea guarda hasta `active_blocks` bloques,
  cada uno con su fase: reunir datos del VRF, enviar a memoria, esperar,
  repartir la carga y cerrar. Mientras un bloque espera a memoria, otro
  puede reunir datos o repartir una carga.
- **Orden de planificación:** los bloques se planifican y se entregan al
  backend en orden creciente de elementos. Un `Retry` del backend retiene
  los posteriores.
- **Avance de `nextElement`:** avanza al planificar, no al cerrar, porque
  los bloques son disjuntos. La cola de predicados de la 3.2-C se libera
  también al planificar.
- **Un evento por paso:** cada bloque da como mucho un paso por evento, y
  la capacidad se mide al empezar el evento. Así, cerrar un bloque y
  planificar el siguiente siguen ocurriendo en eventos distintos, como en
  el hito 2.
- **Puertos del VRF:** recorren las ofertas de todos los bloques en orden.
  `accessId` y `requestId` siguen siendo únicos en la tarea.

### Backend de memoria

- **Capacidades:** acepta hasta `transactionEntries` bloques lógicos (igual
  a `active_blocks`) y mantiene hasta `max_outstanding_packets` paquetes en
  vuelo entre todos.
- **Traducción en orden**, una cada vez, como el generador de direcciones
  de Ara. Un bloque sólo se envía con todos sus fragmentos traducidos.
- **Envíos:** los fragmentos de un bloque salen de uno en uno, y varios
  bloques pueden tener su paquete en vuelo.
- **Por evento:** respuestas terminales, una traducción y un envío. Un
  bloque que empieza a traducir no envía en el mismo evento, aunque la MMU
  responda al instante.
- **Reintentos del puerto:** un paquete rechazado bloquea nuevos envíos
  hasta `recvReqRetry` y se reintenta antes que ningún otro. Si su bloque
  se cancela, el paquete se libera, pero se sigue esperando el aviso del
  puerto.
- **Respuestas desordenadas:** cada respuesta se asocia por
  `ReturnState`. Las respuestas a la VLSU se emiten después de sacar de la
  cola las transacciones terminadas, para que un callback no invalide el
  recorrido.

### Faults precisos

- **Fault de traducción** en un bloque:
  - ningún bloque posterior se ha traducido, porque se traduce en orden;
  - al emitir el `Fault`, los posteriores ya aceptados vuelven
    `MemoryResponseStatus::Cancelled` (nuevo) sin traducir ni enviar nada;
  - la VLSU descarta los que aún no había entregado;
  - los bloques anteriores terminan con sus efectos, que RVV permite para
    los elementos anteriores al fault;
  - la tarea termina con el fault cuando sólo queda el bloque que falló.
- **Error de acceso** (`isError`), que llega con la respuesta del paquete:
  - si ningún bloque posterior ha enviado un paquete, se trata como un
    fault preciso;
  - si alguno lo ha enviado, su efecto no se puede deshacer y el modelo
    termina con un `panic` explícito («Imprecise vector memory access
    error … pending phase 3.5»).
  - En SE con SimpleMemory estos errores no se producen. **Tarea de la
    3.5:** sustituir este `panic` por la retención o recuperación que se
    elija allí (véase el plan).

## Archivos

- **`vpu/vlsu/ara_vlsu.{hh,cc}`:**
  - lista de bloques con fase propia y cancelación;
  - ofertas al VRF de todos los bloques;
  - `stepBlock`, `canPlan`, `canFinish` y `cancelAfterFault`.
- **`vpu/vlsu/vector_memory_backend.{hh,cc}`:**
  - varias transacciones con traducción en orden y varios paquetes;
  - cancelación y `panic` de error impreciso;
  - estadísticas `cancelledRequests`, `peakPacketsInFlight` y
    `peakTransactions`.
- **`common/memory_types.hh`:** `MemoryResponseStatus::Cancelled`.
- **`common/vpu_parameters.hh`:** `MemoryBackendParameters::transactionEntries`.
- **`vector_engine.cc`:** permite `active_blocks` y
  `max_outstanding_packets` mayores que 1, e iguala las transacciones del
  backend a los bloques activos.
- **`VectorEngine.py`, `configuration.py`:** descripción de los
  parámetros.

Minor no cambia.

## Fuera de este paquete

- **3.4-B:** varios comandos de carga en vuelo.
- **3.4-C:** stores y orden load/store entre instrucciones.
- **3.5:** memoria junto a aritmética y chaining.
- **Aplazados:** varios puertos y memorias de primer nivel, junto con el
  resto de T1–T3.
- **Al final de la fase 3:** los nuevos valores por defecto.

## Comprobación registrada el 23 de noviembre de 2026

`scons build/RISCV/gem5.opt` compila sin errores ni warnings nuevos, y
clang-format no añade avisos en las líneas cambiadas.

**Regresión del hito 2:**

| Configuración | Resultado | Tiempos |
| --- | --- | --- |
| Por defecto (1 bloque, 1 paquete) | 13/13 PASS | `simTicks` de los 28 `stats.txt` idénticos a `hito2-f31c-alu-20261120…` |
| Chaining + WAR + WAW | 13/13 PASS | Idénticos a la referencia de la 3.2-A |
| 4 bloques y 4 paquetes | 13/13 PASS, incluidos `faults` y `widths-retry` | Véase la tabla siguiente |

Con 4 bloques y 4 paquetes, los casos con memoria se aceleran:

| Caso | Por defecto (ticks) | 4 bloques, 4 paquetes | Picos de paquetes / bloques |
| --- | --- | --- | --- |
| `widths` | 299.216.000 | 240.599.000 (−19,6 %) | 4 / 4 |
| `minimum` | 44.381.000 | 34.378.000 (−22,5 %) | 3 / 3 |
| `pathfinder` | 48.943.000 | 43.166.000 (−11,8 %) | 2 / 2 |
| `dependencies` | 9.058.000 | 8.541.000 | 2 / 2 |

Los casos sin varios bloques por instrucción no cambian. Estas
diferencias muestran que el mecanismo actúa; no son una evaluación
temporal de la configuración.

**Faults** (programas locales del scratchpad), con 1 y con 4
bloques/paquetes:

- Carga y store enmascarados de la 3.2-C: fault en `element=5`,
  `vstart=5`, `vaddr=0x40001004`.
- Carga y store e8 m8 con `vl=200` que empiezan 64 bytes antes de una
  página sin mapear: fault en `element=64`, `vstart=64`, `vaddr=0x40001000`.
  Con 4 bloques, los posteriores al que falla ya están entregados y se
  cancelan.
- En ambos casos, ningún `panic` interno.
- La estadística `cancelledRequests` no se observa porque SE termina con
  el `panic` del trap.

**Prueba local de máscaras (t1–t15):** PASS en las ocho configuraciones
anteriores y en tres nuevas:

- 4 bloques y 4 paquetes;
- 4 bloques y 2 paquetes con recursos de máscara mínimos y rangos;
- 4 bloques y 4 paquetes con `--mem-bandwidth=200MiB/s`, que provoca 233
  reintentos del puerto.

[plan-34]: <../Plan de evolución - Hitos 2 a 5.md#fase-34-varias-instrucciones-de-memoria-en-vuelo>
