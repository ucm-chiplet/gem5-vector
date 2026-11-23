# Fase 3.3-B2: WAW por rangos entre comandos aritméticos

Propuesta e implementación autorizadas el 18 de noviembre de 2026, después
de [WAR por rangos][war] y antes del arbitraje configurable de 3.3-C.
El [plan de evolución][plan-waw] incorpora este paquete al hito 3.
La decisión sustituye el WAW conservador de las referencias históricas
como requisito de cierre; el modo conservador sigue disponible.

Estado: implementado, compilado y ejecutado con las comprobaciones que se
detallan al final. No se declara cerrado el hito 3 ni integrada su parte
de Minor. `range_waw` está desactivado por
defecto, igual que las otras ampliaciones por rangos de la fase 3.3.

## Objetivo, alcance y referencia normativa

Permitir el inicio de escritores aritméticos de un destino común sin
esperar al comando escritor anterior completo. Cada palabra conserva el
orden de escritura y cada lectura obtiene la versión que le corresponde.
Atiende O2 y O6: recursos finitos, dependencias y evidencia de ejecución
trazable. No representa una evaluación tecnológica ni una ganancia prevista.

Se conserva el perfil aritmético admitido: enteros de 8/16/32/64 bits y
FP32, acumuladores incluidos, operandos de igual EEW y sin predicación.
Las combinaciones SEW/LMUL siguen siendo las habilitadas por configuración.
No se añaden instrucciones, formatos, codificaciones ni solapamientos
fuente/destino que no admitiese ya la operación.

Referencia consultada: RVV 1.0, [manual oficial, edición 20240411][rvv],
secciones *Vector Operands*, *Vector Tail Agnostic and Vector Mask Agnostic*,
*Prestart, Active, Inactive, Body, and Tail Element Definitions*, *Vector
Single-Width Integer Add and Subtract*, *Vector Integer Min/Max
Instructions*, *Vector Single-Width Integer Multiply-Add Instructions*,
*Vector Single-Width Floating-Point Fused Multiply-Add Instructions* y
*Precise vector traps*. WAW por palabras es una decisión microarquitectónica;
no modifica la semántica ni prescribe una latencia RVV.

## Comportamiento y configuración

`range_waw` (`--vpu-range-waw`) es independiente de `range_chaining`
(RAW) y de `range_war`. Sólo se relaja un conflicto si ambos comandos son
aritméticos y publican sus accesos en la disponibilidad por palabras.

| Riesgo | Con su opción desactivada | Con su opción activada |
| --- | --- | --- |
| RAW | Espera al productor completo | Cada lectura espera las escrituras anteriores de sus bytes |
| WAR | Espera al lector completo | Cada escritura espera sus lecturas anteriores; `result` añade una espera antes de leer operandos |
| WAW | Espera al escritor completo | Cada escritura espera las escrituras anteriores de sus bytes |
| Cualquier riesgo con memoria o slides | Conservador | Conservador |

Activar WAW por sí solo no elimina los otros conflictos. Por ejemplo:

```asm
vmin.vv v8, v9, v8
vadd.vv v8, v10, v8
```

La segunda instrucción tiene RAW, WAR y WAW sobre `v8`, porque la primera
también lo lee. Necesita también `range_chaining` y `range_war` para iniciar
antes del cierre de la primera. Cada lectura
espera el `WriteAck` del mínimo de esa palabra y la suma sólo sobrescribe
sus bytes cuando ya no hay lecturas ni escrituras anteriores pendientes.
Los dos `vmacc` de un acumulador compartido tienen la misma necesidad.

Ejemplo de ejecución con el micro-kernel existente:

```sh
python3 benchmarks/macc/run.py \
  --config-arg=--vpu-range-chaining \
  --config-arg=--vpu-range-war \
  --config-arg=--vpu-range-waw
```

## Responsabilidades, interfaces y recursos

- **Scoreboard.** Conserva las reservas de grupos completos hasta el cierre.
  `HazardSet::rangeWaw` informa de WAW relajado y no bloquea `any()`.
  `hazards(..., relax_waw)` mantiene bloqueantes las reservas no encadenables,
  incluso si otra reserva del mismo grupo admite rangos.
- **Secuenciador.** Inicia en orden y conserva `max_active_commands`.
  Registra las palabras antes de enviar tareas; `rangeWawStarts` cuenta un
  inicio que deja WAW a la disponibilidad. Un comando puede contar también
  como inicio RAW o WAR; esos contadores no son sumandos excluyentes.
