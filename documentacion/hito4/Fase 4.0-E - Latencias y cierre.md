# Fase 4.0-E: latencias fijas, valores por defecto y cierre

Último paquete de la [fase 4.0][plan-40], después de la [4.0-D2][f40d2].
La propuesta se aprobó el 2 de diciembre de 2026 con el diseño recomendado,
incluidas las cachés en el perfil `ara`, el eje de latencia en Ara y las
pruebas pendientes. Durante la implementación se aprobaron además dos
arreglos de corrección que destaparon las pruebas nuevas, y los valores de
latencia calibrados.

Estado: **implementado y medido; el criterio de la 4.0 se cumple sólo en
parte.**
- `--profile=ara` activa ya toda la temporización de la 4.0. `--profile=h3`
  reproduce los ticks de antes de la 4.0.
- Las latencias fijas se calibran por componentes frente a Ara. Con ellas
  cuadran la duración de las cargas, la cola del store y la copia escalar.
- **No cuadra el tramo escalar entre filas de Pathfinder (T3)**, que viene
  de la interfaz CVA6–Ara y no de la memoria. Por eso Pathfinder tiny queda
  fuera del criterio en el eje de lanes.
- **En el eje de latencia, AXPY no responde en gem5 como en Ara**, y
  Pathfinder small exagera.

## Diseño

### Latencias separadas (`riscv_vpu.py`, con `--ara-memory-path`)

| Opción | Perfil `ara` | Otros perfiles | Qué fija |
| --- | --- | --- | --- |
| `--vpu-bus-latency F,W,R` | 1,1,1 | 3,4,2 (`SystemXBar`) | Entrada, reenvío y respuesta del bus compartido (VPU y CPU hasta la L2) |
| `--cpu-link-latency F,W,R` | 1,0,1 | 1,0,1 (`L2XBar`) | Enlace propio de Minor (el AXI estrecho de CVA6) |
| `--mem-latency` | 0 (ya existía) | | Latencia de `SimpleMemory`; la L2 de un ciclo va en el bus |

### Valores por defecto

`--profile=ara` (el de por defecto) activa:
- **VPU:** la comprobación anticipada de direcciones, ráfagas de 256·4·N B,
  bloques y paquetes de 256 B con 64 en vuelo, entrega por beats, el ritmo
  de la SLDU (buffers 4 / 7 y 4 paquetes por destino) y stores por beats de
  4·N B (`ara_phase40_vpu_sets` y `ARA_PHASE40_OPTION_DEFAULTS`).
- **Sistema:** `--ara-memory-path`, la L1D write-through con
  `--ara-wt-timing=both`, la L1I, el bus sin cabecera y las latencias de
  la tabla.

Cada caché y la ruta se pueden quitar (`--no-cpu-l1i`, `--no-ara-wt-l1d`,
`--no-ara-memory-path`). `--coherent-l1d` sustituye la L1D write-through y
la ruta, y lo avisa. En `--no-offload` sólo se activa la L1I.

- **`--profile=h3`:** los valores de antes de la 4.0, para repetir
  resultados del hito 3.
- **`--profile=hito2`:** no cambia.

### Arreglos de corrección

Los encontraron las pruebas nuevas. Los dos son anteriores a esta fase.

1. **Una carga podía adelantar a un store anterior solapado** (`hazards`,
   perfiles `ara` y `h3`). El backend ordenaba los accesos solapados sólo
   frente a las transacciones ya aceptadas. Un bloque de store planificado
   sigue reuniendo su dato del VRF fuera del backend, y una carga posterior
   leía el valor viejo.
   - **Arreglo:** al planificar un bloque de store, la VLSU lo reserva en el
     backend (`reserveStore`).
   - **Efecto:** `acceptRequest` rechaza con `Retry` cualquier acceso de
     una instrucción posterior que pueda solaparse en memoria física
     (`memory.reservationRetries`).
   - **Fin de la reserva:** al aceptar el bloque, o con `releaseStore` si
     se descarta.
   - **Por qué un rechazo y no una espera:** así los accesos retenidos no
     ocupan las entradas que necesitará el store.
   - **Direcciones físicas:** salen de la tabla de páginas del proceso, sin
     pasar por la MMU, y no cambian la temporización. Sin solape no cambia
     nada.
2. **Interbloqueo de ráfagas con stores por beats** (`masked`, perfil
   `ara`). Un bloque no inicial de una ráfaga llegaba al backend antes que
   el primero, con su primer beat. Debía traducirse con la MMU, pero la
   decisión se reevaluaba: al llegar el primero, el bloque pasaba a esperar
   la traducción compartida. El primero no podía traducirse porque estaba
   detrás en la cola, que va en orden.
   - **Arreglo:** la decisión se toma al aceptar el bloque
     (`TransactionState::ownTranslation`).

### Pruebas nuevas en la regresión del hito 2

