# Plan de implementación de la fase 3.8

Plan para cerrar la fase 3.8 y el hito 3: consolidar las fases 3.1--3.7,
integrar AXPY y producir la evidencia de los criterios de cierre. Sigue
la sección «Fase 3.8» del [plan de evolución][plan-38] y los
[criterios de cierre del hito 3][criterios].

**Estado (30 de noviembre de 2026): aprobado e implementado**, sobre
`7434d76f89`, con estas decisiones del usuario:

1. **Analizador:** se modifica en la 3.8.
2. **AXPY:** se porta como en Pathfinder, con el kernel que ejecuta Ara.
3. **Rutas que SE no alcanza:** sólo se acreditan con lo que es habitual
   en SE. Hay drain en un tick (`--drain-at`), pero no manejadores de
   traps.
4. **Valores por defecto:** pasan a ser los de Ara, lo más parecidos
   posible, y los anteriores quedan registrados.

El resultado está en el [cierre del hito 3][cierre-h3], la
[entrega al hito 4][entrega-h4] y los [valores por defecto][valores].
No se han creado micro-kernels nuevos: la campaña usa los benchmarks
existentes y AXPY.

**Relación con los objetivos.**

- **O1 y O2:** AXPY aporta demanda real FP64 sobre FPU, VRF y memoria
  con recursos finitos.
- **O6:** la campaña separa las esperas de Minor, de las dependencias por
  rangos, de los bancos y de la memoria, y deja trazables capacidades y
  evidencia.
- **Siguiente hito:** la entrega al hito 4 fija los contratos que usarán
  MatMul y el primer experimento con clústeres (4.7).

## 1. Punto de partida

| Parte | Estado | Fuente |
| --- | --- | --- |
| VPU, fases 3.1--3.7 | Implementadas y compiladas. Las capacidades nuevas están desactivadas por defecto (`range_*`, `memory_compute_overlap`, capacidades de memoria a 1) | Documentos de cada fase |
| Minor, pendientes de 3.4--3.6 | Implementados y ejecutados, desactivados por defecto (`vectorMixedWindow`, `maxRetiredVectorOffloads`) | [Plan de Minor][plan-minor], sección 7 |
| Regresión con todo activado | Pasa salvo la regla de inicio del analizador de `dependencies`, que no admite chaining desde memoria ni slides | Plan de Minor, sección 7 |
| Fase 3.7 | Implementada; pendiente de que el equipo revise los contratos | [Revisión de las fronteras][revision-37] |
| `vfmacc.vf` | Decode en Minor y FPU sólo en binary32 (3.1-B). `computeFloat` hace `panic` con otro ancho, y `operationTraits` admite `{32}` | `fpu.cc`, `operation_traits.cc` |
| Escalar FP de 64 bits | Minor ya lo captura: con SEW = FLEN = 64 no hay NaN-unboxing | `Execute::buildVectorCommand` |
| Memoria de 64 bits | `vle64.v`/`vse64.v` decodificadas y en la regresión `widths`, con `supported_sews` ampliado | Fase 2.2 |
| AXPY | Sin ficha, sin port y sin binario | [Plan de benchmarks][bench], sección 5 |

## 2. Estado de los criterios de cierre

| Criterio del hito 3 | Situación | Paquete |
| --- | --- | --- |
| AXPY con sus 4 tipos RVV, resultado contrastado y efectos FP | Falta FP64 en la FPU y el port | C2, C3 |
| Semántica del hito 2 y predicación en sus variantes | Pruebas locales en las 3.2-A/B/C; la regresión no incluye casos enmascarados | C1, C4 |
| Chaining por rangos, también con una slide como productora; WAR por rangos; lectura independiente de operandos | Se ejecuta desde un programa desde el plan de Minor; el analizador de `dependencies` aún lo marca como fallo | C1, C4 |
| WAW por rangos, también con memoria y slides, con evidencia funcional y temporal | WAW aritmético ejecutado (3.3-B2); con memoria y slides sin caso dedicado | C4 |
| Varias memorias simultáneas, con capacidades separadas | Implementado de extremo a extremo; falta registrar la ocupación de tareas, bloques y paquetes | C4 |
| Memoria y cálculo juntos, con retirada, faults, flags, interrupciones y drain | Faults y flags comprobados localmente. M4, N9, interrupciones y drain con comandos pendientes, sin ejecutar | C4, C5 |
| Progreso escalar con comandos vectoriales pendientes | `vectorScalarOverlapInsts` > 0; falta la comparación consecutiva frente a intercalada | C4 |
| Contratos de las familias de los hitos 4 y 5 | Preparados en la 3.1-D, la 3.2-D y la 3.6-C; falta revisarlos | C6 |
| Un clúster usa las interfaces de la 3.7 | Tiempos idénticos con 1 y 2 grupos; pendiente de la revisión del equipo | C6 |
| Ningún mecanismo global nuevo por instrucción en los hitos 4 y 5 | Lo comprueba la revisión de C6 | C6 |

