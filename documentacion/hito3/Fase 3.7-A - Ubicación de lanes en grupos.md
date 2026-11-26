# Fase 3.7-A: ubicación de lanes en grupos

Primer paquete de la fase 3.7 del [plan de evolución][plan-37]. La
propuesta se aprobó el 26 de noviembre de 2026 con tres paquetes:

- **3.7-A:** ubicación, configuración y métricas por grupo (este
  documento).
- **3.7-B:** frontera del grupo: `LaneCluster`, directorio de
  disponibilidad por propietario y terminación en dos niveles.
- **3.7-C:** colectivas en dos niveles, memoria por grupo y revisión de
  cierre con ocho lanes en dos grupos.

Estado: implementado, compilado y ejecutado. Con un grupo los tiempos son
idénticos a la 3.6-C; con varios, también, porque la agrupación sólo es
descriptiva en esta fase.

## Objetivo

La fase 3.7 pide separar la identidad lógica de una lane de su ubicación,
con una configuración que relacione lanes y grupos, validada, y con
métricas por grupo y agregadas (puntos 1 y 8 del plan). Atiende O2
(distinguir lo local de lo remoto), O3 (preparar el experimento de
clústeres de la 4.7 y las plantillas T1–T3) y O6 (tráfico atribuido por
grupo).

La referencia es AraXL, porque Ara no tiene clústeres: grupos contiguos de
NrLanes lanes, con los primeros elementos en el clúster 0 (véase la
[revisión del RTL de AraXL][t1t3]).

## Decisiones

Tomadas el 26 de noviembre de 2026 junto con la propuesta:

- **Elegir si se clusteriza.** `num_clusters = 1` (por defecto) es la VPU
  sin clusterizar. No hay dos caminos de código, plano y clusterizado: un
  grupo es el caso degenerado de las mismas estructuras.
- **Asignación por bloques contiguos** del mismo tamaño, como AraXL. Una
  lista explícita lane → grupo queda descartada por ahora; la validación
  ya no depende de que la asignación sea contigua, de modo que añadirla
  sólo cambiaría la construcción.
- **Varios grupos admitidos como descripción.** Con `num_clusters > 1` los
  recursos siguen siendo comunes; sólo cambian las métricas. La 4.7
  advierte que dos etiquetas sobre el mismo crossbar no demuestran
  clusterización, y esta configuración no se presenta como tal.
- **Disponibilidad entre grupos inmediata**, como hoy; es un punto de
  sustitución de la 3.7-B.
- **Colectivas con un solo plan** en dos niveles (3.7-C): con un grupo su
  árbol local es el árbol de Ara actual, sin selección de plan.

## Ubicación

`LanePlacement` (`common/lane_placement.{hh,cc}`) define `ClusterId` y
ofrece `clusterOf(lane)`, `lanesOf(cluster)`, `sameCluster(a, b)`,
`numLanes()` y `numClusters()`.

- `LaneId` sigue siendo global e inequívoco: lo usan el mapper, las
  tareas, la red y las confirmaciones. `AddressMapper` no cambia.
- Ningún módulo debe deducir el grupo con aritmética propia sobre
  `LaneId`; debe preguntar a `LanePlacement`.
- Con L lanes y C grupos, el grupo c tiene las lanes
  [c·L/C, (c+1)·L/C).

**Validación** (`fatal` al construir la VPU): `num_clusters ≥ 1`, que
divida a `num_lanes`, que ningún grupo quede vacío y que cada lane
pertenezca exactamente a un grupo.

## Mapeo de elementos con dos grupos

El requisito T1–T3 de 3.7/4.7 pide una política que reparta elementos en
bloques de NrLanes por clúster. `word_striped` ya lo hace con grupos
contiguos: la palabra w va a la lane w mod L. Con 8 lanes en dos grupos,
VLEN = 1024 bits y palabras de 8 bytes (16 palabras por registro):

| Palabras del registro | Lanes | Grupo |
| --- | --- | --- |
| 0–3 | 0–3 | 0 |
| 4–7 | 4–7 | 1 |
| 8–11 | 0–3 | 0 |
| 12–15 | 4–7 | 1 |

