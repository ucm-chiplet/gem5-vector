# Fase 4.0-C: ruta de memoria de Ara y entrega por beats

Tercer paquete de la [fase 4.0][plan-40]. La propuesta se aprobó el 2 de
diciembre de 2026, con la ruta como opción de `riscv_vpu.py` y con el paso
sin espera también para los stores vectoriales. Resuelve además la
limitación del `payloadDelay` que dejó la [4.0-B][f40b].

Estado: **implementado y medido.** Con la ruta de Ara y paquetes de 256 B
o más, AXPY sigue a Ara con 2, 8 y 16 lanes en los tres tamaños sin
acelerar la CPU. Todo sigue desactivado por defecto hasta cerrar la 4.0.

## Problema

1. **Un solo bus.** Para que la VPU escalara había que ensanchar
   `SystemXBar` con un envoltorio local (`riscv_vpu_bus.py`), y con él
   también la CPU, cuyas recargas de línea se aceleraban. Ara no tiene ese
   efecto, que exageraba la ganancia de lanes en Pathfinder.
2. **Con `wt`, la VPU salía por el mismo puerto que la L1D escalar**, así
   que no se podía dar a la CPU un enlace estrecho.
3. **El dato no llegaba por beats.** El crossbar entrega una respuesta al
   llegar la cabecera y deja el tiempo de transferencia (`payloadDelay`)
   al receptor. El backend de la VPU no lo pagaba (todo el paquete
   disponible al llegar la cabecera: optimista) y `AraWriteThroughDCache`
   esperaba al paquete entero antes de entregarlo (pesimista). En Ara cada
   beat de 4·N B se escribe en las lanes al llegar.

## Referencia: el sistema de Ara

`ara_system.sv` y `ara_soc.sv` (commit `b97e5e7dd0`):
- CVA6 sale por un AXI de 64 bits (8 B/ciclo), que un `axi_dw_converter`
  ensancha;
- Ara sale por un AXI de 32·N bits (4·N B/ciclo), a través del filtro de
  invalidación de la D$;
- un `axi_mux` une los dos en el bus del sistema, de 4·N B/ciclo, que
  llega a una L2 SRAM de un puerto del mismo ancho.

## Diseño

### Ruta de memoria de Ara (`riscv_vpu.py`)

| Opción | Por defecto | Qué hace |
| --- | --- | --- |
| `--ara-memory-path` | desactivada | Minor llega al bus compartido por su propio enlace; la VPU, directamente |
| `--vpu-port-bytes` | 4·`vrf.num_lanes` | Ancho del bus compartido (`system.membus`) |
| `--cpu-port-bytes` | 8 | Ancho del enlace de Minor (`system.cpu_xbar`, un `L2XBar` con sus latencias por defecto, 1/0/1) |

- La L1I, la L1D y los puertos de Minor se conectan a `cpu_xbar`, que se
  conecta a `membus`. `system_port` sigue en `membus`.
- Si no se da `--mem-bandwidth`, `SimpleMemory` usa el ancho del bus por
  el reloj del sistema (1 GHz), como la L2 de un puerto.
- Con `wt`, `AraWriteThroughDCache` usa su nuevo puerto `vector_mem_side`
  hacia `membus` para los accesos vectoriales y `mem_side` hacia
  `cpu_xbar` para los escalares.
- **No admite `--coherent-l1d`:** dos crossbars coherentes encadenados sin
  una caché entre ellos no propagan los snoops de las cachés clásicas
  (`CoherentXBar` exige snoops exprés en su lado de memoria). La opción se
  rechaza con un error. `clasica` tampoco era un objetivo de fidelidad: su
  caché de datos vectoriales no existe en Ara.
- Sustituye al envoltorio `riscv_vpu_bus.py` y a las variantes `_bus` de
  la campaña.

### `AraWriteThroughDCache`

