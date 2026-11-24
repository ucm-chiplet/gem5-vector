# Fase 3.5-A: memoria y cálculo a la vez

Primer paquete de la fase 3.5 del [plan de evolución][plan-35]. La
propuesta se aprobó el 24 de noviembre de 2026 en tres paquetes (A → B → C)
con estas decisiones:

- barrera de seguridad de fault, sin retener versiones jóvenes;
- `fatal()` ante un error de acceso tardío cuando una instrucción
  posterior ya ha producido efectos (3.5-C);
- `memory_compute_overlap` desactivado por defecto hasta el final de la
  fase 3.

Minor no se modifica; sus tareas están en
[Pendientes de Minor - Fase 3.5](<Pendientes de Minor - Fase 3.5.md>).

Estado: implementado y compilado en la VPU. La regresión y las pruebas
locales pasan, pero **la convivencia de memoria y cálculo no se ha
ejecutado**: Minor todavía no despacha aritmética detrás de una memoria
pendiente (tareas N1 y N2 de sus pendientes). La fase 3.5 no está cerrada.

## Objetivo y alcance

Que la VPU pueda tener a la vez instrucciones de memoria y aritméticas o
slides, con faults precisos y sin buffers de versiones, renombramiento ni
ROB. Atiende O2 (orden, faults y dependencias con recursos finitos) y O6
(separar la espera por seguridad de fault de las de registros y memoria).

Las dependencias de registros entre memoria y lo demás siguen resueltas
por comando completo en el scoreboard. El chaining con memoria es la 3.5-B
y el error de acceso tardío, la 3.5-C.

## Norma

RVV 1.0, edición 20240411, sección «Exception Handling» del
[manual][manual-rvv]:

- «The V vector extension has precise traps». Además, «There is no
  support for imprecise traps in the current standard extensions».
- Una trampa precisa exige que ninguna instrucción posterior haya
  modificado el estado. Sí permite que la propia instrucción haya
  actualizado elementos posteriores a `vstart`, si al reejecutarla desde
  `vstart` se sobrescriben.

RVV no define traps aritméticos: las operaciones FP sólo acumulan flags.
Por eso sólo la memoria puede hacer que una instrucción posterior tenga
efectos indebidos.

## Diseño

### Barrera de seguridad de fault

Es la decisión del 13 de noviembre de 2026 ([entrega al hito 3][entrega],
sección 5): retirada como CVA6 con Ara, en la que la memoria se retira
cuando ninguna de sus direcciones puede fallar.

| Comando que quiere iniciar | Espera a |
| --- | --- |
| Aritmético o slide | Que toda memoria anterior activa tenga sus direcciones comprobadas |
| Memoria | Nada por esta barrera: la traducción ya va en orden (3.4-A) y no traduce nada posterior a un fault |

Con `memory_compute_overlap` desactivado se conserva la barrera de memoria
anterior (la memoria no convive con lo que no es memoria). En ambos casos
siguen la capacidad, el aislamiento con `vstart != 0` y las dependencias
del scoreboard.

**Garantía.** Cuando un comando aritmético o una slide escribe el VRF,
ninguna instrucción de memoria anterior puede tener ya un fault de
traducción. La única excepción son los errores de acceso tardíos, que
resuelve la 3.5-C.

**Coste.** El consumidor de una carga espera a que la carga termine de
traducir, no a sus datos. La espera se mide aparte (`faultGateWaitTicks`).

**Alternativas descartadas:**

- **Retener versiones jóvenes en buffers finitos, renombramiento o ROB:**
  más caros y contrarios a la retirada adoptada.
- **Checkpoints y recuperación:** mismo motivo.
- **No enviar nada joven hasta que respondan los accesos anteriores:**
  anularía la concurrencia de la 3.4.

### Evento «direcciones comprobadas»

1. **Backend.** Cuando el último fragmento de una transacción se traduce
   sin fault, avisa a la VLSU (`TaskKey`, `requestId`). Una transacción
   con fault o cancelada no avisa.
2. **VLSU.** Una tarea está comprobada cuando ha planificado todos sus
   elementos y todos sus bloques pendientes están traducidos (los ya
   cerrados lo estaban). Un bloque sin elementos activos no traduce y no
   lo retrasa. Lo informa al secuenciador una vez y antes de su
   finalización; nunca para una tarea con fault o cancelada.
3. **Secuenciador.** Marca el comando y lo notifica a la CPU
   (`CpuCompletionEndpoint::addressesChecked`) en orden de inicio y antes
   de su `completed`. Un comando de memoria con rango vacío está
   comprobado al iniciar.

