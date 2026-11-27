# Fase 3.7: revisión de las fronteras de clúster

Revisión de cierre que pide la fase 3.7 del [plan de evolución][plan-37]:
seguir una carga, una cadena aritmética, una operación colectiva y un
store con ocho lanes en dos grupos de cuatro. Para cada paso identifica
los mensajes locales y entre grupos, el propietario de cada dato, la
finalización global y el comportamiento ante retry, fault y drain.

Es una **revisión de contratos propuesta al equipo**. No acredita un
sistema multiclúster: en la fase 3.7 varios grupos sólo describen la
agrupación, con los recursos comunes y la red plana. La evidencia de que
el recorrido con un grupo funciona a través de las fronteras está en las
comprobaciones de la [3.7-A][f37a], la [3.7-B][f37b] y la [3.7-C][f37c];
el cierre de la fase requiere que el equipo la dé por suficiente.

## Organización

| Pieza | Ámbito | Qué contiene o decide |
| --- | --- | --- |
| `LanePlacement` | Global | Grupo de cada lane y su posición en él |
| `CommandQueue`, `AraSequencer`, scoreboard | Global | Identidad del comando, dependencias, barreras, retirada, faults |
| `TaskDistributor` | Global | Reparto de tareas aritméticas y terminación en dos niveles |
| `LaneCluster` | Por grupo | Lanes, LRFs, slices de disponibilidad y endpoints de sus lanes |
| `AvailabilityDirectory` | Global | Encamina cada consulta a la slice del propietario de la palabra |
| VLSU, SlideUnit, MaskUnit, CollectiveUnit | Global, un agente por lane | Llegan a cada LRF a través del grupo de la lane |
| `VectorInterconnect` | Global | Red plana; atribuye el tráfico a dentro o entre grupos |

## Ejemplo

8 lanes en 2 grupos (grupo 0: lanes 0–3; grupo 1: lanes 4–7), VLEN =
1024, SEW = 32, LMUL = 1 y `vl` = 32. Cada registro tiene 16 palabras de
8 bytes con dos elementos cada una, y la palabra w está en la lane
w mod 8 (`word_striped`):

| Elementos | Palabras | Lanes | Grupo |
| --- | --- | --- | --- |
| 0–7 | 0–3 | 0–3 | 0 |
| 8–15 | 4–7 | 4–7 | 1 |
| 16–23 | 8–11 | 0–3 | 0 |
| 24–31 | 12–15 | 4–7 | 1 |

```
vle32.v    v1, (a0)
vadd.vv    v2, v1, v1
vmul.vx    v3, v2, a1
vredsum.vs v4, v3, v5     # hipotética: ningún comando crea aún un
                          # trabajo colectivo (3.6-C)
vse32.v    v3, (a2)
```

Con los riesgos por rangos habilitados, cada lane tiene una slice de
disponibilidad en su grupo y el propietario de cada palabra es su lane
(`DataOwner::Lane`).

## Recorrido

### 1. Carga `vle32.v v1`

| Paso | Mensaje | Ámbito |
| --- | --- | --- |
| Admisión | `VectorCommand` → secuenciador → `MemoryTask` a la VLSU | Global |
| Direcciones | Bloques en orden de programa; backend de memoria; `addressesChecked` al secuenciador | Global |
| Datos | Una `VrfWriteRequest` por palabra, con su `VrfAccessKey`, al LRF de la lane propietaria a través de su grupo; `WriteAck` de vuelta | 8 palabras a cada grupo |
| Disponibilidad | El LRF publica cada palabra escrita en la slice de su lane | Local al grupo propietario |
| Final | `UnitCompletion` de la VLSU al secuenciador cuando se cierran todos sus bloques | Global |

`vlsu.vrfWriteBytes` atribuye 64 bytes a cada grupo. La VLSU no usa la red
para llegar a los LRF: su puerto con cada LRF es el **punto donde un
sistema con varios grupos pondría el transporte** de los datos a sus
propietarios, o los puertos de memoria por grupo (4.7).

