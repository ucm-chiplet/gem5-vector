# Fase 3.3-A: chaining aritmético por palabras del VRF

Primer paquete de la fase 3.3 del [plan de evolución][plan-33], aprobado
el 16 de noviembre de 2026. Sustituye la espera RAW de todo el productor
por la espera de cada palabra del VRF, sólo entre comandos aritméticos.
WAR por rangos (3.3-B) y la política del árbitro (3.3-C) quedan para los
paquetes siguientes.

El mecanismo está implementado, compilado y ejecutado con la regresión
del hito 2, el kernel de Ara, una comprobación por palabra independiente
del mecanismo y el micro-kernel `chaining` (véase la comprobación). Está
**desactivado por defecto** (`range_chaining=False`): así los tiempos del
hito 2 siguen siendo la referencia exacta, y se activa para medir.

Pregunta que aborda (O2, O6): cuánto adelanta un consumidor aritmético
si empieza en cuanto su productor escribe cada palabra, en lugar de
esperar a que termine el comando entero.

## Comportamiento

| Riesgo | Anterior | Nuevo | Con `range_chaining` |
| --- | --- | --- | --- |
| RAW | aritmético (ALU o FPU) | aritmético | Empieza; cada lectura espera a que el productor haya escrito esos bytes |
| WAR | cualquiera | cualquiera | Conservador (3.3-B) |
| WAW | cualquiera | cualquiera | Conservador, sin renombramiento (decisión del 13 de noviembre) |
| Cualquiera con memoria o slides | — | — | Conservador (3.5 y 3.6) |

Granularidad: palabra del VRF por lane, como decidió la
[entrega al hito 3][entrega] (sección 5). El consumidor lee del VRF tras
el `WriteAck` del productor; no hay bypass entre unidades.

## Diseño

- **Disponibilidad por slice del VRF** (`WordAvailability`, una por LRF).
  Guarda, por comando registrado y en orden de inicio, los bytes de cada
  palabra local que leerá y escribirá, y cuáles siguen pendientes.
- **Alta y baja en el secuenciador.** Al iniciar un comando aritmético,
  `openCommandRanges` declara el rango [vstart, vl) de cada grupo de
  `describeOperands` con su EEW, repartido por el `AddressMapper` entre
  las slices. Al cerrar el comando se da de baja; hacerlo con bytes
  pendientes es un `panic`. Los bytes del tail o anteriores a `vstart` no
  se declaran, así que nadie espera una escritura que no llegará.
- **Publica el LRF.** Cada lectura al devolverla y cada escritura al
  confirmarla, antes de responder al solicitante, asociadas por
  `VrfAccessKey`. Una respuesta tardía sólo actualiza su propio comando, y
  publicar bytes no declarados es un `panic`. Las lecturas se publican ya
  para el WAR de 3.3-B.
- **Consulta la lane.** Cada flujo de lectura (LHS, RHS, ACC) comprueba,
  antes de reservar entrada y publicar la oferta, que ningún comando
  anterior tiene pendiente la escritura de esos bytes, como el operand
  requester de Ara. El flujo es en orden, así que espera en cabeza; el
  puerto del LRF nunca queda ocupado por una petición que no se puede
  servir. La palabra de cada operando se mapea una vez, al admitir el
  fragmento, y la consulta sólo recorre los comandos anteriores, como
  mucho `max_active_commands`. Mientras espera, la lane se evalúa cada
  ciclo y cuenta `rangeWaitCycles`.
- **Secuenciador.** `VectorScoreboard` distingue el RAW encadenable
  (`chainedRaw`), que no bloquea, del RAW conservador. La reserva por
  registro se mantiene para WAR, WAW y los comandos no aritméticos, y
  sigue liberándose al cerrar el comando.

### Por qué no puede bloquearse

Con el mapeo `word_striped` y operandos del mismo EEW (todas las
operaciones admitidas hoy), una palabra la escribe y la lee siempre la
misma lane: productor y consumidor son fragmentos de esa lane. El
distribuidor entrega en cada lane las tareas en orden de inicio, así que
el fragmento productor se admitió antes y ya tiene su contexto, su entrada
de resultado y su puerto de destino. Los flujos y la unidad sirven en
orden de admisión: el fragmento más antiguo nunca espera a uno más joven.
En 3.3-A ninguna espera cruza lanes.

