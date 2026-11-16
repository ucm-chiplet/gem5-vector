# Fase 3.1-A: lectura desacoplada de operandos

Primer paquete de la fase 3.1 del [plan de evolución][plan-31]. La
propuesta se aprobó el 13 de noviembre de 2026 con 2 entradas por cola
por defecto. La decisión de diseño está en la sección 5 de la
[entrega al hito 3][entrega].

## Problema

En el hito 2, cada lane leía los operandos de un fragmento (una palabra)
por parejas:

- Reservaba a la vez la entrada de `Lhs` y la de `Rhs` y publicaba las dos
  lecturas en el mismo ciclo.
- Con `operand_entries_per_source` = 1, sólo un fragmento por clase
  recogía operandos.

Con la correspondencia de registros a bancos actual, los dos operandos de
una palabra caen en el mismo banco. Cada palabra perdía un ciclo: en el
kernel de Ara con la geometría de Ara, eran 1.134 ciclos, el 8,1 % del
kernel ([conflictos de bancos][conflictos]).

## Diseño

Es el esquema de las colas por operando de Ara (`AluA`, `AluB`,
`MulFPUA`...).

- **Un flujo por operando y clase.** Cada operando de cada clase (ALU y
  FPU) tiene un flujo de lectura propio y una cola de
  `operand_entries_per_source` entradas.
- **Orden de admisión.** Cada flujo recorre los fragmentos de su clase en
  orden de admisión. Reserva una entrada y publica la lectura, con a lo
  sumo una oferta abierta. Al concederse, publica la del fragmento
  siguiente para el ciclo siguiente: una lectura por ciclo y flujo.
- **Ejecución.** Un fragmento pasa a ejecutarse cuando tiene todos sus
  operandos. Libera sus entradas al entrar en la unidad, que ya ha
  copiado los datos.
- **Escalares.** Un escalar ocupa su entrada de `Rhs` replicado, sin leer
  el VRF.
- **Sin interbloqueo.** Los flujos sirven y la unidad consume en el mismo
  orden. Una cola llena sólo frena su propio flujo, y lo que le falta al
  fragmento más antiguo de la clase siempre se puede leer. Ya no hace
  falta la reserva por parejas, que existía para que dos fragmentos no se
  quedaran cada uno con un solo operando.
- **Puertos del VRF.** Cada lane presenta un puerto por flujo (`AluA`,
  `AluB`, `FpuA`, `FpuB`) y uno de escritura por contexto (`DstN`).
  Después van los de la VLSU (`VlsuN`) y la SLDU (`SlideN`).
- **Trazas.** `VrfRequestPort` lleva el nombre, y la traza `VrfArbitration`
  lo imprime (`port=`). La traza toma la clave y el registro de cada
  candidato al hacer la instantánea, porque el flujo publica su petición
  siguiente en la misma oferta al ser concedido.

### Archivos

| Archivo | Cambio |
| --- | --- |
| `vpu/lanes/ara_lane.{hh,cc}` | Flujos por clase y operando en lugar de la reserva por parejas; puertos de lectura por flujo y de escritura por contexto |
| `common/vpu_parameters.hh`, `configuration.py`, `VectorEngine.py`, `configs/example/riscv_vpu.py` | `operand_entries_per_source` son las entradas de cada cola de operando; 2 por defecto |
| `vpu/register_file/vrf_port.hh`, `vector_engine.cc` | Nombre del puerto; nombres de los de VLSU y SLDU |
| `vpu/register_file/lane_register_file.{hh,cc}` | Copia de la clave y el registro en la instantánea; `port=` en la traza |
| `benchmarks/vrf_bank_conflicts/analyze_gem5_vrf.py` | Usa el nombre del puerto; las trazas anteriores se siguen leyendo por índice |

### Fuera de este paquete

- La tercera cola (lectura del destino como acumulador), que entra con
  3.1-B junto con la operación que la usa.
- La política del árbitro del VRF (3.3) y el chaining.

## Resultados

Kernel de Ara `run_vector_short_m4` con la geometría de Ara (VLEN 4096, 4
lanes, 8 bancos). Todos los escenarios dan 512/512 resultados correctos.

| Escenario | Antes (hito 2) | Después | Sin conflictos (2 puertos por banco) |
| --- | --- | --- | --- |
| Configuración por defecto | 13.950 | **12.835** | 12.817 |
| 1 entrada por cola | 13.950 | 13.969 | — |
| 4 entradas por cola | — | 12.835 | — |
| 2 entradas y 2 resultados por clase | 11.953 (2 parejas) | 12.241 | 11.647 |
| 2 bancos por lane | 13.950 | 13.393 | — |

- Con la configuración por defecto, el kernel baja un 8,0 % y queda a 18
  ciclos del límite sin conflictos. Los conflictos dentro de una
  instrucción bajan de 1.152 a 576 ciclos, y ya casi no cuestan tiempo.
  `vmin.vv` pasa de 263 a 201 ciclos.
- Con 1 entrada no hay mejora: el desacoplamiento necesita que un flujo
  pueda adelantarse al menos una palabra.
- Con 2 resultados por clase, el diseño anterior con 2 parejas era un
  2,4 % más rápido. Con 4 contextos por lane, el ritmo lo marca cuántos
  fragmentos hay en vuelo. Las parejas dejaban avanzar el `Lhs` del
  fragmento siguiente, en otro banco, mientras el `Lhs` anterior esperaba
  un conflicto. Un flujo en orden, como en Ara, no puede. Es una
  diferencia del modelo de Ara, no un defecto: el árbitro con prioridad
  de 3.3 es el sitio para estudiarla.

En la regresión del hito 2 (VLEN 256, 2 lanes) el tiempo de la región de
medida cambia entre −0,4 % y +0,4 %.

## Comprobación

- `benchmarks/run_hito2.py`: 13 de 13 casos pasan.
- Capacidades mínimas, con 1 entrada por cola y con 1 entrada y 1
  contexto por lane: `concurrency --variant=mixed` (ALU y FPU a la vez),
  `dependencies`, `pathfinder` y `muldiv` pasan en offload, sin bloqueos.
- Escenarios de la tabla en `benchmarks/vrf_bank_conflicts/results/f31_*`
  (ignorados por Git), con `analyze_gem5_vrf.py`.

[plan-31]: <../Plan de evolución - Hitos 2 a 5.md#fase-31-operandos-resultados-y-contexto-extensibles>
[entrega]: <../hito2/Entrega al hito 3 - Contratos y campaña.md>
[conflictos]: <../hito2/Pathfinder - conflictos de bancos del VRF.md>