### 2. Cadena aritmética `vadd.vv v2` → `vmul.vx v3`

| Paso | Mensaje | Ámbito |
| --- | --- | --- |
| Reparto | El distribuidor cuenta los fragmentos por grupo y anuncia a cada uno los suyos (`expectTask`); después envía cada `LaneTask` (`acceptLaneTask`) | Control hacia ambos grupos |
| Operandos | Cada lane lee sus palabras de `v1` (o `v2`) en su propio LRF cuando su slice las da por legibles | Local a la lane |
| Resultado | La lane escribe `v2` (o `v3`) en su LRF y lo publica en su slice | Local a la lane |
| Final por grupo | El grupo reúne las `LaneCompletion` de sus lanes y emite una `ClusterCompletion` con los flags FP acumulados | Grupo → distribuidor |
| Final global | La tarea termina cuando han informado los dos grupos; el distribuidor avisa al secuenciador | Global |

Los datos de una tarea aritmética nunca salen de su lane, así que no hay
tráfico de datos entre grupos. El escalar `a1` viaja capturado en el
comando. El chaining (`vmul` empieza antes de que `vadd` termine) se
resuelve palabra a palabra en la slice de cada lane. **Ningún grupo da
por terminada la instrucción**: sólo el distribuidor, con las dos partes.

Si la operación estuviera enmascarada, MaskUnit leería las palabras de
`v0` en la lane que las posee y enviaría los predicados por la red a las
lanes consumidoras. Esos paquetes `Predicate`, como los `RegisterMove`
de las slides, sí cruzan de grupo: en la prueba de máscaras con 8 lanes
en 2 grupos, la red entrega 60 predicados y 45 movimientos de slides, y
32 de esos 105 paquetes van entre grupos.

### 3. Colectiva `vredsum.vs v4, v3, v5` (hipotética)

La raíz es la lane que posee el elemento 0 de `v4`: la lane 0, en el
grupo 0. Las raíces de grupo son las lanes 0 y 4.

| Paso | Mensaje | Ámbito |
| --- | --- | --- |
| Fase local | Cada agente lee sus palabras de `v3` en su LRF (a través de su grupo); la lane 0 lee también `v5[0]` | Local a la lane |
| Árbol del grupo 0 | 1 → 0, 3 → 2, 2 → 0 (`Contribution`) | Dentro del grupo 0 |
| Árbol del grupo 1 | 5 → 4, 7 → 6, 6 → 4 | Dentro del grupo 1 |
| Entre grupos | 4 → 0 | Un paquete entre grupos |
| Final | La lane 0 escribe el elemento 0 de `v4` en su LRF; `UnitCompletion` al secuenciador | Local y global |

Cada receptor reserva un hueco por hijo esperado antes de aceptar su
contribución (`reserveReception`). Con raíz 0, el árbol plano de la 3.6-C
ya coincide con éste; con otra raíz el plano cruzaría de grupo más veces
y el de dos niveles sigue cruzando sólo C − 1 (véase la [3.7-C][f37c]).

### 4. Store `vse32.v v3`

| Paso | Mensaje | Ámbito |
| --- | --- | --- |
| Datos | Una `VrfReadRequest` por palabra al LRF propietario, cuando su slice la da por legible; la respuesta vuelve a la VLSU | 8 palabras de cada grupo |
| Memoria | El bloque reunido va al backend; `StoreAck` | Global |
| Final | `UnitCompletion` al secuenciador | Global |

`vlsu.vrfReadBytes` atribuye 64 bytes a cada grupo. El orden de memoria
frente a la carga y los faults siguen las reglas de la 3.4-C y la 3.5,
que no dependen de dónde estén las palabras.

## Retry, fault y drain