- **Puerto vectorial propio** (`vector_mem_side`, opcional). Sin
  conectarlo, todo sale por `mem_side` como antes. Conectado, cada puerto
  emite sus accesos y espera su propio reintento (`waitingRetry`,
  `retryAccess` por puerto); los conflictos entre accesos se siguen
  comprobando contra todos los anteriores antes de emitir.
- **Paso sin espera del dato vectorial** (`vector_cut_through`). Un store
  sale a memoria al llegar su cabecera y su paquete lleva el
  `payloadDelay` que queda; una carga se devuelve a la VPU al llegar la
  cabecera de la respuesta, también con el `payloadDelay` que queda.
  `riscv_vpu.py` lo activa cuando la VPU paga los beats
  (`memory.beat_timing`). Los accesos escalares no cambian.

### Entrega por beats (`memory.beat_timing`, desactivado por defecto)

1. El backend registra, por fragmento de una carga, la llegada del primer
   byte (tras la cabecera pendiente) y la del último (tras el
   `payloadDelay`), y pone ambos retardos a cero, como los demás
   receptores. La respuesta a la VLSU lleva esos tramos (`arrivals`).
2. La VLSU calcula para cada palabra la llegada de su último byte,
   repartiendo cada tramo de forma uniforme, y no la ofrece al LRF antes:
   `accessAllowed` la retiene, como un acceso retenido por disponibilidad
   (fase 3.5-B), y se reevalúa cada ciclo. El chaining con la carga sigue
   así al beat, sea cual sea el tamaño del paquete.
3. Los stores de la VPU no cambian: su dato viaja con la petición y lo
   paga quien la recibe.

Estadística nueva: `vlsu.beatWaitCycles` (evaluaciones con una escritura
de carga retenida por beats). `vlsu.rangeWaitCycles` sólo cuenta ahora las
evaluaciones en que no hay ninguna retenida por beats; sin
`beat_timing` es igual que antes.

## Verificación

- **Regresión del hito 2 con todo desactivado:** los 14 casos pasan con
  ticks idénticos a los de la 4.0-A desactivada (y a los del 30 de
  noviembre).
- **Regresión con el perfil completo** (ruta de Ara, beats, ráfagas y
  comprobación anticipada): pasan los 14 casos con paquetes de 256 B y de
  1 KiB sin cachés, y con 256 B y `wt`. Las esperas por beats, las
  traducciones compartidas y los reintentos del puerto (`widths-retry`)
  aparecen en todos; `faults` da el fault y el `vstart` correctos. En la
  configuración, `membus` mide 16 B, `cpu_xbar` 8 B y la memoria va a
  16 GB/s con 4 lanes.
- **Campaña pareada:** `wt` y `sin_caches` con la ruta de Ara, sin
  envoltorio, en los cinco puntos de lanes y VLEN y las cinco cargas, con
  paquetes de 64, 256 y 1024 B con beats y 1024 B sin beats: 200
  ejecuciones sin errores y todos los checksums iguales a los de Ara.
  Scripts y datos: `Informes/Hito4/2026-12-02_Fase_4.0-C/` del espacio de
  trabajo (`campaign_40c.py`, `analyze_40c.py`, `resultados.json`).

## Resultados

Razones Δgem5/ΔAra con `wt`. Ruta de Ara con paquetes de 64 / 256 / 1024 B
(con beats); entre paréntesis, la 4.0-B con `wt_bus` y 1 KiB:

