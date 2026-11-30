# Plan de implementación de Minor - Fases 3.4 a 3.7

Plan para implementar en MinorCPU las tareas que las fases 3.4--3.7 dejan
pendientes. Reúne y ordena los pendientes M1--M6 de la
[3.4][pend-34], N1--N9 de la [3.5][pend-35], P1--P4 de la [3.6][pend-36] y
los de Minor de la [3.3-B2][waw-minor]. Los agrupa en paquetes MP0--MP5,
que pueden implementarse y comprobarse por separado.

**Estado (30 de noviembre de 2026): MP0--MP4 implementados, compilados y
ejecutados** sobre `fce4e03c34`, con aprobación del usuario. Las
capacidades nuevas están desactivadas por defecto. La sección 7 recoge
los cambios respecto a esta propuesta, las comprobaciones y lo que queda
pendiente. MP5 (valores por defecto y campaña) sigue pendiente con el
equipo. Las comprobaciones de cada paquete eran sugerencias: las pruebas
las define el equipo.

**Relación con los objetivos.** Es la parte CPU de los criterios del
hito 3 «varias instrucciones de memoria simultáneas desde el programa»,
«memoria y aritmética progresan juntas» y «Minor ejecuta trabajo escalar
independiente [...] mientras sigue un comando anterior». Responde a O2:
las capacidades finitas de la VPU 3.4--3.6 sólo se ven desde un programa
si Minor le entrega trabajo. También responde a O6: separar las esperas
de Minor de las de la VPU.

## 1. Punto de partida en el código

| Hecho | Dónde | Consecuencia |
| --- | --- | --- |
| El despacho sólo se intenta desde `commitInst()`, cuando la cabeza de `inFlightInsts` es un offload | `advanceVectorDispatch()`, única llamada en `commitInst()` | Minor no envía nada por un camino especulativo; conviene conservarlo |
| `accepted()` llega **dentro** de `dispatch()`, de forma síncrona | `CommandQueue::dispatch()` | La retirada al aceptar puede hacerse en el mismo `commitInst()` que despacha |
| La reserva y el envío ocurren en la misma llamada; ningún `GrantToken` queda guardado entre ciclos | `advanceVectorDispatch()` | M3 se reduce a no despachar con un fault pendiente; no hace falta devolver reservas |
| Una instrucción joven sólo sale si ella y la anterior son `DecodedArithmeticOp`, con `execSeqNum` consecutivos, sin rechazo previo y con `vstart == 0` | `advanceVectorDispatch()` | Memoria y slides sólo salen en cabeza |
| Sólo se retira en `Completed`; la entrada sale de `vpuOffloadStates` al retirar, y los callbacks sólo buscan ahí | `commitInst()`, `accepted()`, `completed()` | Retirar antes exige un seguimiento posterior a la retirada |
| Las instrucciones escalares se ejecutan funcionalmente al retirarse, en orden | `commitInst()` | Un vector en cabeza esperando `Completed` bloquea todo el trabajo escalar posterior |
| `commitInst()` escribe `vstart` y `fflags` **antes** de mirar el estado de la finalización | Rama `Completed` de `commitInst()` | Error M4 latente: un `Cancelled` dejaría `vstart = 0` |
| `addressesChecked` no se recibe: Minor no lo sobrescribe | `CpuCompletionEndpoint`, `MinorCPU`, `Pipeline`, `Execute` | Hay que reenviarlo por las tres capas |
| `hasPendingVpuStoreBefore()` sólo mira stores en `vpuOffloadStates` | `execute.cc` | Hoy basta porque nada se retira antes de `Completed`; deja de bastar con N2 |
| Ninguna ruta de la VPU produce `IllegalInstruction` o `InternalError` después de `accepted` | `src/cpu/vector_engine` | Un comando aritmético o slide aceptado sólo puede terminar en `Success` o `Cancelled` |

## 2. Qué necesita Minor de cada fase

