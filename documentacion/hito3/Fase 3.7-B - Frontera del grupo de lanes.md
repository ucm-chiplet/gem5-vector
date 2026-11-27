# Fase 3.7-B: frontera del grupo de lanes

Segundo paquete de la fase 3.7 del [plan de evolución][plan-37], dentro de
la propuesta aprobada el 26 de noviembre de 2026 (véase la
[3.7-A](<Fase 3.7-A - Ubicación de lanes en grupos.md>)).

Estado: implementado, compilado y ejecutado. Los tiempos son idénticos a
la 3.7-A con uno y con varios grupos.

## Objetivo

La fase 3.7 pide una frontera para enviar trabajo a un grupo, acceder a
sus datos y recibir sus respuestas, con las colas, puertos y árbitros
locales detrás de ella (punto 2 del plan). Pide además mantener global la
identidad del comando y que ningún grupo dé por terminada una instrucción
con trabajo en otro (punto 3); que la disponibilidad identifique al
propietario de los datos (punto 5); y que drain se reúna desde los grupos
(punto 7). Atiende O2 (recursos locales detrás de un contrato) y O3 (el
experimento de la 4.7 y T1–T3 sustituyen lo que hay detrás de la
frontera).

## Estado de partida

- `VectorEngine` guardaba vectores planos de lanes, LRFs, slices de
  disponibilidad y demultiplexores, y conectaba cada unidad global con
  cada LRF por índice.
- VLSU, SlideUnit, MaskUnit, CollectiveUnit y el registro de comandos
  indexaban `slices[lane]` directamente.
- `TaskDistributor` contaba en un único total los fragmentos de todas las
  lanes.

## LaneCluster

`LaneCluster` (`vpu/cluster/lane_cluster.{hh,cc}`) contiene, para las
lanes de su grupo, la `AraLane` y el LRF de cada una, sus slices de
disponibilidad y el demultiplexor de su endpoint. Fuera del grupo nadie
los indexa. Su contrato:

| Aspecto | Operaciones | Quién las usa |
| --- | --- | --- |
| Trabajo | `expectTask(task, fragments, fpContext)`, `acceptLaneTask(LaneTask)`; emite `ClusterCompletion` | `TaskDistributor` |
| Datos | `bindGlobalRequester(lane, port)` (construcción), `wakeupVrf(lane)`, `predicateReceiver(lane)`; respuestas por los `ResponsePort` recibidos al construir | VLSU, SlideUnit, MaskUnit, CollectiveUnit |
| Disponibilidad | Crea una slice por lane y la registra en el directorio | Secuenciador y unidades, a través del directorio |
| Red | `bindNetwork(network, …)` registra un endpoint por lane (construcción) | `VectorEngine` |
| Drain | `isIdle()`: lanes, LRFs, slices y partes de tareas pendientes | `VectorEngine::isIdle` |

`VectorEngine` guarda un `LaneCluster` por grupo y resuelve una lane con
`clusterOf(lane)`, que pregunta a `LanePlacement`.

**Lo que no cambia.** Las estadísticas de lanes y LRFs siguen colgando de
`VectorEngine` con su `LaneId` global (`lane3`, `lrf3`), y el orden de
las entradas de cada LRF es el mismo (lane, VLSU, slide, máscara,
colectiva). Las unidades globales siguen siendo una por VPU, como en Ara.
AraXL las replica por clúster; esa decisión es de la 4.7.

## Directorio de disponibilidad por propietario

`AvailabilityDirectory` (`vpu/register_file/availability_directory.{hh,cc}`)
sustituye al vector de slices que recibían las unidades y el registro de
comandos:

- `readable`, `writable` y `releaseMemory` sobre una palabra se envían a
  la slice de su propietario (`ownerOf(word)`);
- `open` y `close` dan de alta y de baja un comando en todas las slices,
  en el mismo orden;
- `enabled()` indica si hay riesgos por rangos; `validate()` exige una
  slice por lane o ninguna.

**Propietario de los datos.** `DataOwner` (`common/vrf_types.hh`) tiene
una clase y un índice. Hoy sólo existe `Lane`, con el `LaneId` que da el
mapper, y cada `WordAvailability` informa de su propietario con
`owner()`. No se reservan clases vacías.

**Productor que no es una lane** (requisito T1–T3 de 3.3/3.7). Para el
motor de T3 con C residente, el recorrido sería:

1. Una clase `Engine` en `DataOwner` y una slice registrada por el motor
   en el directorio.
2. `ownerOf` consulta qué registros y rangos tiene el motor; si la copia
   vigente de C está en él, la palabra le pertenece.
3. El secuenciador da de alta los comandos en todas las slices, también
   la del motor; un lector RVV de C consulta la slice del motor y espera
   su publicación (materialización en el VRF o invalidación).
4. El motor publica sus escrituras como hoy un LRF, con `VrfAccessKey`.