| Carga | Lanes | ΔAra | Razón |
| --- | --- | --- | --- |
| AXPY n = 8192 | 2 | +98,2 % | 0,65 / 0,86 / 0,96 (0,96) |
| | 8 | −49,0 % | 0,94 / 0,98 / 1,00 (1,00) |
| | 16 | −73,5 % | 0,80 / 0,92 / 0,97 (0,97) |
| Pathfinder small | 2 | +58,9 % | 1,36 / 1,44 / 1,44 (1,50) |
| | 8 | −30,3 % | 1,05 / 1,09 / 1,12 (1,22) |
| | 16 | −45,2 % | 0,98 / 1,10 / 1,14 (1,23) |
| | VLEN 2048 | +33,6 % | 0,81 / 0,98 / 0,76 (0,64) |
| Pathfinder tiny | 2 | +21,7 % | 1,60 / 1,81 / 1,81 (2,03) |
| | 8 | −6,4 % | 2,33 / 2,75 / 2,75 (3,16) |
| | 16 | −14,5 % | 1,27 / 1,67 / 1,67 (1,79) |

AXPY con n = 1024 y n = 32768 da lo mismo (±0,05), y `sin_caches` da
razones de AXPY entre 0,84 y 1,01 con 256 y 1024 B.

ROI con 4 lanes y `wt`, en ciclos (Ara: AXPY n = 8192, 12 530; Pathfinder
small, 217 992):

| Carga | 4.0-B, 1 KiB | 64 B | 256 B | 1 KiB | 1 KiB sin beats |
| --- | --- | --- | --- | --- | --- |
| AXPY n = 8192 | 12 841 | 17 550 | 13 999 | 12 851 | 12 851 |
| Pathfinder small | 317 602 | 274 814 | 275 585 | 291 968 | 324 480 |

## Interpretación

- **AXPY cumple el criterio sin acelerar la CPU**, con paquetes de 256 B o
  más, en los dos modelos y los tres tamaños. Con 64 B, 2 lanes se queda
  en 0,65: el ciclo de cabecera por paquete del crossbar pesa más cuanto
  más estrecho es el bus.
- **La entrega por beats corrige el sesgo pesimista de `wt`:** con 1 KiB,
  Pathfinder small baja de 324 480 a 291 968 ciclos (−10 %); en AXPY no
  cambia nada, porque lo limita el caudal y no la latencia del primer
  dato. Sin cachés el sesgo optimista resultó pequeño (300 793 frente a
  300 268).
- **El enlace propio de la CPU reduce la exageración de Pathfinder small**
  con 8 y 16 lanes: de 1,22–1,23 con `wt_bus` a 1,12–1,14 con 1 KiB y
  1,09–1,10 con 256 B. Con 256 B el eje de VLEN queda en 0,98.
- **Tamaño de paquete:** 256 B es el mejor compromiso. Cumple AXPY
  (0,86–0,98), da el mejor Pathfinder small (3 de 4 razones en el
  criterio y el menor ROI) y no castiga a la CPU. 1 KiB mejora 2 lanes en
  AXPY (0,96) pero empeora Pathfinder small (VLEN 0,76, ROI +6 %): cada
  paquete ocupa la memoria compartida 64 ciclos con 4 lanes y las cargas
  escalares esperan detrás. Se propone 256 B como valor del perfil.
- **Lo que queda fuera de criterio es de otras fases:** Pathfinder tiny y
  2 lanes de Pathfinder small los limita la SlideUnit (4.0-D). Sin cachés
  Pathfinder tiny empeora en absoluto (480 368 → 572 850) porque Minor lee
  las instrucciones sin L1I por su enlace de 8 B; esa variante no se usa
  para la sensibilidad.

## Pendiente

- **SlideUnit** (4.0-D) y **latencias fijas** del enlace de la CPU, del bus
  compartido y de la memoria, con el eje de latencia en Ara (4.0-E).
- **Prueba de la 4.0-A al iniciar el comando**, a medir al cerrar la 4.0.
- **Valores por defecto** de la 4.0 (incluido `packet_bytes` = 256 y la
  ruta de Ara con `wt`): al cerrar la fase, con la campaña pareada y la
  regresión.

[plan-40]: <../Plan de evolución - Hitos 2 a 5.md#fase-40-fidelidad-temporal-frente-a-ara>
[f40b]: <Fase 4.0-B - Memoria en ráfagas.md>