| Caso | Qué comprueba |
| --- | --- |
| `masked` | `vadd`, `vmacc`, `vslide1up`, `vslide1down`, `vle32` y `vse32` con `v0.t` y `mu`, m1 y m4 |
| `hazards` | WAW de carga, ALU y slide en ambos sentidos; `vslide1down` con vd = vs2; carga tras un store solapado; dos stores solapados |
| `scalar-progress`, `scalar-progress-interleaved` | El mismo trabajo con el escalar fuera o entre las instrucciones vectoriales; con retirada al aceptar, exige escalares retiradas con la VPU activa |

### Eje de latencia en Ara

- **Parámetro:** `L2ExtraCuts` en `ara_soc`, con `make l2_cuts=N`. Mete un
  `axi_multicut` de N cortes delante de la L2: un ciclo más por canal, sin
  perder caudal, así que una lectura gana 2·N ciclos.
- **Con 0:** el módulo es un paso directo y el RTL no cambia.
- **Descartado:** `axi_delayer`, porque no segmenta.
- **Compilaciones:** `build_4l_v4096_cut5` y `build_4l_v4096_cut15`.
- **Parche:** `ara-l2-extra-cuts.patch` en el informe; no está en un commit
  del checkout de Ara.
- **gem5:** la misma latencia con `--mem-latency` = 2·N ns.

## Verificación

- **Regresión del hito 2** (19 casos) con `ara`, `ara` sin cachés, `h3` y
  `hito2`: pasan todos.
- **Ticks:**
  - `h3`: los mismos que la regresión de la 4.0-D2 con todo desactivado, en
    todos los casos offload.
  - `hito2`: los mismos que antes de los arreglos.
  - Los arreglos sólo cambian `hazards`, que ahora espera al store (+35 %
    con `ara`), y desbloquean `masked`.
  - Los casos native de `baseline` cambian porque el perfil `ara` activa
    ahora la L1I.
- **Equivalencia:** `--profile=ara` sin opciones da exactamente los ticks de
  la configuración `sb_h0`/`wt` de la 4.0-D2 con las latencias anteriores,
  y los de la campaña de calibración (modo `cal111`) con las nuevas (50 de
  50 ejecuciones).
- **Campañas:**
  - `calibrate_40e.py`: 16 combinaciones de latencias × 3 lanes;
  - `campaign_40e_cal.py`: 150 ejecuciones;
  - `campaign_40e_final.py`: 50 ejecuciones;
  - `campaign_40e_lat.py`: 80 ejecuciones, 8 de ellas en Ara;
  - todas sin errores y con los checksums iguales a los de Ara.
  - Scripts y datos: `Informes/Hito4/2026-12-02_Fase_4.0-E/` del espacio de
    trabajo.

## Calibración por componentes

Objetivos medidos en Pathfinder tiny con los calendarios de fila y la
descomposición por retirada del informe pareado (ciclos):

| Componente | Lanes | Ara | 3,4,2 / 1,0,1 (antes) | **1,1,1 / 1,0,1** |
| --- | --- | --- | --- | --- |
| T1, fin del primer `vle32` | 2 / 4 / 16 | 30 / 22 / 16 | 36 / 28 / 23 | **30 / 22 / 17** |
| T2, fin del `vadd` → fin del `vse32` | 2 / 4 / 16 | 16 / 12 / 11 | 16 / 17 / 19 | **12 / 11 / 13** |
| T3, fin del `vse32` → siguiente `vle32` | 2 / 4 / 16 | 24 / 26 / 26 | 22 / 22 / 22 | 16 / 16 / 16 |
| T4, copia escalar por repetición | 2 / 4 / 16 | 275 / 259 / 246 | 475 / 457 / 449 | **299 / 283 / 275** |

- **Bus compartido:** T1 y T2 fijan 1,1,1. Con 1,0,1 (un corte por
  sentido) T4 cuadra exacto y T1 queda un ciclo corto. Se elige 1,1,1.
- **Enlace de la CPU:** cada paso de 1,0,1 a 2,2,2 suma unos 110 ciclos a
  T4, así que se queda en 1,0,1.
- **T3 no depende de ninguna de las dos de forma compatible con T4:** sólo
  lo acercan latencias que disparan la copia escalar. Entre el `vse32` y
  el siguiente `vle32` hay un `vsetvli` y aritmética escalar, sin accesos a
  memoria. En Ara, `vsetvli` no detiene el dispatcher (salvo si baja LMUL),
  así que la diferencia está en la interfaz CVA6–Ara: el ida y vuelta del
  `vsetvli` y el despacho de instrucciones vectoriales. Antes, el bus lento
  lo compensaba.

## Resultados

### Ejes de lanes y VLEN

Razones Δgem5/ΔAra con `wt`, frente a 4 lanes y VLEN 4096. Columnas:
latencias anteriores → **valores por defecto finales**:

| Carga | 2 lanes | 8 lanes | 16 lanes | VLEN 2048 | En criterio |
| --- | --- | --- | --- | --- | --- |
| Pathfinder tiny | 1,11 → 1,26 | 1,37 → 1,38 | 1,01 → **1,22** | ΔAra = 0 | 2/3 → 1/3 |
| Pathfinder small | 0,82 → **0,93** | 0,88 → **1,00** | 0,86 → **0,96** | 1,07 → **0,92** | 4/4 → 4/4 |
| AXPY n = 1024 | 0,86 → 0,87 | 0,98 → 1,00 | 0,87 → 0,89 | ΔAra = 1,3 % | 3/3 → 3/3 |
| AXPY n = 8192 | 0,87 → 0,88 | 0,99 → 0,99 | 0,93 → 0,96 | ΔAra = 1,3 % | 3/3 → 3/3 |
| AXPY n = 32768 | 0,88 → 0,88 | 0,99 → 0,99 | 0,93 → 0,96 | ΔAra = 1,3 % | 3/3 → 3/3 |

