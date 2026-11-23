# Fase 3.1-C: unidad de la multiplicación entera

Paquete de la fase 3.1 del [plan de evolución][plan-31] que cubre el
requisito de los [requisitos de T1-T3][t1t3]: «la unidad que ejecuta la
multiplicación entera es configurable; por defecto sigue en la ALU»
(decisión del 16 de noviembre de 2026). Propuesta aprobada el 20 de
noviembre de 2026, tras confirmarse con el equipo. Implementado,
compilado y ejecutado (véase la comprobación).

## Objetivo

Elegir qué clase de unidad de la lane ejecuta `vmul` y `vmacc`:

| `integer_multiply_unit` | Recorrido de los fragmentos |
| --- | --- |
| `alu` (por defecto) | ALU entera, perfil `alu.multiply`. Es el comportamiento del hito 2 |
| `fpu` | FPU: sus contextos (con `per_class`), sus colas de operandos `FpuA/B/C`, sus créditos de resultado y el grupo `FpuOperand` del árbitro del VRF. Perfil `fpu.integer_multiply` |

Pregunta que aborda (O2, O3, O6): cuánto cambia el solapamiento y la
contienda de la lane al pasar la multiplicación entera a la unidad que
también ejecuta el FP, como en Ara, frente a dejarla junto a la suma
entera.

La semántica no cambia. Referencia normativa: RVV 1.0,
[manual oficial, edición 20240411][manual], secciones *Vector
Single-Width Integer Multiply Instructions* y *Vector Single-Width
Integer Multiply-Add Instructions*. Se conservan los SEW bits bajos; no
hay contexto FP ni flags.

## Cómo lo hace Ara

Revisado en el RTL de Ara y AraXL, que coinciden en estos puntos:

- `vfu()` en `hardware/include/ara_pkg.sv` asigna `[VMUL:VFWREDOSUM]` a
  la VMFPU. El rango incluye toda la familia `VMUL`, `VMULH*`, `VMACC`,
  `VNMSAC`, `VMADD` y `VNMSUB`, la división entera y el FP. La VALU no
  tiene multiplicador (`valu.sv` y `simd_alu.sv` no tratan `VMUL`).
- Dentro de la VMFPU hay tres datapaths: `simd_mul` (una instancia por
  EW), `simd_div` y `fpnew`. Pero hay un único puntero de emisión y uno de
  procesado (`vmfpu.sv`): cada instrucción se emite al datapath de su
  `op` y los resultados se recogen en orden. Dos instrucciones de la
  VMFPU no se emiten a la vez; sólo se solapan al vaciar el pipeline.
- `LatMultiplierEW64/32/16 = 1` y `LatMultiplierEW8 = 0` registros de
  pipeline, frente a 4 de la operación FP de 32 bits.

El modelo sigue esa organización con `fpu`: vmul y vmacc juntos y un
hueco de emisión compartido con el FP, con latencia propia. El valor por
defecto sigue siendo `alu`, por la decisión del 16 de noviembre.

## Diseño

1. **Ficha y ubicación separadas.** `OperationTraits::execution` sigue
   siendo la clase semántica (entera, sin contexto FP), y la admisión
   (`VectorSupport::supportsExecution`) no cambia. La unidad física la
   resuelve `laneExecutionUnit(operation, placement)`. Minor, el
   secuenciador y el scoreboard no conocen la ubicación; la VPU no vuelve
   a decodificar.
2. **El distribuidor y la lane usan el mismo valor.** Con `per_class`, el
   distribuidor envía cada tarea por la cola de su clase y la lane la
   admite en los contextos de esa clase. Si no coincidieran, una tarea
   podría bloquear la cola de la otra clase.
3. **Pipeline compartido en la FPU.** La multiplicación entera ocupa las
   `fpu.capacity` entradas del pipeline de suma/multiplicación y su
   intervalo de emisión, con el perfil `fpu.integer_multiply`. Los valores
   por defecto (3 ciclos, intervalo 1) replican `alu.multiply`, para que
   una comparación `alu`/`fpu` sólo cambie la ubicación.
4. **Una sola definición de la semántica.** `computeIntegerMultiply`
   (`vpu/lanes/integer_multiply.{hh,cc}`) la usan la ALU y la FPU.

Alternativas descartadas:

- Cambiar la ficha en tiempo de ejecución: mezcla semántica y ubicación.
- Decidir la unidad en Minor: es microarquitectura de la VPU.
- Un multiplicador independiente dentro de la FPU, como los `simd_mul`
  separados de Ara sin la emisión compartida: Ara no emite dos
  instrucciones a la vez en la VMFPU. Puede añadirse si una medida lo
  justifica.
- Mover sólo `vmul`: Ara ejecuta `vmacc` en el mismo `simd_mul`.

## Archivos

