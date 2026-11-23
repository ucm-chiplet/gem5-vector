# Fase 3.3-C: política configurable del árbitro del VRF

Propuesta e implementación autorizadas el 19 de noviembre de 2026, después
de [WAW por rangos][waw]. Desarrolla el requisito de árbitro del VRF de la
[fase 3.3 del plan][plan-33] y la fila «Prioridad del árbitro» de la
[entrega al hito 3][entrega].

Estado: implementado y compilado. **No se ha ejecutado**: por decisión del
equipo, la campaña de benchmarks se lanzará al final del hito 3. Tampoco
se ha medido aún el valor por defecto de `vrf.arbitration_max_wait`.
`round_robin` sigue siendo la política por defecto; no se declara cerrada
la fase 3.3.

## Objetivo y referencia normativa

Elegir por parámetro el árbitro de cada banco del VRF: el round-robin del
hito 2 o una prioridad fija por clase de peticionario, como Ara, sin dejar
a ninguna clase esperando sin cota. Atiende O2 (servicio del VRF con
recursos finitos), O6 (esperas y conflictos atribuidos a cada peticionario)
y prepara O3 (el árbitro es un parámetro de organización comparable).
La pregunta es si la prioridad protege el camino crítico aritmético ante
conflictos entre instrucciones, y cuánto cuestan esos conflictos.

El arbitraje es una decisión de temporización del modelo. No cambia la
semántica de ninguna instrucción ni se apoya en una regla de RVV 1.0
([manual oficial, edición 20240411][rvv]); no se añade ni amplía repertorio.

## Comportamiento y configuración

| Parámetro (`VrfConfiguration`) | SimObject | Opción de `riscv_vpu.py` | Por defecto |
| --- | --- | --- | --- |
| `arbitration` | `vrf_arbitration` | `--vpu-vrf-arbitration` | `round_robin` |
| `arbitration_max_wait` | `vrf_arbitration_max_wait` | `--vpu-vrf-arbitration-max-wait` | 64 ciclos VPU |

También se pueden fijar con `--vpu-set vrf.arbitration=priority`.

- **`round_robin`.** Un turno por banco y puerto físico entre todas las
  entradas del LRF; tras conceder, pasa a la entrada siguiente. Es el
  recorrido del hito 2 y debe reproducir sus tiempos.
- **`priority`.** Dos niveles. Alto: flujos de operandos de ALU y FPU
  (`AluA/B/C`, `FpuA/B/C`) y writebacks de la lane (`Dst*`). Bajo: VLSU
  (`Vlsu*`, lecturas de store y escrituras de carga) y SlideUnit
  (`Slide*`). Cada banco y puerto prueba primero el nivel alto y después
  el bajo; cada nivel tiene su propio turno, que avanza sólo cuando ese
  nivel concede.
- **Ascenso por espera.** Con `priority` y `arbitration_max_wait = N > 0`,
  una petición de nivel bajo que lleva N ciclos elegible sin concesión
  compite en el nivel alto hasta obtenerla. Con `0` no hay ascenso:
  prioridad estricta, como Ara. El parámetro no actúa con `round_robin`.

### Diferencia con Ara

En Ara (`operand_requester.sv`, árbitro con `ExtPrio`) la prioridad es
estricta y no hay ascenso. Su nivel bajo progresa por la configuración,
no por un mecanismo: 8 bancos por lane, como mucho 7 fuentes de nivel
alto que piden una palabra por ciclo y recorren los bancos en orden, con
colas de créditos finitos. Cada banco queda libre al menos uno de cada
8 ciclos.

En este modelo esos valores son parámetros. `banks_per_lane` vale 2 por
defecto, hay tres flujos por clase y un writeback por contexto, y pueden
variar `alus_per_lane`, los contextos `per_class`, los puertos y el
intervalo de iniciación de los bancos. Con pocos bancos, la demanda de
nivel alto puede superar la capacidad del banco de forma sostenida. Una
slide o un acceso de memoria independientes esperarían entonces todo lo
que dure la racha de aritmética independiente. No es un bloqueo: una
petición alta sólo se ofrece con créditos y datos, y si la aritmética
depende del peticionario bajo, deja de pedir. Pero la espera no tiene cota
respecto a la configuración. El plan exige esa cota por construcción, por
lo que el ascenso es una desviación deliberada respecto a Ara. Con
`arbitration_max_wait = 0` se reproduce la política de Ara.

