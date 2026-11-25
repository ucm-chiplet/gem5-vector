# Fase 3.6-A: chaining y WAR/WAW con slides

Primer paquete de la fase 3.6 del [plan de evolución][plan-36]. La
propuesta de la fase se aprobó el 25 de noviembre de 2026 en tres paquetes
(A → B → C). En este paquete, las lecturas de una slide quedan libres para
WAR al leerse. Minor no se modifica; sus tareas están en
[Pendientes de Minor - Fase 3.6](<Pendientes de Minor - Fase 3.6.md>).

Estado: implementado, compilado y ejecutado. La regresión y las pruebas
locales pasan con tiempos idénticos, pero **el chaining con slides no se
ha ejercitado**: desde el programa, Minor nunca entrega una slide mientras
hay otro comando en la VPU (tarea P1). La fase 3.6 no está cerrada.

## Objetivo y alcance

Resolver por palabras del VRF las dependencias de registros en las que
interviene una slide (`vslide1up.vx`, `vslide1down.vx`, con o sin
máscara), como ya se hacía entre comandos aritméticos (3.3-A, B y B2) y con
memoria (3.5-B):

| Riesgo | Ejemplo | Qué espera |
| --- | --- | --- |
| RAW hacia la slide | `vmin v8, …` → `vslide1down v9, v8, x` | SlideUnit lee cada palabra de `v8` tras el `WriteAck` del productor |
| RAW desde la slide | `vslide1down v9, …` → `vmin v10, v9, …` | La lane lee cada palabra de `v9` tras el `WriteAck` de la slide |
| WAR con la slide | `vslide1down …, v8, x` → `vadd v8, …` | El escritor escribe cada palabra cuando la slide ya la ha leído |
| WAW con la slide | `vslide1down v9, …` → `vadd v9, …` (o al revés) | Cada escritura espera el `WriteAck` del escritor anterior |

Las mismas reglas valen con la memoria (carga → slide, slide → store). La
cadena `vslide1down` → `vmin` es la crítica de Pathfinder: en Ara, la SLDU
marca el ritmo del bucle. Atiende O2 (dependencias entre lanes con recursos
finitos) y O6 (esperas de la slide separadas de las de la red).

**Parámetro nuevo:** `range_slides` (`--vpu-range-slides`), desactivado
por defecto. Registra las slides en la disponibilidad por palabras.
Requiere alguno de `range_chaining`, `range_war` o `range_waw`, y cada uno
relaja su riesgo también con las slides. Va separado de esos tres para
poder comparar con y sin chaining de slides, como pide la campaña de la
[entrega al hito 3][entrega].

## Norma

RVV 1.0, edición 20240411, sección «Vector Slide Instructions» del
[manual][manual-rvv]:

- `vslide1up.vx`: `vd[0] = x[rs1]` y `vd[i] = vs2[i-1]` para `i ≥ 1`.
  El grupo destino no puede solapar el de la fuente; la admisión ya rechaza
  `vd == vs2`.
- `vslide1down.vx`: `vd[i] = vs2[i+1]` para `i < vl-1` y
  `vd[vl-1] = x[rs1]`. Admite `vd == vs2`.
- Sólo se escriben los elementos `[vstart, vl)`; con máscara, sólo los
  activos.

Las dependencias entre instrucciones son una decisión del modelo: sólo
cambian cuándo se accede, no qué se lee ni qué se escribe.

## Diseño

### Registro de rangos

`openCommandRanges` (`word_availability.cc`) declara para una slide:

- escrituras de `[vstart, vl)` de `vd`, en la slice de la lane que posee
  cada palabra destino;
- lecturas de los elementos fuente de `vs2`, en la slice de la lane que
  posee cada palabra fuente:
  - up: `[max(vstart, 1) − 1, vl − 1)`;
  - down: `[vstart + 1, vl)`;
- lecturas de `v0` de MaskUnit, si la slide está enmascarada.

El cálculo del rango fuente está en un solo sitio,
`VectorSupport::slideSourceElements`, y lo usan tanto el registro como
SlideUnit. Así las palabras declaradas son exactamente las que la unidad
lee. Si no coincidieran, la baja del comando (`close`) haría `panic` por
lecturas declaradas y nunca publicadas.

