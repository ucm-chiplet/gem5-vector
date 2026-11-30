# Valores por defecto: de hito 2 a Ara

Desde la fase 3.8 (30 de noviembre de 2026, decisión del usuario), los
valores por defecto de la VPU, de MinorCPU y de `riscv_vpu.py` siguen a
Ara en su configuración por defecto, tan de cerca como permite el modelo.
Este documento registra los valores anteriores, que llamamos del hito 2, y
de dónde sale cada valor nuevo.

**Cómo recuperar los anteriores.** `riscv_vpu.py --profile hito2` los
aplica todos; las opciones explícitas siguen prevaleciendo. En la
regresión, `run_hito2.py --profile hito2`. Con ese perfil, los 12 casos
con ROI tenían exactamente los mismos ticks que antes del cambio
(comprobado sobre `7434d76f89`). La corrección posterior de Minor, que hace
esperar al store buffer a los `ecall` y m5ops, alarga algunas ROI unos
pocos ciclos: Pathfinder +11 ciclos y `examples-int16` +1 %; los otros 10
casos no cambian.

**Fuentes de Ara.** Checkout local `ara` en `b97e5e7dd0`:
`config/default.mk`, `hardware/include/ara_pkg.sv`,
`hardware/src/lane/operand_queues_stage.sv`, `valu.sv` y `vmfpu.sv`.
CVA6 con Ara retira como se fijó en la [entrega al hito 3][entrega],
sección 5.

## Valores

| Parámetro | Hito 2 | Desde la 3.8 | Referencia en Ara |
| --- | --- | --- | --- |
| VLEN (`--vlen`) | 256 | 4096 | `config/default.mk`: `vlen ?= 4096` |
| `vrf.num_lanes` | 2 | 4 | `nr_lanes ?= 4` |
| `vrf.banks_per_lane` | 2 | 8 | `NrVRFBanksPerLane = 8` |
| `vrf.arbitration` | `round_robin` | `priority` | Prioridad de ALU/FPU sobre máscara, VLSU y slides (3.3-C) |
| `supported_sews` | 16, 32 | 8, 16, 32, 64 | Ara admite todos los SEW hasta ELEN = 64 |
| `supported_lmuls` | m1 | mf8--m8 | Ara admite LMUL fraccional y entero |
| `command_queue_entries` | 4 | 8 | `NrVInsn = 8` instrucciones en vuelo |
| `max_active_commands` | 4 | 8 | `NrVInsn = 8` |
| `lane.admission` | `shared` | `per_class` | Colas por unidad (`ValuInsnQueueDepth`, `MfpuInsnQueueDepth`) (3.3-A2) |
| `lane.task_entries` | 4 | 4 (sin cambio) | `ValuInsnQueueDepth = MfpuInsnQueueDepth = 4` |
| `lane.integer_multiply_unit` | `alu` | `fpu` | La VMFPU ejecuta `vmul`/`vmacc` (3.1-C) |
| `lane.alu.operand_entries_per_source` | 2 | 5 | `operand_queue` de `AluA`/`AluB`: `DataBufDepth = 5` |
| `lane.alu.result_entries` | 1 | 2 | `valu.sv`: `ResultQueueDepth = 2` |
| `lane.fpu.operand_entries_per_source` | 2 | 5 | `MfpuA/B/C`: `DataBufDepth = 5` |
| `lane.fpu.result_entries` | 1 | 2 | `vmfpu.sv`: `ResultQueueDepth = 2` |
| `lane.fpu.capacity` | 1 | 5 | fpnew segmentado: tantos bundles como etapas de FP64 |
| `lane.fpu.add_multiply_latency` | 4 | 4 (sin cambio) | `LatFCompEW32 = 4` |
| `lane.fpu.add_multiply_64_latency` | — (nuevo) | 5 | `LatFCompEW64 = 5` |
| `lane.fpu.integer_multiply_latency` | 3 | 1 | `LatMultiplierEW64/32/16 = 1` |
| `vlsu.task_entries` | 1 | 4 | `VlduInsnQueueDepth = VstuInsnQueueDepth = 4` |
| `vlsu.active_blocks` | 1 | 4 | Varias ráfagas AXI en vuelo; valor de la campaña de la 3.4 |
| `memory.max_outstanding_packets` | 1 | 4 | Ídem |
| `mask.task_entries` | 2 | 1 | `MaskuInsnQueueDepth = 1` |
| `range_chaining`, `range_war`, `range_waw`, `range_slides` | desactivados | activados | Chaining y riesgos por palabra de Ara (3.3, 3.5-B y 3.6-A) |
| `range_war_release` | `read` | `result` | Momento de liberación de Ara (3.3-B) |
| `memory_compute_overlap` | desactivado | activado | Memoria y cálculo a la vez (3.5-A) |
| MinorCPU `maxActiveVectorOffloads` | 2 | 8 | `NrVInsn = 8` |
| MinorCPU `vectorMixedWindow` | `False` | `True` | El dispatcher de CVA6 no distingue clases |
| MinorCPU `maxRetiredVectorOffloads` | 0 | 8 | Retirada de CVA6 con Ara; `NrVInsn = 8` |
| Latencia de memoria (`--mem-latency`) | Por defecto de `SimpleMemory` (30 ns) | 0 ns | Escenario `memAra`, calibrado frente a Ara en la [comparación de Pathfinder][pathfinder] |

## Correspondencia de latencias

Una latencia de gem5 es el número de ciclos de la VPU desde la admisión
del bundle hasta su resultado. Se toma igual al número de registros de
pipeline de la unidad de Ara (`Lat*` de `ara_pkg.sv`), con un mínimo de
1. Así, FP32 coincide con el valor anterior (4). No es una calibración
ciclo a ciclo: entre las dos máquinas cambian las colas, los buffers y
el protocolo.

## Desviaciones conservadas

| Parámetro | Valor | Ara | Motivo |
| --- | --- | --- | --- |
| `vrf.arbitration_max_wait` | 64 | 0 (prioridad estricta) | La decisión del 13 de noviembre de 2026 exige que ninguna clase espere indefinidamente |
| `lane.alu.multiply_latency`, `divide_latencies`, `lane.fpu.divide_latency` | Sin cambio | División iterativa de `simd_div` y de fpnew | Sin calibrar; `vmul` ya va a la FPU |
| `vlsu.max_block_bytes` | 64 | Ráfagas AXI de hasta 4 KiB con datos de `32 · NrLanes` bits | El bloque es la unidad de traducción y de paquete de gem5 |
| Interconexión, slides, máscaras y colectivas | Sin cambio | SLDU y MASKU propias | Sin correspondencia directa de parámetros |
| `alus_per_lane`, dispatch de Minor | 1 | 1 | Ya coinciden |

[entrega]: <../hito2/Entrega al hito 3 - Contratos y campaña.md>
[pathfinder]: <../hito2/Pathfinder - comparación con Ara RTL.md>
