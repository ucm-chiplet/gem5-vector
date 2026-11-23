# Fase 3.3-A2: admisión por clase de unidad en la lane

Complemento de la [fase 3.3-A][f33a] dentro de la fase 3.3 del
[plan de evolución][plan-33], aprobado el 16 de noviembre de 2026. Corrige
el límite que la 3.3-A encontró en el chaining con grupos largos.

El mecanismo está implementado, compilado y ejecutado (véase la
comprobación). **Está desactivado por defecto** (`lane_admission =
shared`): así lo decidió el usuario el 16 de noviembre de 2026, hasta el
cierre de la fase 3.3, para que los tiempos del hito 2 sigan siendo la
referencia exacta.

## Problema

Con el chaining de la 3.3-A, una cadena FPU → ALU con la geometría de Ara
(VLEN 4096, 4 lanes) y m8 apenas ganaba (−1,7 %). El consumidor empezaba
un ciclo después del productor, pero su primer resultado llegaba a los
761 ciclos, sin ninguna espera por palabra (`rangeWaitCycles` = 0) y con
881 reintentos de admisión en la lane 0.

La causa no estaba en el chaining, sino en la admisión:

1. El distribuidor enviaba a cada lane en orden estricto de tarea: sólo
   el siguiente fragmento de la tarea más antigua con fragmentos para esa
   lane.
2. Los `lane_task_entries` contextos (4) los compartían todas las
   unidades, y cada fragmento es una palabra. Un productor de 128
   palabras por lane los ocupaba hasta casi terminar.

Ara y AraXL no tienen ese límite: la lane recibe instrucciones enteras en
colas de 4 instrucciones por unidad, y cada cola de operandos tiene su
requester (véase *Comparación con Ara y AraXL* en la [3.3-A][f33a]).

## Diseño

Parámetro `lane_admission` (`--vpu-lane-admission`):

| Valor | Comportamiento |
| --- | --- |
| `shared` (por defecto) | Como en el hito 2 |
| `per_class` | Contextos y orden de envío separados por clase de unidad (ALU y FPU) |

Con `per_class`:

- **Lane.** Cada clase tiene su conjunto de contextos:
  `lane.alu.task_entries` y `lane.fpu.task_entries` (0 hereda
  `lane_task_entries`). Las posiciones de la ALU van primero y las de la
  FPU después; cada contexto conserva su puerto de writeback `Dst<i>`.
  `acceptTask` sólo rechaza un fragmento si está llena su clase, y lo
  cuenta en `admissionRetries` de la clase. Los flujos de operandos, la
  emisión y la consulta de disponibilidad no cambian: ya recorrían sólo
  su clase en orden de admisión.
- **Distribuidor.** El orden por tarea se respeta dentro de cada clase, y
  hay un intento por lane y clase en cada ciclo. Una tarea FPU no espera
  a que se envíen los fragmentos de una ALU anterior, como en las colas
  de instrucciones por unidad de Ara.

### Por qué no puede bloquearse

Las dependencias sólo apuntan a comandos más antiguos (RAW de la 3.3-A; WAR
de la 3.3-B). En cada clase se admite, se lee, se ejecuta y se escribe en
orden de edad, con contextos, colas y resultados propios. El comando más
antiguo sin terminar no depende de nadie y está en cabeza de su clase, así
que siempre avanza; por inducción avanzan todos. Un consumidor de una
clase admitido antes que parte de su productor de la otra espera en la
cabeza de su flujo sin retener recursos de esa otra clase. Los bancos y
puertos del VRF, compartidos, los arbitra el round-robin, que no deja a
ninguna entrada sin servicio.

### Diferencia con Ara que se mantiene

La lane sigue admitiendo **fragmentos de una palabra**, no instrucciones.
Un contexto hace a la vez de entrada de la cola de instrucciones y de
estado del elemento en curso. Pasar a una lane por instrucciones, con
requesters que recorren palabras, sería lo más fiel, pero rehace el
distribuidor, la lane y `LaneFragmentKey`; queda como dirección a largo
plazo si las medidas lo justifican.

## Archivos

| Archivo | Cambio |
| --- | --- |
| `common/vpu_parameters.hh` | `LaneAdmission`, contextos por clase y `contextCount()` |
| `vpu/lanes/ara_lane.{hh,cc}` | Rango de contextos por clase, `admissionRetries`, documentación del progreso |
| `frontend/task_distributor.{hh,cc}` | Clase de cada tarea y envío por lane y clase |
| `vector_engine.cc` | Resolución y validación de los parámetros |
| `VectorEngine.py`, `configuration.py`, `configs/example/riscv_vpu.py` | `lane_admission`, `alu_task_entries`, `fpu_task_entries` y `--vpu-lane-admission` |
| `benchmarks/chaining/sweep.py`, `benchmarks/concurrency/run.py` | Ejes `perclass`, `perclass2` (2 + 2 contextos) y `ara-perclass` |