| Fase | Tareas de Minor | Paquete |
| --- | --- | --- |
| 3.1--3.3 | Hechas en Minor (decode de `vmacc`/`vfmacc`, `vm`, `vta`, `vma`). Los pendientes de la 3.3-B2 se reparten en N2, N3, N6--N8 | MP2--MP4 |
| 3.2-D | N4: resultado escalar. No hay ninguna productora hasta 4.4/5 | Fuera (sección 5) |
| 3.4 | M1--M5 y M6 al final de la fase | MP1, MP5 |
| 3.5 | N1--N3 y N5--N9 | MP2--MP4 |
| 3.6 | P1, P2 y P4; P3 se resuelve con N2 (sección 3) | MP2, MP4 |
| 3.7 | Ninguna. Los grupos de lanes son internos a la VPU: Minor sigue viendo `CommandKey` y los eventos `accepted`, `addressesChecked` y `completed`. Sólo aporta evidencia (MP5) | MP5 |

## 3. Decisión central: el progreso escalar sale de retirar al aceptar

La decisión del 13 de noviembre de 2026 ([entrega al hito 3][entrega],
sección 5) es retirar como CVA6 con Ara:

- la aritmética y las slides se retiran al ser aceptadas;
- la memoria, cuando ninguna de sus direcciones puede fallar
  (`addressesChecked`).

Con el despacho en cabeza y `accepted` síncrono, una aritmética o una
slide se envía y se retira en el mismo `commitInst()`. Después, las
escalares posteriores se retiran (y se ejecutan) con normalidad, y el
siguiente vector se despacha al llegar a cabeza. Esto da el progreso
escalar de N6 y alcanza la cadena `vslide1down` → escalares → `vmin` de
Pathfinder (P3) **sin relajar la condición de `execSeqNum` consecutivos**.

La ventana joven sólo actúa detrás de una memoria en cabeza que aún espera
`addressesChecked`, o de un comando que espera reserva (`Stall`). Ahí
basta con permitir cualquier pareja consecutiva de offloads (M1, N1, P1,
P2).

**Alternativa descartada:** relajar la consecutividad para despachar un
vector separado de la cabeza por trabajo escalar. Minor ejecuta las
escalares al retirarlas, así que su resultado no existe hasta entonces.
Despachar antes exigiría ejecutarlas fuera de orden o especular, algo que
el plan de evolución excluye («sin enviar comandos por caminos aún
especulativos»).

## 4. Paquetes

Orden recomendado: MP0 → MP1 → MP2 → MP3 → MP4 → MP5. MP1 puede
comprobarse sin los demás. MP3 depende de MP2. MP4 depende de MP1 y MP3.

### MP0. Referencia antes de tocar Minor

- Compilar `build/RISCV/gem5.opt` y ejecutar la regresión actual (13/13)
  y Pathfinder tiny con los valores por defecto. Guardar ticks y
  estadísticas de Minor como referencia.
- Sin cambios de código.

### MP1. Varias memorias en vuelo (fase 3.4: M1--M5)

**Objetivo.** Que dos instrucciones de memoria vectorial consecutivas
estén a la vez en la VPU, con el orden y los faults precisos que la VPU ya
ofrece (3.4-B/C).

**Cambios** (`src/cpu/minor/execute.cc`, `execute.hh`, `stats.hh/.cc`):

1. **M1.** Sacar la regla de parejas a una función,
   `canDispatchBehind(prev, cur)`, que admita aritmética–aritmética (como
   hoy) y memoria–memoria (load–load, load–store, store–load,
   store–store). El resto de condiciones no cambia: consecutividad, sin
   rechazo anterior y `vstart == 0`. MP4 amplía la misma tabla.
2. **M2.** Exigir `lsq.storeBuffer.isDrained()` en **cada** despacho de
   memoria, no sólo en cabeza.
3. **M3.** Añadir `vectorFaultPending` por hilo:
   - `completed()` lo activa ante `MemoryFault` o `IllegalInstruction`;
   - mientras esté activo, `advanceVectorDispatch()` no despacha nada;
   - se desactiva al retirar la instrucción que falla, cuando se toma el
     trap.

   Un `panic_if` documenta el invariante de que ningún `GrantToken` pasa
   de un ciclo a otro.
4. **M4.** En `commitInst()`, mover las escrituras de `fflags` y `vstart`
   dentro de los casos `Success` y `MemoryFault`. Con `Cancelled`, retirar
   sin efectos y sin contar la instrucción como `committed`.