AraXL reparte bloques de elementos; aquí se reparten palabras de la lane,
independientes de EEW. La diferencia es la ya registrada para la
disposición del VRF (estudio de la 4.2), no una nueva. Por eso no se crea
otra política de mapeo.

## Configuración

| Capa | Nombre |
| --- | --- |
| `VectorEngine.py` | `num_clusters` (por defecto 1) |
| `configuration.py` | `VrfConfiguration.num_clusters`, `--vpu-set=vrf.num_clusters=N` |
| C++ | `VpuParameters::numClusters`; `VectorEngine::placement` |

## Métricas de red por grupo

`InterconnectStats` recibe `LanePlacement` y añade:

| Estadística | Significado |
| --- | --- |
| `intraClusterPackets`, `intraClusterBytes` | Entregados con origen y destino en el mismo grupo |
| `interClusterPackets`, `interClusterBytes` | Entregados entre grupos distintos |
| `clusterPackets`, `clusterBytes` | Matrices grupo origen × grupo destino |

Intra más inter suman `completed` y `deliveredBytes`. Los `local*` y
`remote*` existentes siguen comparando lanes (origen igual o distinto del
destino). Las nuevas sólo atribuyen el tráfico: no implican un transporte
distinto entre grupos, que llegará con la 4.7.

## Interfaces

| Cambio | Archivo |
| --- | --- |
| `ClusterId` y `LanePlacement` (nuevo) | `common/lane_placement.{hh,cc}`, `common/SConscript` |
| `numClusters` | `common/vpu_parameters.hh` |
| Parámetro `num_clusters` | `VectorEngine.py`, `configuration.py` |
| Construcción de `placement` | `vector_engine.{hh,cc}` |
| Métricas `intraCluster*`, `interCluster*` y `cluster*` | `vpu/interconnect/interconnect_stats.{hh,cc}` |

## Fuera de este paquete

- **3.7-B:** `LaneCluster`, directorio de disponibilidad por propietario
  (`DataOwner`) y terminación por grupo.
- **3.7-C:** plan colectivo en dos niveles, bytes de la VLSU por grupo y
  revisión de cierre.
- **4.7:** red entre grupos, recursos por grupo, VLSU distribuida y
  latencia del reparto de comandos.

## Comprobación registrada el 26 de noviembre de 2026

`scons build/RISCV/gem5.opt` compila sin errores ni warnings, y
clang-format no propone cambios en las líneas modificadas.

| Ejecución | Resultado | Frente a la 3.6-C |
| --- | --- | --- |
| Regresión del hito 2, por defecto | 13/13 PASS | 28 `stats.txt` idénticos salvo las líneas de grupo |
| Regresión, rangos, solapamiento, 4 tareas, 4 bloques y 4 paquetes | 13/13 PASS | Idénticos salvo las líneas de grupo |
| Lo anterior + `range_slides` | 13/13 PASS | Idénticos salvo las líneas de grupo |
| Prueba de máscaras t1–t15, 23 configuraciones de la VPU | PASS | 24 `stats.txt` (con `native`) idénticos salvo las líneas de grupo |
| Máscaras con 2 lanes en 2 grupos, rangos y `range_slides` | PASS | Idéntica a la misma configuración con un grupo |
| Máscaras con 4 lanes en 2 grupos, VLEN 512, rangos y `range_slides` | PASS | Idéntica a la misma configuración con un grupo |
| Máscaras con 4 lanes en 4 grupos, VLEN 512 | PASS | — |

Con 4 lanes en 2 grupos viajan 99 paquetes: 43 dentro del grupo y 56
entre grupos (63 y 69 bytes; matriz 29/41/15/14). Con 2 lanes en 2 grupos,
los 81 paquetes cruzan de grupo. En todas las ejecuciones intra más inter
coincide con los totales. `num_clusters=3` con 4 lanes y `num_clusters=0`
terminan con su `fatal`. La ejecución `native` (sin VPU) sigue fallando en
t6 y t15, como en las fases anteriores.

[plan-37]: <../Plan de evolución - Hitos 2 a 5.md#fase-37-preparación-para-clusterización>
[t1t3]: <Requisitos de T1-T3 para las fronteras del hito 3.md>