### Requisito de T1-T3 para 3.3

El [documento de requisitos][t1t3] pide que la disponibilidad identifique
a un propietario que puede no ser una lane. Como publica el LRF, cualquier
escritor que pase por él (VLSU, slide, un motor o un buffer futuros)
publica igual, identificado por su `VrfAccessKey`; el registro no depende
del tipo de solicitante. Lo que necesitaría un productor fuera del VRF
(C residente de T3) es su propia slice con la misma interfaz de alta,
publicación y consulta. La 3.7 deberá revisar la ubicación de las slices
con clústeres.

## Archivos

| Archivo | Cambio |
| --- | --- |
| `vpu/register_file/word_availability.{hh,cc}` (nuevo), `SConscript` | Registro por slice, alta y baja por comando |
| `vpu/register_file/lane_register_file.{hh,cc}` | Publicación de lecturas y escrituras completadas |
| `vpu/lanes/ara_lane.{hh,cc}` | Palabra de cada operando guardada al admitir el fragmento; consulta antes de cada lectura; contador `rangeWaitCycles` por clase |
| `frontend/vector_scoreboard.{hh,cc}` | Reservas encadenables y `chainedRaw` |
| `frontend/ara_sequencer.{hh,cc}` | Ganchos de alta y baja; contador `chainedStarts` |
| `frontend/task_distributor.hh` | Comentario: el orden por lane es la garantía de progreso |
| `vector_engine.{hh,cc}`, `common/vpu_parameters.hh` | Slices por lane y conexión, si se activa |
| `VectorEngine.py`, `configuration.py`, `configs/example/riscv_vpu.py` | `range_chaining` y `--vpu-range-chaining` |

No cambian `VectorCommand`, `LaneTask`, `ExecutionBundle`, las unidades
ni Minor.

Benchmarks y validación:

| Archivo | Cambio |
| --- | --- |
| `benchmarks/common/vector_trace.py` (nuevo) | Lectura de `VectorTimeline` y `VrfArbitration` y regla por palabra |
| `benchmarks/dependencies/{check_timeline.py, run.py, README.md}` | Regla por palabra siempre; por comando sólo para lo no encadenable |
| `benchmarks/{run_hito2.py, baseline/run.py, faults/run.py}` | `--config-arg` en todos los casos y `--results-tag` |
| `benchmarks/chaining/` (nuevo) | Micro-kernel, análisis y barrido de la cadena productor--consumidor |
| `benchmarks/macc/` (nuevo) | Micro-kernel de `vmacc`/`vfmacc` (fase 3.1-B) |

## Comprobación

El 16 de noviembre de 2026, sobre `7ef119a34c` con los cambios de este
paquete y de su cierre (comprobación por palabra, regresión con
opciones, consulta sin mapper y micro-kernels):

- `scons build/RISCV/gem5.opt` compila sin errores ni warnings nuevos.
- **Desactivado** (por defecto): `run_hito2.py -j 8`, 13 de 13 PASS
  (`hito2-off-20261116T114144`), y los `simTicks` de los 28 volcados
  coinciden con la ejecución anterior sobre el mismo commit sin este
  paquete (`hito2-20261116T103259`). Kernel de Ara con la geometría de
  Ara (`f33a_banks8_off`): 512/512, 12.835 ciclos y 576 ciclos de
  conflicto por lane, igual que `f31bd_banks8`.
- **Activado**: `run_hito2.py -j 8 --config-arg=--vpu-range-chaining`,
  13 de 13 PASS (`hito2-chaining-20261116T114147`). La opción llega a las
  14 ejecuciones offload (`range_chaining=true` en su `config.ini`) y
  `faults` vuelve a comprobar el fault con `vstart` = 4. Sólo cambia el
  tiempo de `dependencies`: su kernel baja de 9.058.000 a 8.898.000 ticks
  (−1,8 %), con 16 inicios encadenados y 595 ciclos de espera por rango
  en la ALU de la lane 0.
- **Comprobación por palabra de `dependencies`.** Con la traza
  `VrfArbitration`, cada lectura de un consumidor debe ser posterior a la
  última escritura de su productor en esa palabra; con chaining, la regla
  por comando sólo se aplica si interviene una slide o la memoria. Pasa en
  ambos modos con 720 lecturas comprobadas y los 16 pares aritméticos
  solapados. **Prueba negativa:** con la consulta de la lane desactivada a
  propósito (cambio temporal, retirado y recompilado), la comprobación
  detecta 60 lecturas adelantadas y el propio programa falla.