El valor 64 se eligió porque en una configuración como la de Ara la espera
del nivel bajo debería quedar en el orden de 8 ciclos, y 64 no debería
llegar a actuar. Está **pendiente de medir**: con `max_wait = 0`, la
espera máxima del nivel bajo (`groupMaxGrantWaitCycles`) en la regresión,
`macc` y Pathfinder. Si se acercara a 64, se revisará el valor.

## Diseño

**Grupo de cada entrada.** `VrfRequestPort` lleva un `group`
(`VrfRequesterGroup`: `AluOperand`, `FpuOperand`, `LaneWriteback`, `Vlsu`,
`Slide`). Lo fija quien crea el puerto: `AraLane::vrfPorts()` para los
flujos y writebacks, y `VectorEngine` al enlazar la VLSU y SlideUnit.
`bindRequestPort()` rechaza un puerto sin grupo. El árbitro no deduce la
clase del nombre ni del índice. La futura unidad de máscaras (3.2) tendrá
su propio grupo, de nivel bajo como en Ara.

**`VrfArbiterPolicy`.** Decide sólo el orden en que cada banco y puerto
prueba a sus candidatos: el nivel de cada candidato en este ciclo
(`standing`), los niveles que se recorren y los turnos por banco, puerto y
nivel. El LRF conserva todas las comprobaciones de las que depende la
corrección: entrada libre en el banco, puerto compatible listo, conflictos
de fila con accesos en curso y `blockedByOlder`, que impide a un acceso
adelantar a otro anterior en conflicto sobre la misma palabra. Por eso
ninguna prioridad invierte el orden por palabra del que dependen RAW, WAR y
WAW por rangos (3.3-A/B/B2).

**Espera sin estado nuevo.** La espera de un candidato se calcula como
`(curTick − eligibleAt)` en ciclos VPU. `eligibleAt` lo fija el productor
al preparar la petición y no cambia hasta la concesión, así que el ascenso
no necesita contadores propios ni se reinicia al perder un ciclo.

**Cota.** Una petición ascendida entra en la rotación del nivel alto, que
concede a cada entrada como mucho una vez por banco y puerto antes de
volver a ella. Su espera por arbitraje queda acotada por
`max_wait` + (entradas del LRF × puertos del banco) concesiones. Los
bloqueos por capacidad, conflicto de fila u orden por palabra se suman y
no dependen de la política.

**Equivalencia del modo por defecto.** Con `round_robin` hay un solo nivel
y un solo turno por banco y puerto, inicializado a cero y avanzado a la
entrada siguiente a la concedida, igual que antes.

**Turnos sin contienda.** Con `priority`, cada nivel conserva su propio
turno, como los dos árbitros de Ara. Aunque las entradas altas y bajas
nunca coincidan, el orden dentro del nivel alto puede diferir del de
`round_robin`, porque en éste las concesiones de VLSU o slide también
mueven el turno. Una diferencia temporal entre políticas no prueba por sí
sola un efecto de la prioridad: hay que contrastarla con las pérdidas
entre grupos.

## Métricas y traza

Estadísticas nuevas de cada `lrfN`, con un subíndice por grupo:

| Estadística | Significado |
| --- | --- |
| `groupGrants` | Accesos concedidos. |
| `groupGrantWaitCycles` | Suma de ciclos entre elegibilidad y concesión; dividida por `groupGrants` da la espera media. |
| `groupMaxGrantWaitCycles` | Espera más larga observada; comprueba la cota y fija el valor de `max_wait`. |
| `promotedGrants` | Concesiones de nivel bajo obtenidas tras ascender por espera. |
| `arbitrationLossIntraCycles` | Ciclos en que un candidato atendible perdió el banco sólo frente a su mismo comando (conflicto dentro de la instrucción). |
| `arbitrationLossInterCycles` | Ciclos en que lo perdió frente a algún otro comando (conflicto entre instrucciones). |
| `arbitrationLossPairs` | Pérdidas entre instrucciones por (grupo ganador × grupo perdedor); una por cada ganador de otro comando en ese banco. |