Un store traduce después de reunir sus datos del VRF, así que su
comprobación llega más tarde que la de una carga del mismo tamaño.

`addressesChecked` es virtual con cuerpo vacío: Minor compila sin cambios
y no lo usa todavía. `CpuVectorInterface` comprueba que llega una vez, en
fase `Accepted`, sólo para memoria, y que toda memoria con `Success` pasó
antes por él.

### Faults

No cambia lo ya implementado:

- un fault de traducción cancela los comandos posteriores, que con esta
  barrera son siempre de memoria;
- el `panic` del error de acceso tardío sigue hasta la 3.5-C.

## Interfaces

| Cambio | Archivo |
| --- | --- |
| `addressesChecked(CommandKey)` en `CpuCompletionEndpoint` y su comprobación | `interface/cpu_vector_interface.{hh,cc}` |
| Reenvío a la CPU | `vector_engine.{hh,cc}` |
| Aviso de transacción traducida (`TranslationNotifier`) | `vpu/vlsu/vector_memory_backend.{hh,cc}` |
| `recvTranslated`, agregación por tarea y `AddressCheckSender` | `vpu/vlsu/ara_vlsu.{hh,cc}` |
| Barrera de seguridad, `recvAddressesChecked` y notificación | `frontend/ara_sequencer.{hh,cc}` |
| Parámetro `memory_compute_overlap` | `VectorEngine.py`, `configuration.py`, `common/vpu_parameters.hh` |

Estadísticas nuevas:

| Estadística | Módulo | Significado |
| --- | --- | --- |
| `faultGateWaitTicks` | `sequencer` | Espera de la cabeza por memoria anterior sin comprobar |
| `addressChecks`, `addressCheckTicks` | `sequencer` | Comandos comprobados y suma de ticks desde su inicio |
| `mixedActiveTicks` | `sequencer` | Tiempo con memoria y no memoria activas a la vez |
| `addressCheckNotifications` | `vectorInterface` | Avisos recibidos por la CPU |

## Fuera de este paquete

- **3.5-B:** chaining desde cargas y hacia stores, y WAR/WAW con memoria.
- **3.5-C:** sustituir el `panic` del error de acceso tardío.
- **Minor:** ver sus [pendientes](<Pendientes de Minor - Fase 3.5.md>).
- **Al final de la fase 3:** los nuevos valores por defecto.

## Comprobación registrada el 24 de noviembre de 2026

`scons build/RISCV/gem5.opt` compila sin errores ni warnings nuevos, y
clang-format no añade avisos en las líneas cambiadas.

**Regresión del hito 2:**

| Configuración | Resultado | Tiempos |
| --- | --- | --- |
| Por defecto | 13/13 PASS | 28 `stats.txt` idénticos a `hito2-f31c-alu-20261120…` |
| `memory_compute_overlap=true` | 13/13 PASS | 28 `stats.txt` idénticos a la misma referencia |

Con el solapamiento activo, `mixedActiveTicks` y `faultGateWaitTicks` son
cero: Minor sin cambios no entrega memoria y aritmética a la vez. En
`widths`, `addressChecks` y `addressCheckNotifications` coinciden (2.364),
así que cada comando de memoria pasó por el evento antes de terminar.

**Pruebas locales** (scratchpad):

- Prueba de máscaras t1–t15: PASS en 14 configuraciones de la VPU. Son las
  12 anteriores más `memory_compute_overlap` solo y combinado con 4 tareas,
  4 bloques, 4 paquetes y chaining/WAR/WAW.
- Faults en carga y store, enmascarados y e8 m8, con solapamiento, 4
  tareas, 4 bloques y 4 paquetes: mismas direcciones que en la 3.4
  (`0x40001004` y `0x40001000`).

**Evidencia que falta**, una vez completadas las tareas N1 y N2 de Minor:

- una carga seguida de aritmética independiente, solapadas en el tiempo
  (`mixedActiveTicks` mayor que cero);
- una carga con fault de traducción seguida de aritmética: la aritmética
  no empieza (`faultGateWaitTicks`), se cancela y su `vd` queda intacto;
- aritmética seguida de un store independiente, sin espera por la
  barrera.

[plan-35]: <../Plan de evolución - Hitos 2 a 5.md#fase-35-integrar-memoria-chaining-y-faults-precisos>
[entrega]: <../hito2/Entrega al hito 3 - Contratos y campaña.md>
[manual-rvv]: https://riscv.github.io/riscv-unified-db/manual/html/isa/isa_20240411/chapters/v-st-ext.html