5. **M5.** Estadísticas:
   - `vectorBlockedStoreBuffer`: ciclos con memoria lista sin despacho por
     el store buffer;
   - `vectorBlockedPairRule`: ciclos sin despacho por la regla de
     parejas, separado del `vectorBlockedStructural` actual;
   - `vectorCancelledCommands`.

**Interfaces.** Sin cambios en `src/cpu/vector_engine`.

**Comprobación sugerida.**

- Dos `vle` independientes con `--minor-vector-window 2` y
  `vlsu.task_entries=2`: la VLSU muestra dos tareas en vuelo y el resultado
  no cambia.
- Un `vle` seguido de un `vse` que solapa su rango: `orderWaits > 0`.
- Un fault en la primera de dos cargas despachadas: la segunda llega como
  `Cancelled`, el trap tiene el `vstart` de la primera y `vstart` no vuelve
  a 0. Puede partir de la prueba de fault de `e298c459b3`.

### MP2. Retirada de aritmética y slides al aceptar (fase 3.5: N2, N3, N7)

**Objetivo.** Que la aritmética y las slides dejen la cola de retirada al
ser aceptadas y que el trabajo escalar posterior avance mientras la VPU
las ejecuta. Es la base de N6 y de P1/P3.

**Cambios:**

1. **Seguimiento posterior a la retirada** (`vector_state.hh`,
   `execute.hh`):
   - nueva estructura `MinorRetiredVectorCommand`, con `CommandKey`,
     `execSeqNum`, clase (aritmética entera, FP, slide, load o store) y
     `addressesChecked`;
   - una cola `retiredVpuCommands` por hilo, de capacidad finita
     `maxRetiredVectorOffloads` (`BaseMinorCPU.py` y
     `configs/example/riscv_vpu.py`);
   - si está llena, la cabeza no se despacha (estadística propia).

   Minor es dueño de este seguimiento. `CpuVectorInterface` sigue
   validando el protocolo con su `CommandState` y no cambia.
2. **Retirada al aceptar** (`commitInst()`):
   - si la cabeza es aritmética o slide y está en `Accepted`, se retira;
   - al retirar se escribe `vstart = 0` (RVV lo pone a cero al terminar
     toda instrucción vectorial), se marca `mstatus.VS` como `Dirty`, y
     `FS` si la operación necesita contexto FP;
   - la entrada pasa a `retiredVpuCommands` y se liberan los destinos del
     scoreboard como hoy.
3. **`completed()` de un comando retirado:**
   - con `Success`, acumula `fpFlags` en `fflags`, marca `FS` como `Dirty`
     si hay flags y borra la entrada (N3);
   - con `Cancelled` o cualquier otro estado, `panic`: un comando retirado
     es anterior a toda memoria sin comprobar, así que la VPU nunca lo
     cancela, y una aritmética aceptada no puede fallar.
4. **Sincronización escalar:**
   - una lectura o escritura de `fflags`/`fcsr` espera en `commitInst()`
     a que no queden comandos FP retirados (N3). La escritura también
     espera, para que los flags de un comando anterior no se acumulen
     sobre el valor nuevo;
   - `ecall` y las demás instrucciones no especulativas o serializantes
     esperan a que `retiredVpuCommands` esté vacía. Así, un `exit` no
     destruye `CpuVectorInterface` con comandos vivos;
   - `vsetvl*` y las escrituras de `frm`/`vtype` **no** esperan: cada
     comando conserva la configuración y el redondeo capturados (N7).
5. **Drain** (N7): `isDrained()` también exige `retiredVpuCommands`
   vacía.
6. **Estadísticas** (N8, parte):
   - distribución de ocupación del seguimiento;
   - comandos retirados al aceptar;
   - ciclos de espera por `fflags`/`fcsr` y por serialización;
   - ciclos con comandos retirados pendientes y alguna escalar retirada
     (solapamiento escalar/vectorial).