«Atendible» se evalúa antes de conceder nada en el ciclo: el banco tiene
entrada libre, un puerto compatible listo y no hay conflicto de fila ni de
orden por palabra. Así se separa la pérdida por arbitraje de las esperas
por capacidad, puerto o conflicto que ya contaban `capacityWaitCycles`,
`portWaitCycles` y `conflictWaitCycles`. El coste en tiempo de esos
conflictos se medirá contra una configuración sin ellos, con dos puertos
por banco (`--vpu-set bank.read_write_ports=2`), como pide la fase 3.8.

La línea `VrfArbitration` añade al final `group=<grupo> level=<H|L|->
aged=<0|1>`: nivel efectivo del ciclo (`-` con `round_robin`) y si compite
ascendido. Los campos anteriores no cambian. Las expresiones de
`benchmarks/common/vector_trace.py` y
`benchmarks/vrf_bank_conflicts/analyze_gem5_vrf.py` no están ancladas al
final de la línea, así que siguen leyéndola (comprobado leyendo su código,
no ejecutándolas).

## Archivos modificados

Rutas relativas a `src/cpu/vector_engine/`, salvo indicación:

| Archivos | Cambio |
| --- | --- |
| `vpu/register_file/vrf_arbiter_policy.{hh,cc}` (nuevos) | Política, niveles, turnos y ascenso por espera |
| `vpu/register_file/SConscript` | Registro del nuevo fuente |
| `vpu/register_file/vrf_port.hh` | `VrfRequesterGroup` y campo `group` del puerto |
| `vpu/register_file/lane_register_file.{hh,cc}` | Delegación del orden, métricas por grupo, pérdidas atribuidas y campos de traza |
| `vpu/lanes/ara_lane.cc` | Grupo de los puertos `Alu*`, `Fpu*` y `Dst*` |
| `vector_engine.cc` | Parámetros del árbitro y grupo de `Vlsu*` y `Slide*` |
| `common/vpu_parameters.hh` | `VrfArbitrationPolicy` y `VrfArbitrationParameters` |
| `VectorEngine.py`, `configuration.py` | Parámetros y su conversión declarativa |
| `configs/example/riscv_vpu.py` (raíz) | `--vpu-vrf-arbitration` y `--vpu-vrf-arbitration-max-wait` |
| Este documento y README del hito 3 | Diseño, estado y pendientes |

No se modifican Minor, ISA, `CpuVectorInterface`, el frontend, los bancos,
el mapper, la VLSU, SlideUnit ni los benchmarks y sus analizadores.

## Pendientes de Minor

Esta fase no necesita cambios en Minor para ser correcta: el árbitro es
interno a la VPU y no cambia comandos, identidades, retirada ni efectos
arquitectónicos. Sí limita la evidencia que puede producirse hoy:

| Pendiente | Evidencia actual y trabajo necesario |
| --- | --- |
| Slides en la ventana de despacho joven | `Execute::advanceVectorDispatch()` (`src/cpu/minor/execute.cc`) sólo despacha una instrucción joven si ella y la anterior son `DecodedArithmeticOp`. Una slide sólo sale cuando está en cabeza y nada joven sale mientras no se retira, así que **desde Minor una slide nunca coincide con otro comando en la VPU**. Como la memoria es barrera en el secuenciador, hoy no hay contienda entre niveles y `priority` no puede actuar en ejecuciones con offload. Para medirla con la cadena `vslide1down` → `vmin` de Pathfinder o con slides independientes, Minor debe admitir slides junto a aritmética en su ventana. Las slides no acceden a memoria; según la decisión del 13 de noviembre se retiran al ser aceptadas. Es el pendiente «Memoria y slides concurrentes desde CPU» de [3.3-B2][waw-minor] y pertenece a 3.6, con propuesta propia. |
| Memoria junto a cálculo | La contienda de la VLSU con la lane (el caso de la entrega: carga independiente junto a `vmul.vv` → `vadd.vv`) requiere quitar la barrera de memoria (3.4) y el despacho de memoria joven desde Minor con publicación segura (3.5). El grupo `Vlsu` ya está clasificado en el nivel bajo. |
| Separar esperas de Minor y del VRF | Las nuevas pérdidas por arbitraje aportan el lado VRF de la «Evidencia temporal CPU–VPU» de 3.3-B2. Falta medir en Minor el tiempo con capacidad VPU disponible pero sin despacho, para no atribuir al árbitro esperas de despacho. |

