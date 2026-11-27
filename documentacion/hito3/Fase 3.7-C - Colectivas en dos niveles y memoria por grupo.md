# Fase 3.7-C: colectivas en dos niveles y memoria por grupo

Tercer paquete de la fase 3.7 del [plan de evolución][plan-37], dentro de
la propuesta aprobada el 26 de noviembre de 2026 (véanse la
[3.7-A](<Fase 3.7-A - Ubicación de lanes en grupos.md>) y la
[3.7-B](<Fase 3.7-B - Frontera del grupo de lanes.md>)). La revisión de
cierre con ocho lanes en dos grupos está en
[Fase 3.7 - Revisión de las fronteras de clúster][revision].

Estado: implementado, compilado y ejecutado. Los tiempos son idénticos a
la 3.7-B con uno y con varios grupos. El plan colectivo **no se ha
ejecutado**: ningún comando crea todavía un trabajo colectivo (3.6-C).

## Objetivo

La fase 3.7 pide que las operaciones colectivas puedan reunir primero
contribuciones locales y después entre grupos (punto 5 del plan), y que
la memoria separe la generación de accesos del transporte de datos a sus
propietarios, que pueden estar en varios grupos (punto 6). Atiende O2
(tráfico local frente a remoto), O3 (el árbol de dos niveles de AraXL) y
O6 (bytes de memoria atribuidos por grupo).

## Plan colectivo en dos niveles

`CollectiveCombinePlan` (`vpu/collective/collective_unit.{hh,cc}`) recibe
ahora `LanePlacement` y es un único plan en dos niveles:

1. **Dentro del grupo:** árbol binario de Ara entre las lanes del grupo,
   hasta la raíz del grupo.
2. **Entre grupos:** el mismo árbol entre las raíces de los grupos, hasta
   la raíz global.

La raíz de cada grupo es la lane que ocupa en él la misma posición que la
raíz global en el suyo; AraXL usa la lane 0 de cada clúster. Las lanes se
numeran relativas a la raíz de su grupo y los grupos relativos al de la
raíz global, de modo que la raíz puede ser cualquier lane.

| Propiedad | Valor |
| --- | --- |
| Envíos entre grupos por trabajo | C − 1, siempre |
| Profundidad (`depth()`) | ⌈log2 n⌉ + ⌈log2 C⌉, con n lanes por grupo |
| Huecos de recepción de una lane | Como mucho `depth()` |
| Un grupo (C = 1) | El árbol de Ara de la 3.6-C, nodo a nodo |

**Por qué un solo plan.** Con un grupo, el segundo nivel no tiene pasos y
la numeración local coincide con la global, así que no hace falta elegir
entre dos planes. CollectiveUnit, sus mensajes (`Contribution` con
`TransferKey` = tarea y lane origen), sus reservas y su contabilidad no
cambian.

**Cuándo difiere del árbol plano.** Con `word_striped`, el elemento 0 de
un registro cae en la lane 0 siempre que las palabras por registro sean
múltiplo del número de lanes (por ejemplo, VLEN = 1024 con 8 lanes). Con
raíz 0 y grupos contiguos de tamaño potencia de dos, el árbol plano de
Ara ya es jerárquico: los dos planes coinciden. Difieren con otra raíz:
con 8 lanes en 2 grupos y raíz 5, el árbol plano cruza de grupo en tres
envíos, y el de dos niveles en uno (1 → 5).

**Orden.** El plan sólo sirve para combinaciones sin orden. Una reducción
FP ordenada (`Sequential`) recorrería los elementos por índice, grupo a
grupo; sigue rechazada por `validateTask` y queda para la 4.4.

**Comprobación del algoritmo.** Sin un programa que active la unidad, se
contrastó un modelo del algoritmo (no el C++) con 1, 2, 3, 4 y 8 grupos
de hasta 16 lanes y todas las raíces:
- cada lane llega a la raíz sin ciclos;
- los hijos de cada lane coinciden con las lanes que la tienen de padre;
- hay C − 1 envíos entre grupos;
- con un grupo, padres, hijos y profundidad son los de la 3.6-C.

## Memoria por grupo