**Decisiones.** La memoria sigue retirándose en `Completed` hasta MP3, así
que su orden con la memoria escalar no cambia en este paquete. Las
interrupciones pueden tomarse con comandos retirados en la VPU, que ya son
arquitectónicamente visibles. Se descarta aplicar los flags en el
callback `accepted`: llegan con `completed`.

**Comprobación sugerida.**

- Regresión 13/13 con resultados idénticos.
- Una secuencia `vadd` m8 seguida de aritmética escalar y punteros, y de
  otro `vadd` que usa esos punteros: el segundo comando se despacha antes
  de que termine el primero y aumenta la estadística de solapamiento.
- Una lectura de `fflags` tras un `vfdiv` que produce flags devuelve los
  flags correctos.

### MP3. Retirada de memoria en `addressesChecked` (fase 3.5: N2, N5, N9)

**Objetivo.** Que una carga o un store salgan de la cola de retirada
cuando ya no pueden fallar por traducción. Se conservan las reglas
escalar--vector del modo consistente de CVA6.

**Cambios:**

1. **Reenvío de `addressesChecked`:** `MinorCPU` (`cpu.hh/.cc`) →
   `Pipeline` (`pipeline.hh/.cc`) → `Execute::addressesChecked()`. Marca la
   entrada viva o la retirada.
2. **Retirada de la memoria** en cabeza, al llegar `addressesChecked` o
   `Completed` con `Success`. Escribe `vstart = 0` y marca `VS` como
   `Dirty`. Un `MemoryFault` antes de retirar se trata como hoy: trap
   preciso.
3. **N9:** un `completed()` con `MemoryFault` de una memoria ya retirada
   termina en `fatal()`, con la identidad del comando y la dirección.
4. **Orden con la memoria escalar** sobre las entradas vivas y las
   retiradas, en emisión normal y anticipada. `hasPendingVpuStoreBefore()`
   se sustituye por `hasPendingVpuMemoryConflict(inst)`:
   - un load escalar espera a los stores vectoriales pendientes;
   - un store escalar, un AMO o un LR/SC espera a los loads **y** stores
     vectoriales pendientes. Hoy esto se cumple sólo porque la memoria
     vectorial se retira en `Completed`;
   - la memoria vectorial sigue esperando al store buffer escalar (M2).
5. **`fence`:** espera a que no quede memoria vectorial pendiente, viva o
   retirada. Antes de implementarlo hay que contrastar la regla en el
   manual RVV 1.0 (modelo de memoria vectorial) y registrar la sección.
6. **Interrupciones** (N5): una memoria en cabeza sin `addressesChecked`
   sigue protegida (`mustComplete`), así que la interrupción espera a que
   se retire. Después puede tomarse con accesos en vuelo. Un error tardío
   en ese intervalo es `fatal()` (N9).
7. **Estadísticas:** ciclos de memoria escalar retenida por cada regla, y
   tiempo entre `accepted` y `addressesChecked`.

**Comprobación sugerida.**

- Un `vle` seguido de aritmética escalar: la escalar se retira antes del
  `completed` de la carga.
- Un `vse` seguido de un `lw` a la misma dirección: el `lw` espera y lee
  el valor nuevo.
- Un `vle` seguido de un `sw` a la misma dirección: el `sw` no adelanta a
  la carga.
- Un fault de traducción: sigue siendo preciso.

### MP4. Ventana mixta (fases 3.5 y 3.6: N1, P1, P2, P4)

**Objetivo.** Que, detrás de una memoria sin comprobar o de un comando en
`Stall`, salgan también aritmética, slides y memoria consecutivas, para
solapar memoria con cálculo y alimentar el chaining con slides.

**Cambios:**

1. `canDispatchBehind()` admite cualquier pareja consecutiva de offloads:
   - memoria ↔ aritmética/slide (N1);
   - aritmética ↔ slide (P1);
   - slide → slide (P2). La VPU las serializa en SlideUnit (`Retry`) y
     no hace falta otro control en Minor.

   Se mantienen la consecutividad, la ausencia de rechazo anterior y de
   fault pendiente (M3), `vstart == 0`, y el store buffer vacío para la
   memoria.
2. Las instrucciones jóvenes aceptadas se retiran al llegar a cabeza, con
   la regla de su clase de MP2/MP3.