## 3. Paquetes

Orden recomendado: C1 → C2 → C3 → C4 → C5 → C6. C2 y C3 pueden
avanzar en paralelo una vez aprobada la ficha de AXPY.

### C1. Regresión del hito 3 y analizador de dependencias

**Objetivo.** Disponer de una regresión que ejercite el hito 3 completo,
no sólo los valores por defecto del hito 2.

**Cambios propuestos:**

- **Analizador de `dependencies`**
  (`benchmarks/dependencies/check_timeline.py`):
  - con `range_chaining`, aplicar a las cadenas desde memoria sólo la
    regla por palabra (3.5-B);
  - con `range_slides`, lo mismo para las cadenas con slide (3.6-A);
  - mantener la regla de inicio cuando la capacidad correspondiente esté
    desactivada.

  Requiere levantar, para este paquete, la decisión de no tocar los
  scripts hasta la campaña: la 3.8 es esa campaña.
- **Modos en `run_hito2.py`**, o un `run_hito3.py` que lo reutilice:
  - `hito2`: valores por defecto;
  - `hito3`: VPU con `range_*`, `memory_compute_overlap` y capacidades
    de memoria a 4, y Minor con la ventana mixta y la retirada temprana.
- **Casos enmascarados:** añadir a la regresión las pruebas locales de las
  3.2-A/B/C que el equipo acepte.

**Comprobación sugerida.** La regresión pasa en ambos modos. En `hito3`,
`dependencies` informa de cadenas solapadas desde memoria y slides sin
lecturas anticipadas.

### C2. `vfmacc.vf` FP64 en la VPU

**Objetivo.** Ejecutar `vfmacc.vf` con SEW = 64, fusionada (un único
redondeo), con `frm` capturado y flags devueltos en la finalización.
Sólo esta forma: no se adelanta el resto de FP64 ni la precisión mixta.

**Referencia normativa.** RVV 1.0, [manual oficial, edición
20240411][manual-rvv]:

- «Vector Single-Width Floating-Point Fused Multiply-Add Instructions»:
  `vd[i] = +(f[rs1] * vs2[i]) + vd[i]`;
- «Vector Floating-Point Exception Flags»: sólo los elementos activos
  activan flags;
- NaN-boxing del escalar con SEW = FLEN: no aplica.

Antes de implementar, registrar en la ficha de la operación (plantilla
del hito 2): codificación, `vm`, `vl`, `vstart`, tail, redondeo, flags y
solapamientos.

**Cambios:**

| Archivo | Cambio |
| --- | --- |
| `common/operation_traits.cc` | `float_multiply_add` admite `{32, 64}` como anchos de offload. El resto de operaciones FP sigue en `{32}` |
| `vpu/lanes/fpu.cc` | Rama de 64 bits en `computeFloat` con `f64_mulAdd(b, a, c)`, NaN canónica de 64 bits (`0x7ff8000000000000`) y flags de softfloat. Estadística `multiplyAdd64Elements` |
| `configuration.py` / `VectorEngine.py` | Latencia e intervalo propios de FMA FP64 en la FPU, por defecto iguales a los de FP32 hasta calibrarlos con Ara |
| `common/vector_support.cc` | Comprobar que la admisión rechaza FP64 en las demás operaciones FP |
| `src/cpu/minor/decode.cc` | Sin cambios previstos: `vfmacc_vf` ya está decodificada; comprobar que acepta SEW = 64 |

**Decisiones a cerrar en la propuesta:**