- **Disponibilidad.** Una slice por LRF mantiene comandos por antigüedad,
  bytes esperados/pendientes de escritura y lecturas contadas por acceso.
  `readable()` consulta escrituras anteriores; `writable()` consulta
  lecturas y escrituras anteriores. La tabla está acotada por los comandos
  activos y la geometría del VRF; no añade una cola ilimitada.
- **Lane.** Consulta antes de ofrecer cada lectura o writeback. Un resultado
  bloqueado conserva su contexto, buffer y crédito hasta `WriteAck` y no se
  ofrece al LRF mientras no sea elegible. La espera se reevalúa por ciclo.
  `rangeWriteWaitCycles` incluye retenciones WAR y WAW; no las separa.
  La política WAR `result` mantiene su condición adicional antes de las
  lecturas y sigue consultando `writable()` al escribir.
- **LRF y bancos.** Conservan sus interfaces y arbitraje. El LRF publica la
  lectura tras capturar los datos y la escritura tras aplicarla, antes de
  responder al solicitante. Las publicaciones verifican accesos declarados,
  orden RAW/WAR/WAW y ausencia de bytes de escritura duplicados.
- **Cierre.** El secuenciador da de baja los rangos y libera la reserva
  cuando ya no quedan accesos pendientes y la unidad ha terminado. Los
  callbacks, flags y efectos CPU conservan el contrato existente.

La identidad sigue siendo `CommandKey` → `TaskKey` → fragmento →
`VrfAccessKey`. La consulta recibe la palabra mapeada y su máscara de bytes;
la confirmación identifica el acceso del comando original. No se introduce
decodificación, `StaticInst` ni `DynInst` en la VPU.

### Versiones de datos y progreso

Para un escritor A, un lector B y un escritor C, en ese orden, B espera las
escrituras de A y C espera las lecturas de B. B ya conserva los datos en su
respuesta/cola cuando se publica su lectura; C puede sobrescribir después
sin destruir el valor que usará B. Una fuente repetida declara todas sus
lecturas, incluido `vd` como acumulador: liberar sólo la primera sería
incorrecto. A su vez, cada escritor espera todos los anteriores que tengan
bytes coincidentes pendientes. Se mantiene el orden incluso con tres o más
escritores y cierres fuera de orden entre palabras distintas.

La espera sólo apunta a comandos anteriores. En cada clase, el distribuidor
y los flujos mantienen el orden de admisión: un fragmento joven no ocupa
antes el recurso que necesita uno anterior de su misma clase. Con
`per_class`, las clases conservan contextos y buffers propios; con `shared`,
la admisión por tarea conserva el orden global. La retención de un writeback
no ocupa el árbitro del LRF. Se conserva su arbitraje round-robin y los
límites de puertos y bancos. La política de prioridad configurable pertenece
a 3.3-C.

No se añaden renombramiento, ROB, bypass ni buffers adicionales: no son
necesarios para ordenar el perfil de accesos actual y exigirían contratos
propios. Se conserva el mapper, sin asociar la identidad a una topología
futura de clústeres ni activar IME.

## Archivos modificados

Rutas relativas a `src/cpu/vector_engine/`, salvo indicación:

| Archivos | Cambio |
| --- | --- |
| `frontend/vector_scoreboard.{hh,cc}` | Clasificación y relajación selectiva WAW |
| `frontend/ara_sequencer.{hh,cc}` | Opción WAW en los hooks, consulta y `rangeWawStarts` |
| `vpu/register_file/word_availability.{hh,cc}` | Contrato WAW y comprobaciones de publicación |
| `vpu/lanes/ara_lane.{hh,cc}` | Documentación de retención y diagnóstico WAR/WAW |
| `common/vpu_parameters.hh` | `rangeWaw` |
| `VectorEngine.py`, `configuration.py`, `vector_engine.cc` | Parámetro y conexión de slices con cualquiera de RAW/WAR/WAW |
| `configs/example/riscv_vpu.py` (raíz) | `--vpu-range-waw` |
| Este documento, README del hito 3 y plan de evolución | Diseño, estado, evidencia y pendientes de Minor |

No se modifican Minor, ISA, `CpuVectorInterface`, `TaskDistributor`, LRF,
bancos, VLSU, slides ni fuentes o analizadores de benchmarks.

## Pendientes de Minor: fuera de esta implementación

La revisión de código mantiene los siguientes límites. Son trabajo de
integración posterior, especialmente de 3.5, y no se consideran resueltos
por disponer de WAW por rangos en la VPU.

