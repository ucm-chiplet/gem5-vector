# Fase 3.1-B: lectura del destino como acumulador

Segundo paquete de la fase 3.1 del [plan de evolución][plan-31]. La
propuesta se aprobó el 16 de noviembre de 2026. El código compila, no
cambia los casos existentes y las cuatro instrucciones se ejecutan con
el micro-kernel [`macc`][macc] en offload y native (véase la
comprobación).

## Objetivo

Añadir el tercer operando que dejó pendiente la
[fase 3.1-A][f31a]: el valor previo de `vd`, leído como acumulador. Entra
junto con las instrucciones que lo usan, en offload y sin máscara
(`vm=1`):

| Instrucción | Semántica | Anchos | Unidad |
| --- | --- | --- | --- |
| `vmacc.vv vd, vs1, vs2` | `vd[i] = (vs1[i] × vs2[i]) + vd[i]`, SEW bits bajos | 8, 16, 32 y 64 | ALU, perfil `multiply` |
| `vmacc.vx vd, rs1, vs2` | `vd[i] = (x[rs1] × vs2[i]) + vd[i]` | 8, 16, 32 y 64 | ALU, perfil `multiply` |
| `vfmacc.vv vd, vs1, vs2` | `vd[i] = +(vs1[i] × vs2[i]) + vd[i]`, un redondeo | binary32 | FPU, pipeline `addMultiply` |
| `vfmacc.vf vd, rs1, vs2` | `vd[i] = +(f[rs1] × vs2[i]) + vd[i]`, un redondeo | binary32 | FPU, pipeline `addMultiply` |

Referencia normativa: RVV 1.0, [manual oficial, edición 20240411][manual],
secciones *Vector Single-Width Integer Multiply-Add Instructions*,
*Vector Single-Width Floating-Point Fused Multiply-Add Instructions*,
*Vector Floating-Point Instructions* (NaN-boxing del escalar) y *Vector
Operands*.

Pregunta que aborda (O2, O6): cuánto cuesta leer un tercer operando con
la correspondencia actual de registros a bancos, en la que los tres
operandos de una palabra caen en el mismo banco. Es además el camino del
acumulador y del escalar FP que necesita AXPY (3.8).

## Diseño

- **El acumulador lo decide la ficha.** `OperationTraits::readsDestination`
  indica que la operación lee el `vd` previo. El comando no lleva un campo
  nuevo, porque en la familia FMA de RVV el acumulador es siempre `vd`.
  `describeOperands` declara entonces `vd` como `Accumulator`/`ReadWrite`,
  y el scoreboard lo cuenta como lectura y escritura. Hoy no cambia el
  tiempo: el WAW conservador ya hacía esperar. Sí deja el lector correcto
  para el WAR por rangos de 3.3.
- **Distribución.** `LaneTask::accumulatorRange` es el rango de `vd` del
  fragmento. Coincide con `destinationRange` y comparte su mapeo, así que
  el corte por fronteras de lane no cambia.
- **Tercer flujo de lectura.** Cada clase (ALU y FPU) tiene un flujo ACC
  con su cola de `operand_entries_per_source` entradas, como LHS y RHS.
  Sólo visita los fragmentos que lo usan. Para los demás, ACC nace servido
  al admitir el fragmento (`requested` y `ready`) y no ocupa entrada.
- **Sin interbloqueo.** Se conserva el argumento de la 3.1-A: los flujos
  sirven y la unidad consume en orden de admisión. Las entradas de ACC
  las ocupan los fragmentos más antiguos de la clase que lo usan, así que
  lo que le falta al fragmento más antiguo siempre se puede leer.
- **Puertos del VRF.** Cada lane presenta `AluA`, `AluB`, `AluC`, `FpuA`,
  `FpuB` y `FpuC`, y después un `DstN` por contexto. El orden relativo de
  los puertos existentes no cambia. `accessId` pasa a
  `fragmentId * 4 + papel` (LHS, RHS, ACC y destino).
- **Unidades.** `ExecutionBundle::accumulator` lleva el `vd` previo; está
  vacío en las demás operaciones. La ALU calcula `vs1 * vs2 + vd` en
  aritmética módulo 2^64 y conserva los SEW bits bajos. La FPU usa
  `f32_mulAdd` (un solo redondeo) y la NaN canónica de RISC-V. Los flags
  se agregan por bundle y Minor los aplica al retirar, como antes.
- **Escalar FP.** Decode marca la fuente como registro `f`
  (`ScalarOperandRef::floatRegister`). Execute lee los 64 bits del
  registro una vez y aplica `ElementCodec::unboxFloatScalar`: con
  FLEN > SEW se usan los SEW bits bajos sólo si el valor está NaN-boxed y,
  si no, la NaN canónica. Decode comprueba además que la tercera fuente
  que gem5 registra (`Vs3`) es el propio `vd`.

### Requisito de T1-T3 para la fase 3.1

El [documento de requisitos][t1t3] pide que una FU pueda recibir trabajo
de más de una clase de tarea sin cambiar su protocolo. La ALU y la FPU
sólo ven `ExecutionBundle` y devuelven `ExecutionResult`, identificados
por `LaneFragmentKey`, y ya no suponen dos operandos fijos: el acumulador
es un tercer buffer opcional. Una segunda clase de tarea, por ejemplo un
fragmento IME, entraría como otro productor de bundles con su propia
`TaskKey`. Lo que habría que definir es el arbitraje entre productores
por la unidad, no un protocolo nuevo de operandos o resultados.