- **Latencia de FMA FP64:** un parámetro nuevo, o reutilizar
  `add_multiply_latency`.
- **Ancho de palabra de lane:** confirmar que es de al menos 8 bytes en el
  perfil de AXPY.

**Comprobación sugerida.**

- Micro-kernel o extensión de `macc` con FP64: casos con NaN, infinito,
  subnormales y los cinco modos de redondeo.
- Resultado y `fflags` iguales en offload y native, en todos los modos.

### C3. AXPY: ficha, port y ejecución

**Objetivo.** Cerrar el benchmark del hito 3, con el perfil y las
opciones de compilación del [plan de benchmarks][bench].

**Ficha** (sección 6 del plan de benchmarks, antes del port):

- RiVEC, misma revisión que Pathfinder (`32a14ddfb9`), kernel
  `axpy_vector`;
- Clang 20.1.8 con `-O2 -fno-vectorize -fno-slp-vectorize`, sin libc,
  con `vpu_runtime.h`;
- entradas y tamaños (al menos uno pequeño para la regresión y uno para
  la campaña), ROI y perfil SEW = 64, LMUL, `vl` y `tail`;
- verificación escalar con tolerancia 0, porque es una FMA fusionada
  frente a la referencia escalar con `fma`; confirmar en la ficha.

**Port** (`benchmarks/axpy/`, como `pathfinder/`):

- `Makefile` con `make check`, que exige con `check_profile.py`
  exactamente `vsetvli`, `vle64.v`, `vse64.v` y `vfmacc.vf`;
- `run.py` sobre `vpu_bench.py`, offload y native, con
  `supported_sews` ampliado a 64;
- licencias y `README.md` con la procedencia.

**Comprobación sugerida.**

- PASS en offload y native con huellas iguales, en los modos `hito2` y
  `hito3` de C1.
- En `hito3`: chaining `vle64` → `vfmacc` y `vfmacc` → `vse64`
  (`chainedStarts`), memoria y cálculo solapados y `fflags` correctos.

### C4. Campaña de evidencia del hito 3

**Objetivo.** Producir la evidencia funcional y temporal que piden los
criterios y la sección 3.8 del plan de evolución. Es una campaña
propuesta: la lista final la acuerda el equipo antes de crear pruebas.

| Pregunta | Carga sugerida | Métricas |
| --- | --- | --- |
| ¿Usa el consumidor rangos listos? | `chaining`, `dependencies`, AXPY | `chainedStarts`, tiempo hasta el primer resultado (traza `VectorTimeline`) |
| ¿Funciona WAW por rangos con memoria y slides? | Escritores de un mismo `vd` desde carga, slide y aritmética | `rangeWriteStalls`, resultado contrastado |
| ¿Hay varias memorias en vuelo? | `widths`, AXPY con `vlsu.task_entries` 1, 2 y 4 | Tareas, bloques y paquetes en vuelo, `orderWaits` |
| ¿Hay progreso escalar útil? | Secuencia vectorial consecutiva frente a la misma intercalada con aritmética escalar y punteros (plan de evolución, 3.5) | `vectorScalarOverlapInsts`, `vectorRetiredPendingCycles`, ROI |
| ¿Dónde espera cada comando? | Pathfinder, AXPY | Esperas de Minor (`vectorBlocked*`, `vectorScalar*`), por rangos (`range*WaitCycles`), de bancos por peticionario, dentro y entre instrucciones (3.3-C), y de memoria |
| ¿Cuánto cuestan los conflictos de bancos? | Pathfinder, AXPY | Frente a la misma configuración con dos puertos por banco (`read_ports`/`write_ports`) |
| ¿Hay bloqueos de protocolo? | Regresión `hito3` con todas las capacidades a 1 o 2 (colas de operando, tareas, comandos, seguimiento de Minor) y memoria con retries | Terminación sin `panic` ni bloqueo, resultado igual |

**Entregable.** Resultados en `benchmarks/results/` (local) y un resumen
en el documento de cierre (C6). La evidencia temporal se separa de la
funcional, sin pedir equivalencia de ciclos con Ara.

### C5. Rutas sin ejecutar: cancelación, error tardío, interrupciones y drain

**Objetivo.** Decidir con el equipo cómo acreditar las rutas que SE no
alcanza. Opciones, de menor a mayor coste:

1. **Drain:** `m5_checkpoint` dentro de una región con comandos
   retirados y en vuelo. El checkpoint fuerza el drain de Minor y de la
   VPU. Es ejecutable en SE.
2. **Error de acceso tardío (N9 y 3.5-C):** una región de memoria que
   responda con error en la configuración de prueba, por ejemplo un
   `SimpleMemory` adicional o un puerto que marque `isError`.
3. **Cancelación (M4) e interrupciones (N5):** necesitan un manejador de
   traps, es decir, FS o un entorno *bare-metal* con `mtvec`. Se propone
   dejarlas como revisión de código si el coste no compensa, y registrarlo
   así en el cierre.

### C6. Valores por defecto, revisión de contratos y entrega al hito 4

- **Valores por defecto (M6 y VPU).** Hay que elegir con el equipo entre
  dos opciones:
  1. mantener los del hito 2 y añadir un perfil `hito3` con todo activado;
  2. activar por defecto las capacidades del hito 3 y conservar el perfil
     `hito2` como referencia.

  Afecta a `range_*`, `memory_compute_overlap`, `vlsu.task_entries`,
  `vlsu.active_blocks`, `memory.max_outstanding_packets`,
  `vectorMixedWindow`, `maxRetiredVectorOffloads` y `vrf.arbitration`.
- **Revisión de contratos:** comprobar que una familia del hito 4 (FMA y
  reducción FP64 de MatMul, `vlse64.v`) y una del 5 (`vcpop.m`,
  `vrgather`) usan operandos, máscara, disponibilidad, memoria, red,
  colectivos y retirada existentes sin mecanismos globales nuevos. Cerrar
  la revisión de la 3.7.
- **Documentos:**
  - `Cierre del hito 3 - Estado de los criterios.md`, con el veredicto
    por criterio;
  - `Entrega al hito 4 - Contratos y campaña.md`, como la entrega al
    hito 3;
  - estado de las fases 3.1--3.8 en el plan de evolución y en el README
    del hito.

## 4. Fuera de esta fase

- FP64 distinto de `vfmacc.vf`, precisión mixta, otras formas FMA y
  `vfmv.v.f`/`vs2r.v`: hito 4.
- Resultado escalar en Minor (N4): con su primera productora (4.4 o 5).
- Red entre grupos, recursos y VLSU por grupo: experimento de la 4.7.
- Varios puertos de memoria por grupo: sin paquete asignado (3.4).
- Calibración temporal frente a Ara: no se exige equivalencia de ciclos.

## 5. Archivos previstos

| Archivo | Paquete |
| --- | --- |
| `benchmarks/dependencies/check_timeline.py`, `benchmarks/run_hito2.py` (o `run_hito3.py`) | C1 |
| `src/cpu/vector_engine/common/operation_traits.cc`, `vpu/lanes/fpu.cc/.hh`, `configuration.py`, `common/vector_support.cc` | C2 |
| `benchmarks/axpy/` (nuevo) y `benchmarks/README.md` | C3 |
| Configuración de prueba para C5 (`configs/example/riscv_vpu.py` u otra) | C5 |
| `src/cpu/minor/BaseMinorCPU.py`, `configuration.py` (valores por defecto) | C6 |
| `documentacion/` (cierre, entrega, plan de evolución, README) | C6 |

[plan-38]: <../Plan de evolución - Hitos 2 a 5.md#fase-38-consolidación-de-la-arquitectura-y-entrega-al-hito-4>
[criterios]: <../Plan de evolución - Hitos 2 a 5.md#criterios-de-cierre-del-hito-3>
[plan-minor]: <Plan de implementación de Minor - Fases 3.4 a 3.7.md>
[revision-37]: <Fase 3.7 - Revisión de las fronteras de clúster.md>
[bench]: <../Plan de benchmarks.md>
[manual-rvv]: https://riscv.github.io/riscv-unified-db/manual/html/isa/isa_20240411/chapters/v-st-ext.html
[cierre-h3]: <Cierre del hito 3 - Estado de los criterios.md>
[entrega-h4]: <Entrega al hito 4 - Contratos y campaña.md>
[valores]: <Valores por defecto - de hito 2 a Ara.md>