| Pendiente | Evidencia actual y trabajo necesario |
| --- | --- |
| Alimentar comandos separados por trabajo escalar | `Execute::advanceVectorDispatch()` exige `execSeqNum` consecutivos. Eliminar esa restricción requiere ejecutar realmente el trabajo escalar intermedio y capturar sus resultados, sin despacho especulativo. |
| Progreso escalar y control de bucle | La ruta escalar sigue ejecutándose funcionalmente en `commitInst()` y la instrucción vectorial en cabeza espera `Completed`. Hay que aplicar la retirada temprana acordada para las clases seguras y demostrar avance útil de punteros, contadores y saltos resueltos. Ampliar la ventana no basta. |
| Seguimiento posterior a la retirada | Conservar `CommandKey`, contexto, obligaciones y respuesta terminal única hasta completar, aunque la instrucción aritmética o slide se retire al aceptar. Fijar la propiedad entre Minor y `CpuVectorInterface`. |
| Memoria y slides concurrentes desde CPU | El despacho joven exige `DecodedArithmeticOp` en ambos comandos. La ampliación debe coordinarse con memoria en vuelo y publicación segura de 3.4–3.5 y con slides de 3.6; no basta relajar el backend. |
| Efectos CPU, flags y sincronización | Hoy `commitInst()` aplica `fflags`, `vstart` y estados VS/FS después de `Completed`. La retirada temprana debe definir visibilidad y sincronización con CSRs/configuración y conservar operandos y redondeo capturados. No trasladar estas escrituras a callbacks de la VPU. |
| Resultados escalares | `CpuVectorInterface::completed()` aún rechaza `scalarResult`. Su activación requiere dependencia del registro escalar, recepción por identidad y aplicación en el punto seguro definido. |
| Faults, interrupciones y drain | Mantener las garantías vigentes. La integración futura debe evitar efectos jóvenes indebidos, esperar la seguridad de direcciones antes de retirar memoria y concretar errores tardíos, squash y cierre de comandos ya retirados. |
| Evidencia temporal CPU–VPU | Registrar tiempo con capacidad VPU disponible pero sin despacho por Minor, ocupación del seguimiento y solapamiento útil. Separarlo de esperas RAW/WAR/WAW, admisión de lanes y contención del VRF. |

El detalle aprobado de progreso escalar se mantiene en la sección
[Progreso escalar con comandos vectoriales pendientes][minor-plan].
No se reabren los pendientes históricos del hito 2 como requisito previo
para este paquete.

## Límites y comprobaciones

Se conserva el aislamiento de `vstart != 0`, la barrera de memoria y el
cierre completo antes de interrupciones/drain. Sólo se declaran bytes de
`[vstart, vl)`: tail, prestart y rangos vacíos no producen escrituras
ficticias. La predicación sigue rechazada; la integración de `mu/ma` y bits
de máscara pertenece a 3.2. No se anuncia reinicio concurrente ni memoria
concurrente con faults precisos por este cambio.

La integración de WAW con memoria pertenece a 3.5 y con slides/rangos entre
lanes a 3.6. AXPY FP64, geometría mixta, clústeres e IME conservan sus fases.

### Comprobación registrada el 18 de noviembre de 2026

Sobre `7ef119a34c-dirty`, con los cambios anteriores del árbol preservados.
Resultados, comandos, configuraciones, trazas y logs locales en
[`benchmarks/results/f33b2-20261118/`][evidencia], ignorado por Git. El
manifiesto identifica fuentes y binario; la documentación versionada recoge
los resultados y sus límites. No se crean ni modifican pruebas o benchmarks.

- `git diff --check` y `python3 -m py_compile` de los tres Python
  modificados: sin errores. La configuración declarativa transmite
  `range_waw=False` y `True` correctamente.
- Compilación dirigida de scoreboard, secuenciador, disponibilidad y lane,
  seguida de `scons -Q build/RISCV/gem5.opt -j 2`: correcta. Se usó
  `CCACHE_DIR=/tmp/vpu-33b2-ccache` porque el caché predeterminado no era
  escribible en el sandbox. El build mantiene el aviso de GCC 15.2.1 fuera
  del intervalo de soporte anunciado por este árbol; no acredita cobertura
  de la matriz de compiladores.
- `benchmarks/run_hito2.py -j 2`: **13/13 PASS** por defecto y **13/13
  PASS** con RAW/WAR/WAW y `per_class`. Ambas campañas comparan offload y
  native; incluyen las 22 combinaciones SEW/LMUL de `widths`, reintentos
  de memoria y los casos existentes de faults/`vstart`. No todas esas
  cargas provocan escritores aritméticos solapados sobre un mismo destino.
- `macc` (64 elementos): **offload y native PASS**, incluidos los flags
  FP, con WAW solo; RAW+WAW; los tres riesgos con `shared`; los tres con
  `per_class`; y estos últimos con la política WAR `result`.
  Las reglas existentes RAW/WAR comprueban 1.576 lecturas y 1.108 escrituras
  respectivamente, sin errores, en el caso de los tres riesgos activos.