Ni el secuenciador ni las unidades cambian: siguen preguntando por una
palabra.

**Tiempo.** La consulta es inmediata, como antes de la 3.7. Con varios
grupos y transporte entre ellos, una consulta remota podría llegar con
retraso; ése es el punto de sustitución.

## Terminación en dos niveles

1. Al aceptar una tarea aritmética, `TaskDistributor` cuenta sus
   fragmentos por grupo y anuncia a cada grupo con fragmentos cuántos
   tendrá (`expectTask`). El anuncio llega antes que el primer
   fragmento, que se envía en un ciclo posterior.
2. Cada grupo reúne las `LaneCompletion` de sus lanes: comprueba estado y
   flags FP y acumula los flags. Cuando termina su último fragmento,
   libera su estado y emite una `ClusterCompletion` (`common/
   lane_completion.hh`) con la tarea, el grupo, los fragmentos y los
   flags.
3. El distribuidor da la tarea por terminada cuando han informado todos
   los grupos con fragmentos y entonces informa al secuenciador.

Con un grupo, la `ClusterCompletion` llega en la misma llamada que la
última `LaneCompletion`, y el cierre sigue ocurriendo en el ciclo
siguiente. El estado por grupo está acotado por las tareas activas del
distribuidor (`max_active_commands`).

La comprobación de que una lane no completa un fragmento rechazado pasa
al grupo, que sólo acepta finalizaciones de tareas anunciadas y hasta su
número de fragmentos. Un error así se detecta como exceso de
finalizaciones, no en el momento del rechazo.

## Qué sigue siendo global

- Identidad del comando, dependencias, retirada y estado RVV: secuenciador
  y scoreboard.
- VLSU, SlideUnit, MaskUnit y CollectiveUnit, con un agente por lane;
  llegan a los LRF a través del grupo de cada lane.
- Faults: sólo los produce la VLSU, que es global.
- La red: un endpoint por lane, con `LaneId` global en los paquetes.

## Interfaces

| Cambio | Archivo |
| --- | --- |
| `LaneCluster` (nuevo) | `vpu/cluster/lane_cluster.{hh,cc}`, `SConscript` |
| `AvailabilityDirectory` (nuevo) | `vpu/register_file/availability_directory.{hh,cc}`, `vpu/register_file/SConscript` |
| `DataOwner`; `WordAvailability::owner()` | `common/vrf_types.hh`, `vpu/register_file/word_availability.hh` |
| Registro de comandos por el directorio | `vpu/register_file/word_availability.{hh,cc}` |
| `ClusterCompletion` | `common/lane_completion.hh` |
| Anuncio por grupo y `recvCompletion(ClusterCompletion)` | `frontend/task_distributor.{hh,cc}` |
| Las unidades reciben el directorio | `vpu/vlsu/ara_vlsu`, `vpu/slide/slide_unit`, `vpu/mask/mask_unit`, `vpu/collective/collective_unit` |
| Construcción, enlace, drain y destrucción por grupos | `vector_engine.{hh,cc}` |

No hay parámetros nuevos. Hay estadísticas nuevas por grupo
(`clusterN`): `accepted` y `completed` cuentan partes de tareas, y
`fragmentsCompleted` los fragmentos reunidos.

## Fuera de este paquete

- **3.7-C:** plan colectivo en dos niveles, bytes de la VLSU por grupo y
  revisión de cierre con ocho lanes en dos grupos.
- **4.7:** latencia y capacidad en la frontera, recursos y unidades por
  grupo, red entre grupos.

## Comprobación registrada el 26 de noviembre de 2026

`scons build/RISCV/gem5.opt` compila sin errores ni warnings, y
clang-format no propone cambios en las líneas modificadas.

| Ejecución | Resultado | Frente a la 3.7-A |
| --- | --- | --- |
| Regresión del hito 2, por defecto | 13/13 PASS | 28 `stats.txt` idénticos salvo las líneas de grupo |
| Regresión, rangos, solapamiento, 4 tareas, 4 bloques y 4 paquetes | 13/13 PASS | Idénticos salvo las líneas de grupo |
| Lo anterior + `range_slides` | 13/13 PASS | Idénticos salvo las líneas de grupo |
| Prueba de máscaras t1–t15, 23 configuraciones y 3 con varios grupos | PASS | 27 `stats.txt` (con `native`) idénticos salvo las líneas de grupo |

Con 4 lanes en 2 grupos, el grupo 0 reúne 13 partes de tareas con 44
fragmentos y el grupo 1, 12 partes con 40; los 84 coinciden con
`distributor.fragmentsCompleted`. Todas las simulaciones terminan con la
VPU vacía, que el destructor comprueba. La ejecución `native` (sin VPU)
sigue fallando en t6 y t15, como en las fases anteriores.

[plan-37]: <../Plan de evolución - Hitos 2 a 5.md#fase-37-preparación-para-clusterización>