**Retry.** Cada frontera rechaza sin consumir estado:
- una lane ocupada devuelve `Retry` a `acceptLaneTask` y el distribuidor
  reintenta ese fragmento; el anuncio al grupo no se repite;
- un receptor sin hueco rechaza la contribución en `reserveReception` y el
  agente emisor conserva su parcial y reintenta;
- la VLSU, CollectiveUnit y el backend de memoria rechazan tareas o
  bloques con `Retry` cuando no tienen capacidad.

**Fault.** Sólo los produce la VLSU, que es global. Si la carga falla por
traducción en el elemento 20 (palabra 10, lane 2, grupo 0):
- los bloques anteriores terminan y los posteriores se cancelan (3.4-B);
- `vadd` no ha empezado: la barrera de la 3.5-A no deja empezar nada con
  efectos detrás de una memoria cuyas direcciones no se han comprobado;
- el secuenciador cierra los comandos posteriores como `Cancelled`; el
  de la carga y los que ya tenían sus rangos abiertos se dan de baja con
  descarte en todas las slices de todos los grupos, a través del
  directorio;
- Minor recibe el fault con `vstart` = 20.

Un error de acceso tardío sigue la tabla de la 3.5-C, que tampoco depende
de los grupos.

**Drain.** `VectorEngine::isIdle` pregunta a la cola de comandos, al
secuenciador, al distribuidor, a las unidades globales, a la red, al
backend y a cada grupo. Un grupo sólo está vacío sin partes de tareas
anunciadas pendientes y con sus lanes, LRFs y slices vacíos.

## Reservas y recursos

| Recurso | Dónde vive | Quién reserva y libera |
| --- | --- | --- |
| Entradas de los LRF y bancos | Grupo | El árbitro de cada LRF concede; la respuesta libera |
| Colas de tareas de cada lane | Grupo | `acceptLaneTask`; se liberan al completar el fragmento |
| Slices de disponibilidad | Grupo | Alta y baja por el directorio; publicación por el LRF |
| Partes de tareas anunciadas | Grupo | Acotadas por `max_active_commands` |
| Bloques, tareas y paquetes de memoria | VLSU y backend, globales | Su capacidad; `Retry` si no hay sitio |
| Huecos de recepción de la red | Receptor | `reserveReception` antes de entregar |

## Puntos de sustitución

Lo que cambiaría una organización con varios grupos y recursos propios
(4.7), sin cambiar quién emite cada mensaje ni su identidad:

| Frontera | Hoy | Sustitución |
| --- | --- | --- |
| Distribuidor → grupo | Llamada síncrona | Mensajes con latencia (reparto en log2 C pasos, como AraXL) |
| `ClusterCompletion` | Llamada síncrona | Mensaje con latencia |
| Directorio de disponibilidad | Consulta inmediata | Consulta o publicación remota con retraso |
| VLSU ↔ LRF | Puerto directo por lane | Transporte a los propietarios o puertos de memoria por grupo |
| Red | Plana, tráfico atribuido por grupo | Jerárquica o anillo entre grupos |
| Plan colectivo | Árbol en dos niveles | Anillo (T1) u otro árbol |
| Unidades globales | Una por VPU | Réplica por grupo, si la 4.7 lo decide |

## Lo que no se ha comprobado

- Ningún programa activa CollectiveUnit; el plan de dos niveles sólo se
  ha contrastado con un modelo del algoritmo.
- Los faults de acceso tardíos no se han ejecutado (3.5-C).
- Con varios grupos sólo cambian las estadísticas: no hay latencia ni
  capacidad entre grupos que ejercitar.

[plan-37]: <../Plan de evolución - Hitos 2 a 5.md#fase-37-preparación-para-clusterización>
[f37a]: <Fase 3.7-A - Ubicación de lanes en grupos.md>
[f37b]: <Fase 3.7-B - Frontera del grupo de lanes.md>
[f37c]: <Fase 3.7-C - Colectivas en dos niveles y memoria por grupo.md>