| Archivo | Cambio |
| --- | --- |
| `common/operation_traits.{hh,cc}` | `IntegerMultiplyUnit`, `isIntegerMultiply` y `laneExecutionUnit`; aclaración de `ExecutionClass` |
| `common/vpu_parameters.hh` | `LaneParameters::integerMultiplyUnit` y `FpuParameters::integerMultiply` |
| `vpu/lanes/integer_multiply.{hh,cc}` (nuevos) y `vpu/lanes/SConscript` | Cálculo entero compartido |
| `vpu/lanes/alu.cc` | Usa `computeIntegerMultiply` |
| `vpu/lanes/fpu.{hh,cc}` | Validación sin contexto FP, cálculo sin SoftFloat ni flags, perfil propio y contadores `integerMultiplyElements` e `integerMultiplyAddElements` |
| `vpu/lanes/ara_lane.{hh,cc}` | La admisión usa `laneExecutionUnit` |
| `frontend/task_distributor.{hh,cc}`, `vector_engine.cc` | El distribuidor recibe la misma ubicación |
| `VectorEngine.py`, `configuration.py` | `integer_multiply_unit`, `fpu_integer_multiply_latency` y `fpu_integer_multiply_initiation_interval` |
| `configs/example/riscv_vpu.py` | `--vpu-integer-multiply-unit` y `--vpu-fpu-integer-multiply-latency/-initiation-interval` |

## Fuera de este paquete

- La división y el resto enteros en la FPU. En Ara también están en la
  VMFPU; el requisito sólo pide la multiplicación.
- Las latencias de Ara (`LatMultiplierEW*`) como perfil calibrado. Pueden
  probarse con `--vpu-fpu-integer-multiply-latency`.
- El divisor FP del modelo es un subrecurso paralelo al pipeline; en Ara
  también comparte la emisión de la VMFPU. No cambia aquí.
- `vmulh*`, `vmadd`, `vnmsac` y `vnmsub`: siguen sin admitirse. Si entran,
  `isIntegerMultiply` debe incluirlos.
- Minor, scoreboard y árbitro: sin cambios; `FpuOperand` ya está en el
  nivel alto de la política `priority`.

## Comprobación

El 20 de noviembre de 2026, sobre `7ef119a34c` con los cambios sin
confirmar de 3.3 (resultados en `benchmarks/results/`, ignorado por Git):

- `scons build/RISCV/gem5.opt`: compila sin errores ni warnings nuevos
  (persiste el aviso de GCC 15.2.1). `py_compile` de los tres scripts y
  `riscv_vpu.py --help` muestra las opciones nuevas. `clang-format` sin
  cambios pendientes en las líneas modificadas.
- `run_hito2.py -j 4` con `alu` (`hito2-f31c-alu-…`): **13/13 PASS**, y
  los `simTicks` de offload coinciden caso por caso con la regresión por
  defecto de 3.3-B2 (`f33b2-20261118/hito2-default`).
- `run_hito2.py -j 4` con `fpu` (`hito2-f31c-fpu-…`): 11/13 PASS.
  `examples-int16` y `muldiv` dan FAIL **sólo** porque exigen
  `lane*.alu*.multiplyElements > 0`; sus huellas offload y native
  coinciden y el trabajo aparece en `lane*.fpu.integerMultiplyElements`
  (782 + 704 elementos en `muldiv`).
- `macc` (`f31c-20261120/`): con `alu`, PASS con 64 y 257 elementos. Con
  `fpu` (64, 257, y 64 con `per_class` y RAW/WAR/WAW por rangos), las
  huellas, `fflags` y las 1.576 lecturas con dependencia comprobadas
  por palabra son correctas; el FAIL vuelve a ser sólo la exigencia de
  `lane*.alu*.multiplyAddElements > 0`.

| `macc`, 64 elementos | Ticks del kernel | Ciclos denegados por puerto |
| --- | --- | --- |
| `alu` | 22.729.000 | `AluB` 124, `AluC` 276, `FpuB` 16, `FpuC` 64 |
| `fpu` | 22.729.000 | `FpuB` 140, `FpuC` 340 |
| `fpu`, `per_class` y rangos | 22.559.000 | igual que `macc-perclass` de 3.3-B2 |

Con la misma latencia, el kernel tarda lo mismo: `macc` no solapa
comandos con la configuración por defecto, así que sólo cambia el puerto
por el que esperan los operandos. Estas ejecuciones acreditan el
recorrido y la corrección en ambas ubicaciones, no una ganancia o pérdida
de rendimiento.

## Pendiente

- **Comprobaciones de los benchmarks.** `examples-int16`, `muldiv` y
  `macc` deberían aceptar el trabajo en la ALU o en la FPU según la
  ubicación (por ejemplo, la suma de `alu*.multiplyElements` y
  `fpu.integerMultiplyElements`). Es una propuesta; las pruebas las
  define el equipo.
- **Micro-kernel sugerido.** `vmul` independiente de `vfadd` con
  `per_class`: con `alu` deberían ejecutarse a la vez; con `fpu`,
  compiten por la emisión de la FPU, como en Ara.

[plan-31]: <../Plan de evolución - Hitos 2 a 5.md#fase-31-operandos-resultados-y-contexto-extensibles>
[t1t3]: <Requisitos de T1-T3 para las fronteras del hito 3.md>
[manual]: https://riscv.github.io/riscv-unified-db/manual/html/isa/isa_20240411/chapters/v-st-ext.html