La VLSU sigue siendo global, como en la 3.4-A: genera las direcciones en
orden de programa y forma bloques para toda la VPU. Desde la 3.7-B llega
al LRF de cada lane a través de su grupo (`bindGlobalRequester`,
`wakeupVrf`), con una petición por palabra y su `VrfAccessKey`. Una carga
reparte sus palabras entre los grupos propietarios, y un store las reúne
de ellos, sin que cambien el orden de memoria, los faults ni la
contabilidad por comando.

Esta fase atribuye esos bytes a cada grupo:

| Estadística | Significado |
| --- | --- |
| `vlsu.vrfReadBytes::clusterN` | Bytes de palabras del VRF leídas para stores, por grupo propietario |
| `vlsu.vrfWriteBytes::clusterN` | Bytes de palabras del VRF escritas por cargas, por grupo propietario |

Se cuentan al llegar la respuesta de lectura o la confirmación de
escritura de cada palabra, con el tamaño del acceso. Incluyen los bytes
de elementos inactivos dentro de la palabra, que viajan con byte enable a
cero. Un bloque descartado tras un fault no los cuenta.

No hay puertos de memoria por grupo: siguen aplazados a la 4.7, como se
decidió en la 3.4-A. Con varios puertos, cada grupo tendría su parte de
los bloques; las estadísticas nuevas miden ya cuánto tráfico tendría cada
uno.

## Ubicación de una lane en su grupo

`LanePlacement::indexInCluster(lane)` devuelve la posición de la lane en
`lanesOf(clusterOf(lane))`. La usan el plan colectivo, para colocar las
raíces, y `LaneCluster`, para indexar sus recursos (antes buscaba con
`lower_bound`). La validación de la 3.7-A comprueba también esa tabla.

## Interfaces

| Cambio | Archivo |
| --- | --- |
| `indexInCluster` | `common/lane_placement.{hh,cc}`, `vpu/cluster/lane_cluster.cc` |
| Plan en dos niveles; CollectiveUnit recibe `LanePlacement` | `vpu/collective/collective_unit.{hh,cc}` |
| `vrfReadBytes` y `vrfWriteBytes`; la VLSU recibe `LanePlacement` | `vpu/vlsu/ara_vlsu.{hh,cc}` |
| Construcción | `vector_engine.cc` |

No hay parámetros nuevos.

## Fuera de este paquete

- **4.4:** primera reducción que active CollectiveUnit, orden `Sequential`
  y fase local en las lanes.
- **4.7:** red entre grupos, latencias y capacidades en la frontera,
  puertos de memoria y unidades por grupo.

## Comprobación registrada el 27 de noviembre de 2026

`scons build/RISCV/gem5.opt` compila sin errores ni warnings, y
clang-format no propone cambios en las líneas modificadas.

| Ejecución | Resultado | Frente a la 3.7-B |
| --- | --- | --- |
| Regresión del hito 2, por defecto | 13/13 PASS | 28 `stats.txt` idénticos salvo las líneas nuevas |
| Regresión, rangos, solapamiento, 4 tareas, 4 bloques y 4 paquetes | 13/13 PASS | Idénticos salvo las líneas nuevas |
| Lo anterior + `range_slides` | 13/13 PASS | Idénticos salvo las líneas nuevas |
| Prueba de máscaras t1–t15, 23 configuraciones y 3 con varios grupos | PASS | 27 `stats.txt` (con `native`) idénticos a la 3.7-A salvo las líneas nuevas |
| Máscaras con 8 lanes, VLEN 1024, rangos y `range_slides`, en 1 y en 2 grupos | PASS | Las dos ejecuciones, idénticas entre sí salvo las líneas de grupo |

Con un grupo, `vrfReadBytes` y `vrfWriteBytes` coinciden con `storeBytes`
y `loadBytes` en la regresión. Con 8 lanes en 2 grupos, la VLSU escribe
2623 + 871 = 3494 bytes y lee 1127 + 485 = 1612, los totales de la
ejecución con un grupo. La red entrega 73 paquetes dentro del grupo y 32
entre grupos, que suman los 105 de la ejecución con un grupo. La
ejecución `native` (sin VPU) sigue fallando en t6 y t15, como en las
fases anteriores.

[plan-37]: <../Plan de evolución - Hitos 2 a 5.md#fase-37-preparación-para-clusterización>
[revision]: <Fase 3.7 - Revisión de las fronteras de clúster.md>