3. **Estadísticas** (P4, N8): ciclos con una slide o una aritmética lista
   sin despacho por la ventana, y ciclos con capacidad de la VPU libre
   sin despacho por Minor.

**Decisión.** Minor no comprueba si la VPU tiene `memory_compute_overlap`
activado. Si está desactivado, el secuenciador serializa y el resultado
sigue siendo correcto. La seguridad ante faults la da la barrera de la
VPU (3.5-A).

**Comprobación sugerida.**

- Carga independiente junto a `vmul.vv` → `vadd.vv`, con y sin
  `memory_compute_overlap`.
- Pathfinder tiny con `range_slides`: `vmin` empieza antes del último
  `WriteAck` de `vslide1down` (`chainedStarts`) y el resultado no cambia.
- WAR y WAW con la slide en cada papel (lista de la [3.6][pend-36]).

### MP5. Cierre de las fases 3.4--3.7 desde Minor

- **M6:** revisar con el equipo los valores por defecto de:
  - `--minor-vector-window` y `maxRetiredVectorOffloads`;
  - `vlsu.active_blocks`, `memory.max_outstanding_packets` y
    `vlsu.task_entries`;
  - `memory_compute_overlap`, `range_slides` y los modos `range_*`.
- **3.7:** repetir la evidencia de MP1--MP4 con `num_clusters = 1` y
  `= 2`. Así se comprueba, desde un programa, que el recorrido de un grupo
  funciona a través de las fronteras de la 3.7 con las nuevas rutas de
  Minor, y que las métricas `intraCluster*`/`interCluster*` reciben
  tráfico concurrente.
- Actualizar los pendientes de las 3.4--3.6, el README del hito 3 y el
  estado del plan de evolución, distinguiendo implementado, compilado,
  ejecutado y validado.

## 5. Fuera de este plan

- **N4, resultado escalar (3.2-D):** requiere una familia productora
  (`vmv.x.s`, `vcpop.m`, reducciones), que llega en 4.4/5. Cuando llegue,
  esas instrucciones quedarán excluidas de la retirada al aceptar y
  escribirán `rd` en `Completed`, como fija la 3.2-D. El seguimiento de
  MP2 ya deja sitio para esa excepción.
- Relajar la consecutividad de `execSeqNum` (sección 3).
- ROB, renombramiento o retención de versiones jóvenes.
- Decode de `vfmacc.vf` FP64 para AXPY: pertenece a la 3.8.
- Cambios en `src/cpu/vector_engine`: la VPU ya ofrece todo lo que usa
  este plan.

## 6. Archivos afectados

| Archivo | Paquetes |
| --- | --- |
| `src/cpu/minor/execute.cc`, `execute.hh` | MP1--MP4 |
| `src/cpu/minor/vector_state.hh` | MP2, MP3 |
| `src/cpu/minor/stats.hh`, `stats.cc` | MP1--MP4 |
| `src/cpu/minor/BaseMinorCPU.py` | MP2 |
| `src/cpu/minor/cpu.hh/.cc`, `pipeline.hh/.cc` | MP3 |
| `configs/example/riscv_vpu.py` | MP2 (nuevo parámetro) |
| `documentacion/hito3/` y plan de evolución | MP5 |

## 7. Implementación (30 de noviembre de 2026)

### Parámetros

Dos parámetros nuevos de `BaseMinorCPU`, desactivados por defecto para
conservar los tiempos del hito 2, como los `range_*` de la VPU:

| Parámetro | Opción de `riscv_vpu.py` | Efecto |
| --- | --- | --- |
| `vectorMixedWindow` (False) | `--minor-vector-mixed-window` | La ventana joven admite cualquier pareja consecutiva de offloads (M1, N1, P1, P2) |
| `maxRetiredVectorOffloads` (0) | `--minor-vector-retired=N` | Con N > 0, retirada como CVA6 con Ara y seguimiento de hasta N comandos retirados (N2) |

Las correcciones M2, M3 y M4 y las reglas escalar--vector sobre las
entradas vivas están siempre activas. Con los valores por defecto no
cambian los tiempos (sección «Comprobaciones»).

### Cambios respecto a la propuesta

