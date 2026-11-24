# Fase 3.5-C: errores de acceso tardíos

Tercer paquete de la fase 3.5 del [plan de evolución][plan-35], dentro de
la propuesta aprobada el 24 de noviembre de 2026 (véase la
[3.5-A](<Fase 3.5-A - Memoria y cálculo a la vez.md>)). Sustituye el
`panic` del error de acceso impreciso que dejó la 3.4-A. Minor no se
modifica; sus tareas están en
[Pendientes de Minor - Fase 3.5](<Pendientes de Minor - Fase 3.5.md>).

Estado: implementado y compilado. La regresión y las pruebas locales
pasan, pero **la ruta nueva no se ha ejecutado**: en SE con SimpleMemory
la memoria nunca responde con error (`isError`).

## Objetivo

Un error de acceso llega con la respuesta del paquete, después de traducir
las direcciones y de avisar `addressesChecked`. Para entonces, trabajo
posterior quizá ya tiene efectos. Esta fase define qué se hace en cada
caso:

- **Fault preciso** cuando nada posterior a la instrucción ha modificado
  el estado ni se ha notificado como seguro.
- **`fatal()`** en los demás casos. Es lo mismo que hace Minor con un
  error de acceso escalar (`Execute::handleMemResponse`).

Atiende O2: faults coherentes con recursos y concurrencia finitos.

## Norma

RVV 1.0, edición 20240411, sección «Exception Handling» del
[manual][manual-rvv]:

- «The V vector extension has precise traps»: no se puede entregar un
  fault impreciso como si fuera preciso.
- Una trampa precisa exige que ninguna instrucción posterior haya
  modificado el estado. Sí permite que la propia instrucción haya
  actualizado elementos posteriores a `vstart`, si al reejecutarla desde
  `vstart` se sobrescriben.
- En regiones idempotentes, un store puede haber escrito memoria más allá
  del elemento que falla.

Las regiones no idempotentes quedan fuera: en SE toda la memoria lo es.

## Diseño

### Cuándo es preciso

| Situación al llegar el error | Dónde se comprueba | Resultado |
| --- | --- | --- |
| Bloques posteriores de la **misma** instrucción ya enviados | Backend | Preciso: terminan y responden antes que el fault |
| Un bloque de una instrucción **posterior** ya enviado | Backend | `fatal()` |
| Otro fault pendiente en el backend | Backend | `fatal()` |
| La VLSU ya registró un fault posterior de la misma instrucción | VLSU | `fatal()` |
| Un comando posterior que no es memoria está activo (pudo escribir el VRF) | Secuenciador | `fatal()` |
| Una memoria posterior tiene sus direcciones comprobadas (la CPU pudo retirarla) | Secuenciador | `fatal()` |
| Un comando posterior ya terminó con efectos | Secuenciador (`youngerFinished`) | `fatal()` |
| Nada de lo anterior | — | Fault preciso, como en la 3.4 |

Un fault de traducción nunca llega a estos casos. La traducción va en
orden y la barrera de seguridad de la 3.5-A no deja empezar ni terminar
nada con efectos detrás de una memoria sin comprobar. Por eso sus
comprobaciones sólo pueden dispararse con un error de acceso.

### Backend

- Al recibir un error (`checkPreciseAccessError`) aplica las comprobaciones
  de su parte de la tabla.
- Tras un fault, sólo puede seguir enviando los bloques de la misma
  instrucción que ya enviaron algún paquete. Un elemento dividido en
  varios fragmentos debe completarse.
- El fault no se responde mientras queden bloques posteriores de su
  instrucción ya enviados (`responseReady`). Así la VLSU recibe sus datos
  o su `StoreAck` antes que el fault, y no los confunde con bloques
  cancelados.
- Un fragmento de una transacción con fault ya no se compara en el orden
  de memoria de la 3.4-C, porque no se enviará.

### VLSU

- Al cancelar tras el fault, deja terminar los bloques posteriores de la
  misma tarea que ya tienen efectos: datos de carga recibidos o
  escribiéndose en el VRF, o store confirmado. Es la relajación de
  `vstart`. La tarea termina con el fault cuando sólo queda el bloque que
  falló.
- Un fault de un bloque anterior después de otro posterior de la misma
  tarea es `fatal()`.

### Secuenciador

Antes de notificar un `MemoryFault`, `checkPreciseFault` aplica sus
comprobaciones de la tabla. Para la última, al cerrar un comando que no
está cancelado marca `youngerFinished` en los anteriores aún activos.

### Contrato con la CPU

`addressesChecked` sigue garantizando que no habrá fault de traducción.
Un error de acceso puede llegar después y terminar el comando con
`MemoryFault`. La VPU sólo lo entrega cuando ninguna instrucción
posterior tiene efectos. Si Minor ya hubiera retirado la instrucción (N2),
debe tratarlo como `fatal()` (tarea N9).

## Interfaces

| Cambio | Archivo |
| --- | --- |
| `checkPreciseAccessError`, `responseReady`, `youngerSentPending`; envío y orden tras un fault | `vpu/vlsu/vector_memory_backend.{hh,cc}` |
| Bloques con efectos tras el fault y segundo fault como `fatal()` | `vpu/vlsu/ara_vlsu.cc` |
| `checkPreciseFault` y `youngerFinished` | `frontend/ara_sequencer.{hh,cc}` |
| Contrato de `addressesChecked` | `interface/cpu_vector_interface.hh` |

No hay parámetros ni estadísticas nuevas: `accessFaults` del backend ya
cuenta los errores.

## Fuera de este paquete

- Regiones no idempotentes (I/O) y stores que no deban repetirse.
- Retención o recuperación que convierta los casos `fatal()` en faults
  precisos: requeriría la propuesta de buffers o ROB que la fase descartó.
- **Minor:** tarea N9 de sus [pendientes](<Pendientes de Minor - Fase 3.5.md>).

## Comprobación registrada el 24 de noviembre de 2026

`scons build/RISCV/gem5.opt` compila sin errores ni warnings nuevos, y
clang-format no añade avisos en las líneas cambiadas.

**Regresión del hito 2:**

| Configuración | Resultado | Tiempos |
| --- | --- | --- |
| Por defecto | 13/13 PASS | 28 `stats.txt` idénticos a `hito2-f31c-alu-20261120…` |
| Rangos, solapamiento, 4 tareas, 4 bloques y 4 paquetes | 13/13 PASS | 28 `stats.txt` idénticos a los de la 3.5-B en la misma configuración |

**Pruebas locales** (scratchpad):

- Prueba de máscaras t1–t15: PASS en las 14 configuraciones de la VPU.
- Faults de traducción en carga y store, por defecto y con todo activo:
  mismas direcciones que antes (`0x40001004` y `0x40001000`), sin
  `fatal()`.

**Evidencia que falta.** Hace falta una memoria que responda con error
(por ejemplo, un rango físico sin respaldo o un responder de pruebas), por
ahora sin crear. Con ella se proponen estos casos:

- un error en el primer bloque de una carga de varios bloques ya enviados:
  fault preciso con `vstart` en ese bloque;
- un error con una instrucción posterior ya en memoria o con aritmética
  posterior activa: `fatal()` con el mensaje correspondiente.

[plan-35]: <../Plan de evolución - Hitos 2 a 5.md#fase-35-integrar-memoria-chaining-y-faults-precisos>
[manual-rvv]: https://riscv.github.io/riscv-unified-db/manual/html/isa/isa_20240411/chapters/v-st-ext.html