Las lecturas de una slide van en una tabla propia (`slideReads`), con una
lectura por palabra: SlideUnit lee cada palabra fuente una sola vez,
aunque sus bytes alimenten dos palabras destino.

### Liberación de WAR al leer

En `WordAvailability`, una lectura de operando de la lane está asociada a
la palabra resultado con los mismos elementos y en la misma slice. La
política `result` (3.3-B) la consulta para liberar el WAR como Ara. En una
slide, el resultado de una palabra fuente puede estar en otra lane, es
decir, en otra slice. Por eso, la lectura de una slide queda libre para
un escritor posterior **al leerse**, con las dos políticas, igual que las
lecturas de máscara y de store.

- Es el límite de RVV: el escritor no puede destruir lo que la slide aún
  no ha leído.
- Con la política `result` es una desviación documentada respecto a Ara:
  el escritor puede adelantarse a la escritura de la slide.
- **Descartado:** consultar `resultsWritten` entre slices. Acoplaría las
  instancias de `WordAvailability` y no lo exige la corrección.

### SlideUnit

Con `SlideTask::checkAvailability`:

- **Lecturas.** Una lectura fuente sólo se publica cuando su palabra es
  `readable` en la slice de su lane. Las lecturas siguen en orden
  ascendente: la primera retenida detiene a las siguientes, y su buffer de
  fuente no se reserva hasta entonces.
- **Escrituras.** Una escritura destino completa sólo se publica cuando su
  palabra es `writable` en la slice de su lane. Las demás palabras pueden
  adelantarla, como ya ocurría con el orden de llegada de la red.
- **Reevaluación.** Ningún evento de otro comando despierta a SlideUnit,
  así que un acceso retenido se reevalúa en cada ciclo de la VPU, como en
  la VLSU de la 3.5-B.

Las dos condiciones son monótonas, porque sólo esperan a comandos
anteriores. Basta con comprobarlas al publicar el acceso; el LRF las
vuelve a comprobar al publicar la lectura o el `WriteAck`.

**Disponibilidad entre lanes.** El plan prevé que la disponibilidad de una
slide «viaja por la misma interconexión». En este modelo viaja con el
dato: los bytes cruzan la red hasta la lane destino, y el LRF de esa lane
publica la escritura con su `WriteAck`. Un consumidor de esa palabra la
ve en su propia slice, sin un mensaje de disponibilidad aparte.

**Progreso.** Una palabra retenida espera a comandos anteriores. Éstos no
usan recursos de SlideUnit, y las lanes y la VLSU sólo ofrecen al LRF los
accesos ya permitidos. El buffer de ensamblado sigue reservándose en
orden, y la palabra destino más antigua sigue pudiendo recibir sus piezas
y su predicado.

### Secuenciador

`isChainable` incluye las slides si `range_slides` está activo, y
`start()` fija `SlideTask::checkAvailability`. El scoreboard relaja RAW,
WAR y WAW frente a una slide registrada como frente a cualquier otro
comando encadenable. La barrera de seguridad de fault (3.5-A) no cambia:
una slide no escribe el VRF mientras quede memoria anterior sin comprobar.

## Interfaces

| Cambio | Archivo |
| --- | --- |
| `slideSourceElements` | `common/vector_support.{hh,cc}` |
| `expectSlideRead`, tabla `slideReads`, publicación con requester `Slide` y registro de slides en `openCommandRanges` | `vpu/register_file/word_availability.{hh,cc}` |
| `SlideTask::checkAvailability` | `common/backend_task.hh` |
| Slides encadenables con `RangeChaining::slides` | `frontend/ara_sequencer.{hh,cc}` |
| Lecturas y escrituras según la disponibilidad, reevaluación y referencia a las slices | `vpu/slide/slide_unit.{hh,cc}`, `vector_engine.cc` |
| Parámetro `range_slides` | `VectorEngine.py`, `configuration.py`, `common/vpu_parameters.hh`, `vector_engine.cc`, `configs/example/riscv_vpu.py` |