- **Seguimiento lleno.** No bloquea el despacho de la cabeza: la
  instrucción espera a su `completed` y se retira como en el hito 2
  (`vectorRetiredTrackerFull`). Es más simple y sigue acotando el recurso.
- **CSR.** En gem5 todos los CSR son no especulativos. Un CSR sólo espera
  si accede a `fflags` o `fcsr` y quedan comandos FP retirados. El resto
  de instrucciones no especulativas (`ecall`, `ebreak`, retornos de trap,
  m5ops) esperan a que no quede ningún comando retirado.
- **`fence`.** Espera a la memoria vectorial retirada. Referencia: RVV 1.0,
  [manual oficial, edición 20240411][manual-rvv], sección «Vector Memory
  Consistency Model»: *«Vector memory instructions appear to execute in
  program order on the local hart»* y *«Vector memory instructions follow
  RVWMO at the instruction level»*. El manual no trata expresamente
  `FENCE` con memoria vectorial; la regla aplica RVWMO a nivel de
  instrucción.
- **`vstart`.** Al retirar antes del `completed` se escribe 0. RVV 1.0
  (misma edición, «Vector Mask-Register Logical Instructions»): *«As with
  other vector instructions, [...] `vstart` is reset to zero after
  execution»*.
- **Flujo descartado.** Una instrucción protegida del descarte tras un trap
  nunca se retira antes de su `completed`: espera su `Cancelled`. Además,
  `advanceVectorDispatch()` no envía ninguna instrucción de un flujo
  descartado.

### Archivos

`src/cpu/minor/`: `execute.cc/.hh`, `vector_state.hh`, `stats.cc/.hh`,
`BaseMinorCPU.py`, `cpu.cc/.hh` y `pipeline.cc/.hh` (reenvío de
`addressesChecked`). `configs/example/riscv_vpu.py`: las dos opciones. No
se modifica `src/cpu/vector_engine` ni los benchmarks.

Estadísticas nuevas de Minor: `vectorBlockedStoreBuffer`,
`vectorCancelledCommands`, `vectorRetiredOnAccept`,
`vectorRetiredOnAddressCheck`, `vectorRetiredTrackerFull`,
`vectorRetiredPendingCycles`, `vectorScalarSyncWaits`,
`vectorScalarMemoryWaits` y `vectorScalarOverlapInsts`. La ocupación
(`vectorActiveCommandsDistribution`, `vectorMultiActiveCycles`) cuenta
también los comandos retirados que siguen en la VPU.

### Comprobaciones

Regresión `run_hito2.py` (13 casos, offload y native) en tres modos de la
VPU: `default`; `all` (`range_chaining`, `range_war`, `range_waw`,
`memory_compute_overlap` y capacidades de memoria a 4); y `slides` (`all`
más `range_slides`). Se compara la ROI (primer volcado de `stats.txt`):

- **Valores por defecto de Minor:** los 12 casos con ROI tienen los mismos
  ticks que `HEAD` en los tres modos.
- **Funcional:** con las opciones nuevas, todos los casos pasan en los tres
  modos, salvo la regla de inicio de `dependencies` en `all` y `slides`
  (ver «Pendiente»). `faults` mantiene el fault y el `vstart` correctos.
- **3.7:** con `--vpu-set=vrf.num_clusters=2`, los ticks no cambian ni en
  `HEAD` ni con las opciones nuevas. Varios grupos sólo describen la
  agrupación; la red cuenta ya tráfico entre grupos con comandos
  concurrentes (Pathfinder con slides: 744 paquetes `interCluster`).

Ciclos de la ROI en modo `all`, por mecanismo de Minor (retirada con
`--minor-vector-retired=8`):