Sin cachés, tiny pasa de 0/3 a 1/3 y small de 4/4 a 3/4 (VLEN 2048: 0,70).

Error de ROI frente a Ara con `wt`, latencias anteriores → finales:

| Carga | 2 lanes | 4 lanes | 8 lanes | 16 lanes |
| --- | --- | --- | --- | --- |
| Pathfinder tiny | +12,0 → −4,8 % | +9,8 → −9,0 % | +7,0 → −11,4 % | +9,6 → −12,5 % |
| Pathfinder small | −8,3 → −15,6 % | −1,8 → −13,3 % | +3,1 → −13,4 % | +9,3 → −10,4 % |
| AXPY n = 8192 | +2,8 → +2,7 % | +9,6 → +9,4 % | +10,7 → +10,1 % | +30,7 → +22,3 % |

Sin cachés, Pathfinder tiny pasa de un error de +34…+59 % a uno de
−2…+11 %: la copia escalar sin L1D era lo que más sobraba.

### Eje de latencia

4 lanes y VLEN 4096; Δ frente a 0 cortes y razón con los valores por
defecto finales (`wt`):

| Carga | Cortes | ΔAra | Δgem5 | Razón |
| --- | --- | --- | --- | --- |
| Pathfinder tiny | 5 / 15 | +28,8 / +93,2 % | +35,4 / +114,0 % | **1,23 / 1,22** |
| Pathfinder small | 5 / 15 | +16,6 / +48,5 % | +22,2 / +66,7 % | 1,34 / 1,37 |
| AXPY n = 1024 | 5 / 15 | +5,1 / +14,8 % | −0,8 / +6,4 % | −0,17 / 0,43 |
| AXPY n = 8192 | 5 / 15 | +1,7 / +5,1 % | −3,0 / −0,5 % | (excluido) / −0,10 |

Con las latencias anteriores, Pathfinder daba 0,99 / 1,06 (tiny) y 1,16 /
1,21 (small), y AXPY 0,21–0,55.

## Interpretación

- **La calibración por componentes cumple lo que se le pide:** la carga, la
  cola del store y la copia escalar quedan a pocos ciclos de Ara, y
  Pathfinder small y AXPY mejoran o mantienen sus razones.
- **El ROI de Pathfinder pasa de un +10 % a un −10 %:** el bus lento
  compensaba el tramo escalar entre filas (T3), que en gem5 es unos 10
  ciclos más corto. Pathfinder tiny tiene 3 100 filas: unos 31 000 ciclos,
  el 9 % del ROI.
- **Pathfinder tiny en el eje de lanes** queda fuera por la misma razón:
  con menos tiempo fijo por fila, el cambio relativo de gem5 con las lanes
  se exagera.
- **AXPY casi no ve la latencia de memoria en gem5:** con 64 paquetes en
  vuelo, el backend oculta 30 ciclos más. Ara sí la ve, sobre todo con
  vectores cortos. Hay que contrastar cuántas transacciones tiene Ara en
  vuelo (addrgen y `axi_to_mem`).
- **Pathfinder small exagera la latencia** (1,34–1,37): cada tira paga la
  latencia varias veces en gem5. Es coherente con el punto anterior: allí
  donde Ara solapa, gem5 serializa, y al revés.

## Criterio de la 4.0

Con los valores por defecto finales y `wt`:

| Eje | Pathfinder tiny | Pathfinder small | AXPY |
| --- | --- | --- | --- |
| Lanes y VLEN | 1/3 | 4/4 | 9/9 |
| Latencia | 2/2 | 0/2 | 0/3 |

El criterio se cumple en los ejes de lanes y VLEN para Pathfinder small y
AXPY, que es lo que exige la cláusula del plan. **No se cumple en el eje de
latencia**, que el plan también pide. La fase 4.7 depende de este criterio,
así que la 4.0 no se puede cerrar todavía.

## Pendiente

- **4.0-F, propuesta por hacer:**
  - **T3:** medir en el RTL el ida y vuelta CVA6→Ara del `vsetvli` y el
    despacho de instrucciones vectoriales, y modelarlo en la interfaz
    Minor–VPU.
  - **Latencia en AXPY y Pathfinder small:** contrastar cuántas
    transacciones tiene Ara en vuelo y cómo solapa memoria y cálculo.
- **Commit** de la 4.0-E por partes y, si se quiere, del parche de Ara en
  su checkout.

[plan-40]: <../Plan de evolución - Hitos 2 a 5.md#fase-40-fidelidad-temporal-frente-a-ara>
[f40d2]: <Fase 4.0-D2 - Stores por beats.md>
