# Fase 3.6-B: red por clases y contrato de multicast

Segundo paquete de la fase 3.6 del [plan de evolución][plan-36], dentro de
la propuesta aprobada el 25 de noviembre de 2026 (véase la
[3.6-A](<Fase 3.6-A - Chaining y WAR-WAW con slides.md>)). El alcance se
redujo ese mismo día, después de revisar el RTL de Ara:

- **Implementado:** las estadísticas de la red por clase de tráfico.
- **Sólo documentado:** el contrato de multicast. Se implementará con su
  primer usuario; ni las colectivas previstas ni el reparto de `v0` lo
  necesitan.

Estado: implementado, compilado y ejecutado. Las estadísticas nuevas no
cambian ningún tiempo.

## Objetivo

La fase 3.6 pide que la misma interfaz de red transporte máscaras y datos
de clases distintas, con arbitraje y estadísticas comunes. El requisito
T1–T3 de la fase pide además que el transporte admita un destino múltiple
con reserva de recepción por destino ([requisitos T1–T3][t1t3]). Atiende
O2 (la red como recurso finito compartido), O3 (que la red no cierre
plantillas con paneles difundidos) y O6 (atribuir la ocupación de la red
a cada clase).

## Estado de partida

- **Clases.** `TransferKind` tiene `RegisterMove` (slides) y `Predicate`
  (máscaras de MaskUnit). La red ya las trata igual: mismas capacidades,
  mismo servicio y mismo round-robin por origen en cada destino.
- **Estadísticas.** Sólo había totales. No se podía saber qué parte de la
  espera o del tránsito correspondía a slides y qué parte a predicados.

El arbitraje ya era común, así que no se toca. La prioridad por clase y
las redes jerárquicas son trabajo de la 4.7.

## Estadísticas por clase

`InterconnectStats` añade seis vectores con un subíndice por clase
(`registerMove`, `predicate`):

| Estadística | Total del que es desglose |
| --- | --- |
| `kindAttempts` | `attempts` |
| `kindRetries` | `retries` |
| `kindPackets` | `completed` (paquetes entregados) |
| `kindBytes` | `deliveredBytes` |
| `kindAdmissionWaitTicks` | `admissionWaitTicks` |
| `kindTransportTicks` | `transportTicks` |

El observador de `VectorInterconnect` recibe ahora la clase del paquete.
Una red futura sólo tiene que pasarla para mantener estas métricas.
Una clase nueva se añade en `TransferKind`, en `NumTransferKinds` y en
`transferKindName`.

## Revisión del RTL de Ara: la máscara no es multicast

La propuesta inicial preveía repartir `v0` con multicast, «como Ara». La
MASKU de Ara (`hardware/src/masku/masku.sv`, reparto de operandos de
máscara; igual en AraXL) no lo hace así:

1. Reúne `v0` de todas las lanes, lo reordena y prepara **un trozo
   distinto para cada lane** (`mask_queue_d[...][vrf_lane]`), ya
   expandido a habilitación de bytes (`strb_t`).
2. Activa `mask_valid_o[lane]` en todas las lanes con elementos. **Cada
   lane acepta por separado** (`lane_mask_ready_i[lane]`).
3. La entrada de la cola se libera cuando han aceptado todas.

No envía los mismos datos ni exige aceptación conjunta. Nuestra MaskUnit
ya se parece a esto en lo esencial: un envío por palabra destino, con
aceptación independiente, y el buffer de `v0` liberado cuando han salido
todos sus predicados. Por eso el reparto de `v0` no cambia.

Las colectivas previstas tampoco necesitan multicast:

- las reducciones combinan resultados parciales de dos en dos (en Ara,
  entre lanes a través de la SLDU) y escriben un solo destino;
- `vcpop.m` y `vfirst.m` reúnen contribuciones hacia un único resultado.

Los usuarios previsibles son `vrgather.vx/.vi` (5.5, si entra en el
perfil), que difunde un
elemento a todas las posiciones, y los paneles A/B de T1–T3. Implementar
multicast en los hitos 3–5 requiere una propuesta específica
([requisitos T1–T3][t1t3], «Fuera de alcance»).

## Contrato de multicast (sin implementar)

El contrato está pensado para que la red actual pueda admitirlo sin
cambiar los mensajes de las operaciones ni sus receptores.

**Mensaje.** Un `MulticastPacket` tendría:

- una cabecera común: `TaskKey`, `TransferKind`, lane origen,
  `sourceRange` y los datos, iguales para todos los destinos;
- una lista de destinos `{lane, destinationReg, destinationRange,
  transferId}`. Una lane puede aparecer varias veces; sus entregas
  respetan el orden de la lista.

Cada destino recibe un `InterconnectPacket` normal con `TransferKey =
(TaskKey, transferId)`. Así los receptores, la identidad y las
estadísticas por paquete no cambian.

**Reserva y aceptación.** Es todo o nada. La red comprueba primero su
propia capacidad hacia cada destino. Después pide `reserveReception` a
cada receptor en el orden de la lista. Si uno rechaza, deshace las
reservas ya hechas con una nueva llamada `cancelReception(key, kind,
bytes)` y devuelve `Retry`, sin efectos. Sólo implementarían
`cancelReception` los receptores de las clases que se difundan.

- **Alternativa:** una consulta previa `canReserve` en todos los
  receptores. Evita deshacer, pero obliga a que cada receptor separe la
  consulta de la reserva.
- **Descartado:** aceptar por destino de forma independiente. Un emisor
  con parte de los destinos aceptados tendría que conservar el estado de
  los pendientes. Eso equivale a envíos separados, que ya se pueden hacer.

**Transporte en el crossbar.** El origen queda ocupado una sola vez,
`ceil(bytes / sourceBytesPerCycle)` ciclos, como una difusión física. La
capacidad, el servicio y el tránsito se cuentan por destino, como hoy. Una
red de referencia también podría resolverlo con envíos separados, lo que
permite el requisito T1–T3; entonces el coste de inyección se repetiría
por destino, y debería documentarse.

**Contabilidad.** Cada destino registra sus observaciones con su propio
`TransferKey`, así que `kindPackets` y `kindBytes` cuentan bytes
**entregados por destino**. Se añadirían dos contadores, `multicasts` y
`multicastTargets`, y los bytes inyectados una sola vez. El
[plan de benchmarks][bench] distingue ya los bytes por destino de un
multicast de los byte-saltos de la topología.

**Drain.** Un multicast aceptado se comporta como sus envíos por destino:
la red está libre cuando todos se han entregado.

## Interfaces

| Cambio | Archivo |
| --- | --- |
| `NumTransferKinds` y `transferKindName` | `common/interconnect_types.hh` |
| El observador recibe la clase | `vpu/interconnect/vector_interconnect.hh`, `crossbar_interconnect.cc` |
| Estadísticas `kind*` | `vpu/interconnect/interconnect_stats.{hh,cc}` |

No hay parámetros nuevos.

## Fuera de este paquete

- **Multicast implementado**, con su primer usuario y su propuesta.
- **Prioridad por clase** en la red y redes jerárquicas (3.7, 4.7).
- **3.6-C:** trabajo colectivo y ruta del retorno escalar.

## Comprobación registrada el 25 de noviembre de 2026

`scons build/RISCV/gem5.opt` compila sin errores ni warnings, y
clang-format no propone cambios en las líneas modificadas.

| Ejecución | Resultado | Frente a la 3.6-A |
| --- | --- | --- |
| Regresión del hito 2, por defecto | 13/13 PASS | 28 `stats.txt` idénticos salvo las líneas `kind*` |
| Regresión, rangos, solapamiento, 4 tareas, 4 bloques y 4 paquetes | 13/13 PASS | Idénticos salvo `kind*` |
| Lo anterior + `range_slides` | 13/13 PASS | Idénticos salvo `kind*` |
| Prueba de máscaras t1–t15, 23 configuraciones de la VPU | PASS | 24 `stats.txt` (con `native`) idénticos salvo `kind*` |

En las 23 configuraciones de la VPU, la suma de las dos clases coincide
exactamente con cada total (`attempts`, `retries`, `completed`,
`deliveredBytes`, `admissionWaitTicks` y `transportTicks`). En total
viajan 864 paquetes de la clase `predicate`. La ejecución `native` (sin
VPU) sigue fallando en t6 y t15, como en las fases anteriores.

[plan-36]: <../Plan de evolución - Hitos 2 a 5.md#fase-36-ejecución-colectiva-e-interconexión>
[t1t3]: <Requisitos de T1-T3 para las fronteras del hito 3.md>
[bench]: <../Plan de benchmarks.md>