- `macc` (257 elementos), `per_class`, política `result`, un contexto por
  clase y una entrada por cola de operando: **offload y native PASS**.
  Ejercita finales parciales con recursos mínimos y 33 parejas WAW
  aritméticas solapadas; no aparecen errores en la inspección de trazas.

Comparación de la ROI de `macc`, 64 elementos, misma configuración salvo
WAW, con RAW y WAR activos y admisión `shared`:

| Medida | WAW conservador | WAW por palabras |
| --- | --- | --- |
| Ciclos CPU de la ROI | 22.647 | 22.559 |
| `rangeWawStarts` | 0 | 8 |
| Espera WAW en el secuenciador (ticks) | 160.000 | 0 |
| Parejas WAW aritméticas con inicios solapados en la traza | 0 | 8 |

El caso conservador con RAW activo coincide también exactamente en ROI y
huella con la ejecución guardada antes de recompilar (22.647.000 ticks).
Activar sólo RAW+WAW mantiene esos tiempos: sigue bloqueando WAR. Activar
sólo WAW conserva RAW/WAR y no solapa esos acumuladores. La ausencia de
espera WAW en el secuenciador no significa que desaparezcan todas las
dependencias ni que aparezca necesariamente una ganancia.

**Orden observado.** Inspección de las concesiones de `VrfArbitration`,
usando el lector de trazas existente y agrupando por lane/banco/fila:
1.216 escrituras con un escritor anterior de la misma palabra, sin
inversiones WAW, más las restricciones RAW/WAR sobre palabras observadas.
Ese total incluye memoria y reutilización entre tiras; 60 son escrituras
aritméticas con escritor aritmético previo, y ocho parejas se solapan.
No es una comprobación general de máscaras de bytes: la traza actual no
las imprime. Las comprobaciones internas de publicación sí las utilizan.

Una pareja concreta de `vmacc.vv` en `macc-all/offload/trace.out`:

| Comando | Inicio (ticks) | Finalización (ticks) |
| --- | --- | --- |
| 335, escritor anterior | 41.068.000 | 41.087.000 |
| 336, escritor joven | 41.069.000 | 41.098.000 |

El joven inicia 18 ciclos antes de la finalización del anterior y escribe
después de él en las palabras compartidas. Esto acredita solapamiento
aritmético; no depende sólo de contar entradas de cola.

**Pathfinder oficial `tiny`, una repetición**, geometría por defecto,
ventana Minor 4, RAW/WAR y `per_class`, variando sólo `range_waw`:
offload y native PASS, huella `sum=1731 xor=29`. La ROI pasa de 48.943 a
47.596 ciclos CPU (−2,75 %); la espera WAW pasa de 1.860.000 a 0 ticks y
hay 124 inicios WAW por rangos. Es otra carga/configuración que el tiny
de 100 repeticiones o el kernel Ara 7×512 de documentos anteriores.
No se extrapolan sus ganancias ni se acredita progreso escalar por ello.

### Evidencia que aún falta

Las cargas WAW anteriores son acumulaciones o actualizaciones que también
tienen RAW/WAR. En ellas `rangeWriteWaitCycles` es cero: el consumidor
espera sus operandos y llega al writeback después del escritor anterior.
Queda por acordar con el equipo un caso de escritores independientes, con
el joven más rápido, que fuerce retención específicamente por WAW, y una
cadena de tres escritores con lector intermedio. No se crea una prueba
adicional para cubrirlos sin petición del equipo.

La campaña general recorre LMUL enteros y fraccionales, pero `macc` utiliza
m1: esa campaña no acredita WAW solapado para todos los grupos, cambios
de EEW ni solapamientos parciales de grupos. Tampoco se ha provocado una
interrupción o un drain a mitad de una retención WAW. Estas combinaciones
y la futura integración de máscaras, memoria y slides conservan sus
pendientes; el paquete no se presenta como validación exhaustiva ni cierre
de toda la fase 3.3.

[war]: <Fase 3.3-B - WAR por rangos.md>
[plan-waw]: <../Plan de evolución - Hitos 2 a 5.md#h3-waw-por-rangos>
[minor-plan]: <../Plan de evolución - Hitos 2 a 5.md#progreso-escalar-con-comandos-vectoriales-pendientes>
[rvv]: https://riscv.github.io/riscv-unified-db/manual/html/isa/isa_20240411/chapters/v-st-ext.html
[evidencia]: ../../benchmarks/results/f33b2-20261118/