El otro requisito de 3.1, que la multiplicación entera pueda ejecutarse
en una unidad configurable, no entra en este paquete (véase abajo).

### Archivos

| Archivo | Cambio |
| --- | --- |
| `common/vector_types.hh` | `MultiplyAdd` y `FloatMultiplyAdd` |
| `common/operation_traits.{hh,cc}` | `readsDestination`; fichas de las dos operaciones (`vfmacc` admite `.vf`); `vd` como `Accumulator`/`ReadWrite` |
| `common/lane_task.hh`, `common/execution_types.hh` | `accumulatorRange` y `accumulator` |
| `common/element_codec.{hh,cc}` | `unboxFloatScalar` |
| `common/vpu_parameters.hh`, `configuration.py` | Descripción de las tres colas por clase |
| `frontend/task_distributor.cc` | Rango del acumulador |
| `vpu/lanes/ara_lane.{hh,cc}` | Flujo ACC, puertos `AluC`/`FpuC`, `accBuffers`, `accessId` con 4 papeles |
| `vpu/lanes/alu.{hh,cc}`, `vpu/lanes/fpu.{hh,cc}` | Cálculo, validación del acumulador y contadores `multiplyAddElements` y `multiplyAdd32Elements` |
| `vector_engine.cc` | Número de puertos y colas por lane |
| `src/cpu/minor/{decode.cc,execute.cc,vector_types.hh}` | Catálogo, comprobación de `Vs3`, fuente `f[rs1]` y NaN-unboxing |

### Fuera de este paquete

- Multiplicación entera en una unidad configurable, resultados escalares,
  formatos de máscara, descriptores de stride e índices e identidad
  separada de la ubicación: resto de la fase 3.1 (propuesto como 3.1-C).
- `vnmsac`, `vmadd`, `vnmsub`, `vfmadd`, `vfnmacc` y el resto de la
  familia, y las demás formas `.vf`.
- FP64 y AXPY (3.8), máscaras (3.2), chaining y WAR por rangos (3.3).
- Un parámetro propio para el tamaño de la cola del acumulador o un perfil
  temporal `multiplyAdd`: sólo si una medida o calibración lo justifica.
- La correspondencia de registros a bancos no cambia: el conflicto de los
  tres operandos es lo que se quiere medir.

## Comprobación

El 16 de noviembre de 2026, con 3.1-B y 3.1-D juntas sobre `ca13a95b9c`:

- `scons build/RISCV/gem5.opt` compila sin errores ni warnings nuevos.
- `benchmarks/run_hito2.py -j 8`: 13 de 13 casos PASS. Los `simTicks` de
  offload coinciden caso por caso con la ejecución guardada anterior
  (`hito2-20261113T132637`, sobre `1a522680a9-dirty`).
- Kernel de Ara con la geometría de Ara (`results/f31bd_banks8`): 512/512
  resultados correctos, 12.835 ciclos y 576 ciclos de conflicto por lane,
  todos `AluA + AluB`. Es lo mismo que `f31_banks8` tras la 3.1-A.

Estas pruebas acreditan que las operaciones que ya existían no cambian.

### Ejecución de las instrucciones nuevas

El mismo día, con el micro-kernel [`macc`][macc] (64 elementos, m1):

- `vmacc.vv/.vx` con SEW 8, 16, 32 y 64, y `vfmacc.vv/.vf` en binary32:
  PASS en offload y native, verificados elemento a elemento contra una
  referencia escalar (`fmadd.s` para FP) y con la misma huella en ambos
  modos.
- `vfmacc.vf` con `f[rs1] = 0x000000003fc00000`, que no está NaN-boxed:
  todos los resultados son la NaN canónica `0x7fc00000`, en offload y en
  native.
- `fflags` tras el kernel vale NX y nada más, igual en ambos modos: Minor
  aplica al retirar los flags que agrega la FPU.
- La regla por palabra se cumple en las 1.576 lecturas con dependencia,
  también las del acumulador.

Barrido de la fila «Lectura desacoplada de operandos» de la ficha de
campaña de la [entrega al hito 3][entrega] (ciclos denegados por puerto
en las cuatro lanes):

| Configuración | Ticks del kernel | `AluB` / `AluC` / `FpuB` / `FpuC` |
| --- | --- | --- |
| Por defecto (2 entradas por cola, 1 puerto por banco) | 22.729.000 | 124 / 276 / 16 / 64 |
| 1 entrada por cola | 22.771.000 (+0,2 %) | 248 / 552 / 32 / 128 |
| 2 puertos por banco | 22.611.000 (−0,5 %) | 32 / 76 / 0 / 16 |

El flujo del acumulador (`AluC`) es el que más espera, como se esperaba
con los tres operandos de una palabra en el mismo banco. El tiempo total
apenas cambia porque la memoria, que sigue siendo una barrera, domina el
kernel. Sólo se ha ejecutado m1; los valores FP especiales (infinitos,
NaN de entrada) y otros flags siguen sin ejecución registrada.

[plan-31]: <../Plan de evolución - Hitos 2 a 5.md#fase-31-operandos-resultados-y-contexto-extensibles>
[f31a]: <Fase 3.1-A - Lectura desacoplada de operandos.md>
[t1t3]: <Requisitos de T1-T3 para las fronteras del hito 3.md>
[entrega]: <../hito2/Entrega al hito 3 - Contratos y campaña.md>
[macc]: <../../benchmarks/macc/README.md>
[manual]: https://riscv.github.io/riscv-unified-db/manual/html/isa/isa_20240411/chapters/v-st-ext.html