Este análisis procede de la lectura de código; no se ha ejecutado una
traza que lo compruebe.

## Pendientes de benchmarks y análisis

Por decisión del equipo, los scripts no se modifican hasta la campaña de
cierre del hito. Antes de lanzarla habrá que:

- Pasar `--vpu-vrf-arbitration` y `--vpu-vrf-arbitration-max-wait` desde
  `benchmarks/run_hito2.py`, `chaining/run.py` y `macc/run.py`, o usar
  `--vpu-set`, y registrar la política en los manifiestos.
- Leer en sus `analyze.py` las estadísticas por grupo y, si interesa, los
  campos `group/level/aged` de la traza.

## Comprobaciones realizadas

- `scons build/RISCV/gem5.opt -j 28`: correcta. Hay dos avisos
  `-Wmissing-field-initializers` en `vrfPort()` de `ara_vlsu.cc` y
  `slide_unit.cc`, que ya existían para `name` y ahora incluyen `group`.
  `VectorEngine` asigna ambos campos al enlazar.
- `python3 -m py_compile` de `VectorEngine.py`, `configuration.py` y
  `riscv_vpu.py`, y `gem5.opt riscv_vpu.py --help`: las opciones nuevas
  aparecen con sus valores.
- `clang-format` en los fuentes nuevos y en las partes modificadas.

## Evidencia pendiente

Propuesta, sin implementar. Se acordará con el equipo antes de crear
pruebas:

1. **Equivalencia.** `run_hito2.py -j 2` con `round_robin`: 13/13 PASS y
   los mismos ticks de ROI que la comprobación de 3.3-B2.
2. **Corrección con prioridad.** `run_hito2.py` con `priority`, RAW/WAR/WAW
   y `per_class`: 13/13 PASS; `macc` (64 y 257 elementos) en offload y
   native; ninguna inversión de orden por palabra en la traza.
3. **Valor de `max_wait`.** `groupMaxGrantWaitCycles` del nivel bajo con
   `max_wait = 0` en las cargas anteriores.
4. **Progreso.** `priority` con `max_wait = 1` y con un valor grande, con
   una entrada por cola: las cargas terminan y la espera máxima respeta la
   cota.
5. **Coste de los conflictos.** Pathfinder tiny y 7×512 con
   `round_robin`, `priority` y dos puertos por banco: ROI, pérdidas dentro
   y entre instrucciones y pares de grupos. Mientras sigan los pendientes
   de Minor, se espera que no haya pérdidas entre niveles; la comparación
   de prioridad con slides o memoria requiere 3.6 o 3.4–3.5.
6. **Micro-kernel sugerido.** Una slide independiente compitiendo en los
   mismos bancos con una cadena `vmul.vv` → `vadd.vv`. Requiere el primer
   pendiente de Minor.

[waw]: <Fase 3.3-B2 - WAW por rangos.md>
[waw-minor]: <Fase 3.3-B2 - WAW por rangos.md#pendientes-de-minor-fuera-de-esta-implementación>
[plan-33]: <../Plan de evolución - Hitos 2 a 5.md#fase-33-disponibilidad-por-rangos-y-chaining-aritmético>
[entrega]: <../hito2/Entrega al hito 3 - Contratos y campaña.md>
[rvv]: https://riscv.github.io/riscv-unified-db/manual/html/isa/isa_20240411/chapters/v-st-ext.html