## Comprobación

El 16 de noviembre de 2026, sobre `7ef119a34c` con la 3.3-A y este
paquete:

- `scons build/RISCV/gem5.opt` compila sin errores ni warnings nuevos.
- `run_hito2.py -j 8`, 13 de 13 PASS en los tres modos:
  - `shared` (por defecto): los `simTicks` de los 28 volcados coinciden
    con la ejecución anterior a este paquete.
  - `per_class`: activo en las 14 ejecuciones offload, ningún tiempo
    cambia. Con la geometría por defecto (VLEN 256, m1) los contextos no
    se llenan: 0 reintentos de admisión.
  - `per_class` con chaining: sólo cambia `dependencies` (8.905.000 ticks
    frente a 8.898.000 con `shared` y chaining), con la regla por palabra
    cumplida.
- Kernel de Ara (Pathfinder 7×512, geometría de Ara): 512/512 con
  `per_class` y con `per_class` más chaining; 12.835 y 12.795 ciclos,
  igual que con `shared`. Pathfinder es casi todo ALU, slides y memoria.
- `concurrency --variant mixed`: `window4-perclass` −1,6 % frente a −1,3 %
  de `window4` con `shared`.

### Micro-kernel `chaining`

Tramo productor + consumidor con chaining frente a sin él, 1024
elementos. `perclass` usa 4 + 4 contextos y `perclass2`, 2 + 2 (el mismo
total que `base`):

| Variante | LMUL | `base` | `perclass` | `perclass2` | `ara` | `ara-perclass` |
| --- | --- | --- | --- | --- | --- | --- |
| FPU → ALU | 1 | −29,7 % | −27,0 % | −27,0 % | −12,3 % | −31,9 % |
| FPU → ALU | 4 | −20,2 % | −33,0 % | −38,8 % | −3,4 % | −32,9 % |
| FPU → ALU | 8 | −11,2 % | −34,7 % | −41,9 % | −1,7 % | −33,1 % |
| ALU → ALU | 8 | −4,5 % | −4,5 % | −3,2 % | −1,0 % | −1,0 % |
| FPU → FPU | 8 | −4,7 % | −4,7 % | −4,7 % | −0,6 % | −0,6 % |

- **Caso que motivó el cambio** (FPU → ALU, m8, geometría de Ara): el
  primer resultado del consumidor baja de 761 a 15 ciclos, y el kernel
  de 14.728.000 a 14.360.000 ticks (−2,5 %). El tramo baja un 33 %; no
  llega al control sin dependencia (395.000 ticks frente a 783.000)
  porque el consumidor no puede terminar antes que su productor.
- **Misma unidad** (ALU → ALU, FPU → FPU): no cambia. Coincide con Ara,
  donde dos instrucciones de la misma unidad se procesan en orden en ella.
- **Mismo total de contextos** (`perclass2`): las cadenas FPU → ALU ganan
  aún más, pero las de una sola clase pierden, porque cada clase dispone
  sólo de 2 (ALU → ALU m4 sin chaining: 101.000 ticks frente a 86.000).
  Repartir contextos por clase tiene coste cuando una clase trabaja sola.

Todas las ejecuciones de los barridos pasan, con la regla por palabra
cumplida. Las tablas completas están en los `chaining.md` de
`benchmarks/chaining/results/sweep-20261116T1231*`.

## Decisiones del 16 de noviembre de 2026

- `lane_admission = shared` por defecto hasta el cierre de la fase 3.3,
  junto con `range_chaining = false`. Los valores por defecto se
  decidirán al cerrar la 3.3 con todas las medidas.
- WAW: Ara y AraXL lo encadenan con el mismo mecanismo que RAW; aquí
  sigue conservador por la decisión del 13 de noviembre. Se revisará al
  cerrar la 3.3-B (WAR por rangos), con la medida del micro-kernel `macc`
  (dos `vmacc` sobre el mismo `vd`: 160.000 ticks de espera por WAW).

## Fuera de este paquete

- Lane por instrucciones (véase la diferencia con Ara).
- Cambiar los valores por defecto.
- WAR por rangos (3.3-B) y árbitro (3.3-C).

[f33a]: <Fase 3.3-A - Chaining aritmético por palabras.md>
[plan-33]: <../Plan de evolución - Hitos 2 a 5.md#fase-33-disponibilidad-por-rangos-y-chaining-aritmético>