Estadísticas nuevas en `slide`:

| Estadística | Significado |
| --- | --- |
| `rangeReadStalls` | Evaluaciones con la siguiente lectura fuente retenida por una escritura anterior (RAW) |
| `rangeWriteStalls` | Palabras destino completas retenidas por lecturas o escrituras anteriores (WAR/WAW), por evaluación |

Las de inicio del secuenciador (`chainedStarts`, `rangeWarStarts` y
`rangeWawStarts`) cuentan ahora también las slides.

## Fuera de este paquete

- **Varias slides en vuelo.** SlideUnit acepta una sola tarea a la vez:
  una slide posterior puede iniciar en el secuenciador, pero su tarea
  espera (`Retry`). Por tanto, el chaining slide → slide no se ejercita.
- **3.6-B:** red por clases de tráfico (estadísticas, arbitraje común y
  multicast).
- **3.6-C:** trabajo colectivo y ruta del retorno escalar.
- **Bypass** directo de la slide a las lanes: el consumidor lee del VRF
  tras el `WriteAck`.
- **Minor:** sus [pendientes](<Pendientes de Minor - Fase 3.6.md>).
- **Al final de la fase 3:** el valor por defecto de `range_slides`.

## Comprobación registrada el 25 de noviembre de 2026

`scons build/RISCV/gem5.opt` compila sin errores ni warnings, y
clang-format no propone cambios en las líneas modificadas.

**Regresión del hito 2** (`benchmarks/run_hito2.py`):

| Configuración | Resultado | Tiempos |
| --- | --- | --- |
| Por defecto | 13/13 PASS | 28 `stats.txt` idénticos a `hito2-f35c-default-…` |
| Rangos, solapamiento, 4 tareas, 4 bloques y 4 paquetes | 13/13 PASS | 28 `stats.txt` idénticos a `hito2-f35c-all-…` |
| Lo anterior + `range_slides` | 13/13 PASS | Mismos ticks y estadísticas que `hito2-f35c-all-…`, salvo las llamadas al `AddressMapper` |

Las diferencias de la última fila (`mapper.accepted`, `bytes`,
`fragments`) son las dos consultas al mapper que hace el registro de cada
slide: 248 slides en Pathfinder dan 496 llamadas más. `rangeReadStalls` y
`rangeWriteStalls` valen cero: con Minor sin cambios, ninguna slide
coincide con otro comando. Las 272 slides de `pathfinder`, `dependencies`
y `examples-int16` se registran y se dan de baja sin `panic`. Eso
comprueba que cada palabra declarada se publica exactamente una vez.

**Pruebas locales** (scratchpad): la prueba de máscaras t1–t15, que
incluye `vslide1up` enmascarada (t9), `vslide1down` enmascarada con
`vd == vs2` en e16 m4 (t10) y en e8 m8 (t11), da PASS en:

- las 14 configuraciones de la VPU de la 3.5;
- 9 configuraciones nuevas con `range_slides`: RAW, WAR y WAW por
  separado y juntos, política `result`, buffers mínimos, 4 lanes con
  VLEN 512, árbitro `priority` sin ascenso (`max_wait = 0`) y todo
  activo con memoria solapada.

Como en las fases anteriores, la ejecución `native` (RVV de Minor, sin
VPU) falla en t6 (`vstart != 0`) y t15, y no forma parte de la
comprobación.

**Evidencia que falta**, una vez completada la tarea P1 de Minor (con P3
para el bucle real):

- Pathfinder tiny con y sin `range_slides`: `vmin` empieza antes del
  último `WriteAck` de `vslide1down` y el resultado no cambia;
- un productor aritmético de `vs2` seguido de la slide, con
  `rangeReadStalls` mayor que cero;
- WAR y WAW con la slide en cada papel, con resultado contrastado.

[plan-36]: <../Plan de evolución - Hitos 2 a 5.md#fase-36-ejecución-colectiva-e-interconexión>
[entrega]: <../hito2/Entrega al hito 3 - Contratos y campaña.md>
[manual-rvv]: https://riscv.github.io/riscv-unified-db/manual/html/isa/isa_20240411/chapters/v-st-ext.html
