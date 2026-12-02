# Fase 4.0-B: memoria de la VPU en ráfagas

Segundo paquete de la [fase 4.0][plan-40]. La propuesta se aprobó el 2 de
diciembre de 2026 con el diseño recomendado: los bloques de la VLSU siguen
siendo la unidad de datos y la ráfaga los agrupa. Los valores de Ara se
adoptan como parámetros, no como constantes.

Estado: **implementado y medido.** Con el bus escalado, las razones de
AXPY con 2, 8 y 16 lanes entran en el criterio. Los parámetros siguen
desactivados por defecto hasta que la 4.0 completa pase el criterio. El
tamaño de paquete por defecto se decide en la 4.0-C (véase
[Pendiente](#pendiente)).

## Problema

Hasta ahora, cada acceso de la VPU salía en paquetes independientes de
64 B, con 4 en vuelo y unos 17 ciclos de ida y vuelta: un techo de unos
15 B/ciclo con cualquier ancho de bus. Ara lee cada `vle64` de 4 KiB en 1
o 2 ráfagas AXI que mantienen el puerto ocupado al 93–99 %. La 4.0-A
confirmó que, una vez quitada la espera por la barrera de seguridad, el
transporte es el límite en AXPY.

En gem5 hay además un coste por paquete que AXI no tiene:

- **Crossbar:** cada paquete ocupa la capa `header_latency` (1 ciclo) más
  su tamaño entre el ancho. Con 64 B a 16 B/ciclo, la capa de respuesta
  está ocupada 5 ciclos por cada 4 de datos (como mucho, 12,8 B/ciclo).
- **`SimpleMemory`:** rechaza peticiones mientras transfiere la anterior.
  Con paquetes de 64 B, AXPY con 4 lanes tiene 5 229 reintentos del puerto
  y como mucho 3 paquetes en vuelo.

## Norma y referencia

Es temporización, no semántica RVV: no cambia ningún resultado. La
referencia es el addrgen de Ara (`hardware/src/vlsu/addrgen.sv`, commit
`b97e5e7dd0`):
- una ráfaga abarca como mucho 256 beats del ancho del AXI
  (`max_burst_bytes = 256 << eff_axi_dw_log`);
- se corta en la frontera de 4 KiB;
- el crossbar del SoC admite 4 transacciones pendientes por maestro
  (`MaxMstTrans` = 4 en `ara_soc.sv`).

## Diseño

Parámetros nuevos, todos con `--vpu-set`:

| Parámetro | Por defecto | Qué hace |
| --- | --- | --- |
| `vlsu.burst_max_bytes` | 0 (sin ráfagas) | Bytes como máximo de una ráfaga, cortada en la página. El valor de Ara es 256 × 4·N B. Debe ser al menos `vlsu.max_block_bytes` |
| `memory.packet_bytes` | 0 (la línea) | Corte de los paquetes físicos: potencia de dos, múltiplo de la línea y como mucho la página |
| `memory.max_outstanding_bursts` | 4 | Ráfagas con paquetes en vuelo a la vez; cero, sin límite. Sólo cuenta ráfagas |

1. **Ráfagas en la VLSU.** `AraVLSU::assignBurst` agrupa los bloques
   consecutivos de una tarea. Una ráfaga empieza en un bloque y abarca
   hasta `burst_max_bytes` sin pasar de su página; los bloques siguientes
   que caben enteros en ella le pertenecen. El primero que no, empieza
   otra. Un bloque partido (`splitElement`) no pertenece a ninguna. La
   petición lleva `burstId` y `burstFirst`.
2. **Bloque igual a paquete.** El planificador corta los bloques por
   `packet_bytes` en lugar de por la línea. Con `vlsu.max_block_bytes` y
   `memory.packet_bytes` mayores que la línea, un bloque viaja en un
   paquete de varias líneas dentro de una página. Cada bloque vuelve por
   separado y se reparte al VRF en cuanto llega: el chaining por palabras
   con las cargas se conserva, con granularidad de paquete.
3. **Una traducción por ráfaga.** El backend traduce con la MMU el primer
   bloque de cada ráfaga. Los demás reciben su dirección física sumando su
   desplazamiento virtual, en orden y sin consumir la traducción del
   evento (`sharedTranslations`). Si el primero falla, los demás son más
   jóvenes y se cancelan como cualquier transacción posterior a un fault.
   El fault es el del primer elemento de la ráfaga, como en Ara; un error
   de acceso sigue siendo por paquete (3.5-C).
4. **Límite de ráfagas.** Un paquete de una ráfaga que aún no tiene
   ninguno en vuelo espera si ya hay `max_outstanding_bursts` activas. Los
   de una ráfaga activa no esperan. Para que el límite sea el de ráfagas,
   el perfil sube `vlsu.active_blocks` y `memory.max_outstanding_packets`.
5. **Bloques de store adelantados.** Los bloques de un store reúnen sus
   datos del VRF en paralelo, y uno posterior puede llegar al backend antes
   que el primero de su ráfaga. Entonces no se conoce su ráfaga y se traduce
   con la MMU, como sin ráfagas (`burstFallbackTranslations`). Es correcto
   y poco frecuente: 3 veces en `widths`.
6. **Caché clásica.** No acepta paquetes de varias líneas: con
   `--coherent-l1d`, `riscv_vpu.py` vuelve a paquetes de una línea y lo
   avisa en la salida. `wt` (`AraWriteThroughDCache`) y `sin_caches` sí
   los aceptan.

Estadísticas nuevas: `vlsu.bursts`, `vlsu.burstBlocks`,
`memory.sharedTranslations`, `memory.burstFallbackTranslations`,
`memory.burstLimitWaits` y `memory.peakBurstsInFlight`.

Perfil usado en las medidas (además de la 4.0-A):

```
--vpu-set=vlsu.early_address_check=true
--vpu-set=vlsu.burst_max_bytes=<256·4·N>
--vpu-set=vlsu.active_blocks=64 --vpu-set=memory.max_outstanding_packets=64
--vpu-set=vlsu.max_block_bytes=<P> --vpu-set=memory.packet_bytes=<P>
```

con P = 64, 256 o 1024 y `memory.max_outstanding_bursts` en su valor por
defecto, 4.

## Verificación

- **Regresión del hito 2 con todo desactivado:** los 14 casos pasan con
  ticks idénticos a los de la 4.0-A desactivada (y, por tanto, a los del
  30 de noviembre).
- **Regresión con el perfil, P = 64 y P = 1024:** los 14 casos pasan. Las
  ráfagas se usan en todos: en `widths`, 288 ráfagas, 49 traducciones
  compartidas y 3 de respaldo. `faults` da el fault y el `vstart`
  correctos y `widths-retry` sigue con rechazos del puerto.
- **Campaña pareada:** las mismas 24 variantes gem5 y 5 cargas de la 4.0-A,
  con la 4.0-A sola y con ráfagas y P = 64, 256 y 1024: 480 ejecuciones sin
  errores. Con la 4.0-A sola, cada ROI coincide con el de la campaña de la
  4.0-A; todos los checksums coinciden con los de Ara. Scripts y datos:
  `Informes/Hito4/2026-12-02_Fase_4.0-B/` del espacio de trabajo
  (`campaign_40b.py`, `analyze_40b.py`, `resultados.json`).

## Resultados

Razones Δgem5/ΔAra de AXPY (n = 8192) con el bus escalado, 4.0-A sola →
ráfagas con P = 64 / 256 / 1024:

| Lanes | ΔAra | `wt_bus` | `sin_caches_bus` |
| --- | --- | --- | --- |
| 2 | +98,2 % | 0,48 → 0,58 / 0,85 / 0,96 | 0,65 → 0,65 / 0,85 / 0,95 |
| 8 | −49,0 % | 0,27 → 0,92 / 0,98 / 1,00 | 0,36 → 1,08 / 1,00 / 1,01 |
| 16 | −73,5 % | 0,26 → 0,82 / 0,91 / 0,97 | 0,29 → 0,79 / 0,92 / 0,97 |

n = 1024 y n = 32768 dan lo mismo, con diferencias de hasta 0,08. ROI de AXPY
n = 8192 con 4 lanes y `wt`: 19 641 → 18 365 / 14 020 / 12 841 ciclos;
Ara, 12 530.

Razones dentro de [0,8; 1,25] (todas las variantes, sin VLEN 2048 cuando
|ΔAra| < 2 %):

| Carga | 4.0-A | P = 64 | P = 256 | P = 1024 |
| --- | --- | --- | --- | --- |
| Pathfinder tiny | 2/18 | 5/18 | 5/18 | 5/18 |
| Pathfinder small | 10/21 | 10/21 | 11/21 | 13/21 |
| AXPY n = 1024 | 0/18 | 3/18 | 6/18 | 6/18 |
| AXPY n = 8192 | 0/18 | 3/18 | 6/18 | 6/18 |
| AXPY n = 32768 | 0/18 | 4/18 | 7/18 | 7/18 |

ROI de Pathfinder small con 4 lanes y `wt`: 268 348 → 267 682 / 282 296 /
317 602 ciclos; Ara, 217 992.

## Interpretación

- **Con el bus escalado, AXPY sigue a Ara en las tres lanes** con P = 256
  o 1024 (0,85–1,01). Es el efecto que buscaba el cambio 0 del informe
  pareado, y además corrige 2 lanes (antes 0,48–0,65), que con más paquetes
  en vuelo no se corregía.
- **Con el bus fijo de 16 B no puede escalar**, como era de esperar: la
  razón cae a 0, porque ahora la VPU satura ese bus con cualquier número
  de lanes. Por eso el recuento total sólo llega a 6–7 de 18 en AXPY. Es
  lo que resuelve la 4.0-C con un puerto propio de 4·N B/ciclo.
- **Con `clasica`** la VPU vuelve a paquetes de una línea y su caché sólo
  tiene 4 MSHR: las razones suben (0,45–0,81) pero no llegan.
- **El tamaño de paquete tiene un coste en Pathfinder small:** con P = 1024
  su ROI empeora un 18 %. Un paquete grande ocupa `SimpleMemory` y el bus
  compartido durante 64 ciclos, y las cargas escalares de Minor entre filas
  esperan detrás (causa 3 del informe pareado). En Ara la CPU tiene su
  propio puerto; esto también depende de la 4.0-C.
- **Pathfinder tiny apenas cambia:** lo limita la SlideUnit (4.0-D).

## Pendiente

- **Tamaño de paquete por defecto.** Grande para el caudal (sin cabecera
  por beat), pequeño para no retener a la CPU en un camino compartido. Se
  decide con la 4.0-C, cuando la VPU tenga su propio puerto.
- **`payloadDelay` en las respuestas** (resuelto en la [4.0-C][f40c]). El crossbar entrega la respuesta al
  llegar la cabecera y deja el tiempo de transferencia del dato
  (`payloadDelay`) para que lo pague el receptor, como hacen
  `SimpleMemory` y `AraWriteThroughDCache`. El backend de la VPU no lo
  paga: todo el dato del paquete está disponible al llegar la cabecera.
  Ya ocurría antes con 64 B (4 ciclos a 16 B/ciclo), pero con paquetes
  grandes el adelanto llega a 64 ciclos. Lo fiel a Ara es repartir el
  dato por beats: el byte k disponible a la llegada más ceil((k+1)/ancho)
  ciclos. Conviene hacerlo junto con la 4.0-C.
- **Prueba de la 4.0-A al iniciar el comando**, a medir al cerrar la 4.0.
- **Valor por defecto** de todos los parámetros de la 4.0: al cerrar la
  fase, con la campaña pareada y la regresión.

[plan-40]: <../Plan de evolución - Hitos 2 a 5.md#fase-40-fidelidad-temporal-frente-a-ara>
[f40c]: <Fase 4.0-C - Ruta de memoria y entrega por beats.md>