- Kernel de Ara activado (`f33a_banks8_on`): 512/512, **12.795 ciclos**
  (−40, −0,3 %), los mismos 576 ciclos de conflicto. `chainedStarts` = 4
  y la espera RAW de la cabeza pasa de 2.010.000 ticks a 0; la de WAW
  (1.206.000) se mantiene.
- **Consulta sin mapper.** La lane guarda al admitir cada fragmento la
  palabra de cada operando. En `dependencies` con chaining, mismos ticks
  y misma espera por rango que antes del cambio, y `mapper.fragments`
  baja de 6.824 a 4.416. El exceso sobre la ejecución sin chaining
  (3.274) es fijo por comando: el alta en el registro y una consulta por
  operando al admitir el fragmento.

### Micro-kernel `chaining`

[`benchmarks/chaining`][chaining]: productor y consumidor por tira, con
1024 elementos, LMUL 1, 4 y 8 y tres variantes (ALU → ALU, FPU → FPU y
FPU → ALU), comparado sin y con chaining en cuatro configuraciones. Todas
las ejecuciones pasan con la regla por palabra. Variación media del tramo
productor + consumidor con chaining:

| Variante | LMUL | Por defecto | 1 entrada por cola | 2 puertos por banco | Geometría de Ara |
| --- | --- | --- | --- | --- | --- |
| ALU → ALU | 1 | −28,6 % | −27,8 % | −27,3 % | −6,8 % |
| ALU → ALU | 8 | −4,5 % | −6,2 % | −6,8 % | −1,0 % |
| FPU → FPU | 1 | −23,3 % | −23,3 % | −22,0 % | −4,7 % |
| FPU → FPU | 8 | −4,7 % | −4,7 % | −4,3 % | −0,6 % |
| FPU → ALU | 1 | −29,7 % | −31,6 % | −28,6 % | −12,3 % |
| FPU → ALU | 8 | −11,2 % | −10,1 % | −12,9 % | −1,7 % |

La tabla completa, con LMUL 4, está en el README del benchmark. Con
FPU → ALU y m8, la cadena con chaining tarda lo mismo que el control sin
dependencia: en esa configuración se alcanza el límite.

**Límite encontrado.** La ganancia cae con grupos largos y casi
desaparece con la geometría de Ara (VLEN 4096, m8: una sola tira de 1024
elementos). Ahí el consumidor empieza un ciclo después del productor,
pero su primer resultado llega 761 ciclos después, y `rangeWaitCycles`
vale 0: no espera palabras, espera a entrar en la lane (881 reintentos
de admisión en la lane 0). El distribuidor envía a cada lane todos los
fragmentos del productor antes que los del consumidor, y los cuatro
contextos de la lane los ocupa el productor. En Ara, en cambio, cada
unidad tiene su cola de instrucciones y el consumidor avanza detrás del
productor elemento a elemento. El chaining por palabras es correcto, pero
su efecto lo limita el orden de admisión por lane.

## Comparación con Ara y AraXL

Revisión del RTL el 16 de noviembre de 2026, en las copias locales de Ara
(`/home/felix/TFM/ara`, commit `b97e5e7d`) y AraXL
(`/home/felix/TFM/AraXL`, commit `0d585c8`). Sólo se han comparado los
mecanismos de admisión y chaining; el resto de la lane de AraXL tiene
cambios respecto a Ara que no se han revisado.

### Dentro de un clúster (Ara y AraXL coinciden)