| Caso | Hito 2 | Ventana mixta | Retirada | Ambas |
| --- | --- | --- | --- | --- |
| `concurrency-int` | 62565 | 35420 (−43 %) | 27674 (−56 %) | 27674 (−56 %) |
| `concurrency-mixed` | 70106 | 43093 (−39 %) | 33513 (−52 %) | 33132 (−53 %) |
| `dependencies` | 8381 | 5347 (−36 %) | 5124 (−39 %) | 5063 (−40 %) |
| `examples-fp32` | 5234 | 3969 (−24 %) | 3979 (−24 %) | 3931 (−25 %) |
| `examples-int16` | 3852 | 2982 (−23 %) | 2643 (−31 %) | 2627 (−32 %) |
| `minimum` | 34378 | 26134 (−24 %) | 25666 (−25 %) | 25190 (−27 %) |
| `muldiv` | 66657 | 53102 (−20 %) | 44930 (−33 %) | 44891 (−33 %) |
| `pathfinder` | 41688 | 39949 (−4 %) | 37514 (−10 %) | 37514 (−10 %) |
| `widths` | 240599 | 194873 (−19 %) | 170981 (−29 %) | 169987 (−29 %) |

Con `range_slides`, Pathfinder baja a 36911 (−11 %). Con la VPU por
defecto, la mejora es de un 0--5 %: la VPU serializa la memoria y no
encadena, así que hay poco trabajo que solapar.

En Pathfinder tiny (`all`, ambas opciones) se retiran 620 comandos al
aceptarse y 372 en `addressesChecked`, y se retiran 1402 instrucciones
escalares con comandos todavía en la VPU (`vectorScalarOverlapInsts`).
El seguimiento (8 entradas) nunca se llena.

Es una regresión funcional con métricas de la ROI, no la campaña de
evidencia temporal de la fase 3.8, que se acordará con el equipo.

Comprobaciones locales, sin añadirlas al repositorio:

- **Fault con comandos jóvenes.** `vle32.v` que falla en el elemento 4,
  seguido de `vadd.vv` y `vle32.v`. Con la ventana mixta, ambos se
  despachan detrás de la carga (traza `VectorTimeline`). El trap mantiene
  `vstart=4`, como sin las opciones. En SE el fault termina en `panic`,
  así que la retirada de los `Cancelled` (M4) no se ejecuta.
- **fflags asíncronos (N3).** `vfdiv.vv` 0/0 seguido de `csrr fflags`. Con
  `--minor-vector-retired=8`, el `csrr` espera 38 evaluaciones
  (`vectorScalarSyncWaits`) y lee NV (16), igual que native y que sin
  retirada temprana. `macc` pasa con `fflags=1` en ambos modos.
- **Store escalar tras carga vectorial.** `vle32.v` desde `src`, `sw` a
  `src[0]` y `vse32.v` a `dst`. Con retirada temprana, el `sw` espera
  (`vectorScalarMemoryWaits`) y `dst[0]` conserva el valor antiguo.

### Pendiente

- **Analizador de `dependencies`.** Su regla de inicio exige que las
  cadenas con memoria o slide sigan serializadas aunque haya chaining,
  porque hasta ahora Minor nunca entregaba esos comandos juntos. Con las
  opciones nuevas, en los modos `all` y `slides`, `vfmul`/`vadd`
  empiezan antes de que termine su `vle32.v`, y `vmin` antes que su
  `vslide1down` (sólo con `range_slides`). La regla por palabra no
  detecta ninguna lectura anticipada. Es el chaining de la 3.5-B y la
  3.6-A, ejecutado por primera vez desde un programa. Por decisión del
  equipo, el analizador no se modifica hasta la campaña.
- **M4 y N9 sin ejecutar.** La retirada de `Cancelled` tras un trap y el
  `fatal()` ante un error de acceso tardío necesitan un entorno con
  manejador de traps o una memoria que responda con error.
- **MP5.** Revisión de valores por defecto (M6), campaña acordada con el
  equipo y actualización del estado de las 3.4--3.6 en el plan de
  evolución.

[manual-rvv]: https://riscv.github.io/riscv-unified-db/manual/html/isa/isa_20240411/chapters/v-st-ext.html
[pend-34]: <Pendientes de Minor - Fase 3.4.md>
[pend-35]: <Pendientes de Minor - Fase 3.5.md>
[pend-36]: <Pendientes de Minor - Fase 3.6.md>
[waw-minor]: <Fase 3.3-B2 - WAW por rangos.md#pendientes-de-minor-fuera-de-esta-implementación>
[entrega]: <../hito2/Entrega al hito 3 - Contratos y campaña.md>