| Mecanismo | RTL (Ara; AraXL equivalente) |
| --- | --- |
| La instrucción entera va a todas las lanes cuando la cola de instrucciones de su unidad tiene sitio; un riesgo no impide el envío, sólo marca bits de dependencia | `ara_sequencer.sv:406-428` (AraXL: `305-327`) |
| Colas de instrucciones de 4 entradas por unidad (ALU, MFPU, VLDU, VSTU) | `ara_pkg.sv:105-108` (AraXL: `98-101`) |
| La lane calcula su parte (`vl / NrLanes`) y sólo rechaza la instrucción si el registro de petición de alguna de sus colas de operandos está ocupado | `lane_sequencer.sv:286-319, 351` (AraXL: `204-235, 266`) |
| Un requester por cola de operandos (`AluA`, `MulFPUA`...) recorre una instrucción entera; la siguiente espera en el registro de petición | `operand_requester.sv:358-460` (AraXL: `284-382`) |
| El consumidor pide una palabra sólo en un ciclo en que el productor ha escrito un resultado: lee al ritmo de sus escrituras | `operand_requester.sv:177-181, 274` (AraXL: `170, 255`) |
| RAW, WAR y WAW se encadenan con el mismo mecanismo | `ara_sequencer.sv:411-428` (AraXL: `310-327`) |
| No se encadenan instrucciones sin operandos vectoriales ni `vslideup`/`vslidedown` con riesgo | `ara_sequencer.sv:480-486` (AraXL: `378-386`) |

### Entre clústeres (AraXL)

- Cada clúster es un Ara completo, con secuenciador, lanes y un router de
  anillo (`ara_macro.sv:237, 287`).
- La instrucción se replica a todos los clústeres con un árbol de
  `stream_fork` (`req_fork_cut.sv`): la CPU no la ve aceptada hasta que la
  aceptan todos.
- Cada clúster calcula su `vl` local en bloques de `NrLanes` elementos
  (`ara_dispatcher.sv:528-534`). Productor y consumidor de un elemento
  están en el mismo clúster y la misma lane, así que el chaining es local:
  no hay señales de dependencia entre clústeres. Sólo cruzan el anillo
  las slides, que no se encadenan.

### Diferencias con este paquete

| Aspecto | Ara y AraXL | gem5 con 3.3-A |
| --- | --- | --- |
| Admisión en la lane | Por instrucción, con recursos por unidad (cola de instrucciones) y por cola de operandos (requester) | Por fragmento de una palabra, en un conjunto de `lane_task_entries` contextos compartido por todas las unidades y llenado en orden de tarea |
| Consumidor en otra unidad (MFPU → ALU) | Lee en cuanto el productor escribe su primera palabra | Entra en la lane cuando el productor libera contextos; con la geometría de Ara y m8, primer resultado a los 761 ciclos |
| Consumidor en la misma unidad (ALU → ALU) | Su requester espera a que el del productor termine de leer y después lee al ritmo de sus escrituras | Espera a que se admitan todos los fragmentos del productor |
| Cuándo puede leerse una palabra | Una lectura por escritura del productor (cuenta, en orden) | Por palabra escrita (`WordAvailability`); admite escrituras desordenadas |
| WAR y WAW | Encadenados | WAR y WAW conservadores (3.3-B tratará WAR; WAW, por decisión del 13 de noviembre) |
| Ubicación de la disponibilidad | Local a cada clúster | Local a cada slice del VRF; el secuenciador global registra en todas |

El chaining por palabras es correcto y equivalente en lo que comprueba;
lo que separa los resultados es la admisión. La
[fase 3.3-A2](<Fase 3.3-A2 - Admisión por clase de unidad.md>) trata esa
diferencia con contextos por clase de unidad; la lane sigue admitiendo
fragmentos, no instrucciones.

## Pendiente y fuera de este paquete

- **Orden de admisión por lane** (hallazgo anterior): resuelto para
  cadenas entre unidades distintas en la
  [fase 3.3-A2](<Fase 3.3-A2 - Admisión por clase de unidad.md>), con
  contextos y orden de envío por clase de unidad, como en Ara.
- WAR por rangos (3.3-B) y política del árbitro (3.3-C).
- WAW por rangos y renombramiento: dos `vmacc` sobre el mismo `vd` siguen
  serializados (micro-kernel `macc`, 160.000 ticks de espera por WAW con
  y sin chaining).
- Chaining con memoria (3.4, 3.5), con slides (3.6) y con máscaras
  (3.2-A, que necesita esperas entre lanes porque el bit de máscara de un
  elemento vive en otra lane).

[plan-33]: <../Plan de evolución - Hitos 2 a 5.md#fase-33-disponibilidad-por-rangos-y-chaining-aritmético>
[entrega]: <../hito2/Entrega al hito 3 - Contratos y campaña.md>
[t1t3]: <Requisitos de T1-T3 para las fronteras del hito 3.md>
[chaining]: <../../benchmarks/chaining/README.md>
