# Fase 3.2-C: memoria enmascarada

Tercer paquete de la fase 3.2 del [plan de evolución][plan-32]. Forma parte
de la propuesta aprobada el 23 de noviembre de 2026, que eligió byte
enable por bloque. Reutiliza MaskUnit
([3.2-A](<Fase 3.2-A - Unidad de máscaras y aritmética predicada.md>)) y su
canal directo hacia unidades globales
([3.2-B](<Fase 3.2-B - Slides enmascaradas.md>)).

Estado: implementado, compilado y ejecutado con las comprobaciones de la
última sección. Queda pendiente el contrato del retorno escalar (3.2-D).
La fase 3.2 no está cerrada.

## Objetivo, alcance y referencia normativa

Ejecutar con máscara las cargas y stores unit-stride del perfil admitido
(`vle*.v` y `vse*.v` con EEW = SEW y LMUL enteros o fraccionales), de modo
que los elementos inactivos no accedan a memoria ni generen excepciones.
Atiende O2 y O6: los predicados llegan a la VLSU con un recurso finito, y
los bloques saltados y las esperas quedan medidos.

Referencia: RVV 1.0, [manual oficial, edición 20240411][rvv]. Texto
comprobado el 23 de noviembre de 2026:

| Sección | Texto | Implementación |
| --- | --- | --- |
| *Vector Loads and Stores* | «only access memory or raise exceptions for active elements» | Bloque recortado a sus activos; los bloques sin activos se saltan |
| *Vector Loads and Stores* | «Masked vector loads do not update inactive elements in the destination vector register group, unless masked agnostic is specified» | Las escrituras de carga al VRF sólo habilitan los bytes activos; se conservan también con `ma` |
| *Prestart, Active, Inactive…* | «The inactive elements do not raise exceptions» | Un fault siempre corresponde a un elemento activo |
| *Exception Handling* | «the `vstart` CSR contains the element index on which the trap was taken» | `finalVstart` es el primer elemento activo que falla |
| *Vector Masking* | Destino enmascarado que solapa `v0`: reservado | Se rechaza una carga enmascarada con datos en `v0`; un store no tiene destino vectorial y puede guardar `v0` |

## Diseño

### Entrega de predicados

La tarea de máscara de una carga o un store tiene `consumer = Vlsu`. Su
destino es el grupo de datos y su rango, `dataRange`. MaskUnit envía el
predicado de cada palabra del grupo, en orden, por el canal directo de la
3.2-B, como la VLSU de Ara recibe la máscara de la MASKU.

La VLSU guarda los predicados en una cola de `vlsu.predicate_entries`
palabras (parámetro `memory_predicate_entries`):

- Una palabra se libera cuando `nextElement` la ha dejado atrás.
- El valor 0 resuelve al mínimo que asegura progreso: las palabras que
  puede abarcar un bloque, `ceil(max_block_bytes / palabra) + 1`.
- Un valor menor es un error de configuración.
- La reserva se hace en orden de palabra, comprobado por la identidad
  `TransferKey`.

### Bloques

1. Se planifica el bloque como sin máscara (`planMemoryBlock`). Si faltan
   predicados de sus palabras, se espera (`predicateWaitCycles`).
2. Si no hay ningún elemento activo, se salta el bloque: no hay
   traducción, paquete ni acceso al VRF (`maskedOffBlocks`).
3. Si hay activos, el bloque se recorta del primer al último elemento
   activo. La dirección, el `firstElement` del fault y el paquete empiezan
   así en un elemento activo, sin código específico de faults. Los
   inactivos posteriores se planifican en el bloque siguiente.
4. Dentro del bloque recortado, los inactivos van con byte enable a cero
   en `VectorMemoryRequest`:
   - en un store, el backend fija `Request::setByteEnable` y gem5 escribe
     sólo los bytes habilitados (`Packet::writeData`);
   - en una carga, las escrituras al VRF sólo habilitan los bytes activos.
5. Un store lee del VRF la palabra entera: los bytes inactivos no llegan a
   memoria.

Un bloque de varios elementos no cruza línea ni página, así que su
traducción corresponde a una página con algún elemento activo. Un bloque
de un elemento sólo existe si ese elemento está activo.

Límite del modelo: gem5 no aplica el byte enable en las lecturas, así que
SimpleMemory devuelve también los bytes inactivos situados entre el
primer y el último activo. En SE, sin E/S mapeada, no tiene efecto
arquitectónico. La traducción y los faults sí respetan la regla de RVV.

### Faults

El fault de un bloque recortado se atribuye a su primer elemento activo,
que pasa a ser `finalVstart`. Tras un fault, la VLSU acepta y descarta los
predicados que MaskUnit aún tenga que enviar (`discardedPredicates`), y
sólo entonces termina. Así la tarea de máscara también se cierra, y el
secuenciador entrega una única finalización con el fault.

### Backend

`validateRequest` admite byte enable parcial, con el primer y el último
byte habilitados. Cada fragmento físico recibe su parte con
`setByteEnable`. Para un store, el backend entrega al paquete un buffer
propio ya lleno (`dataDynamic`), porque gem5 no permite escribir con
`getPtr` en una escritura enmascarada.

### Dependencias

La memoria sigue siendo una barrera en el secuenciador y no se registra
en la disponibilidad por palabras. El RAW sobre `v0` lo resuelve el
scoreboard (`checkAvailability = false`).

## Archivos

- **`common/vpu_parameters.hh`, `VectorEngine.py`, `configuration.py`,
  `vector_engine.cc`:** `VlsuParameters::predicateEntries` /
  `memory_predicate_entries` / `VlsuConfiguration.predicate_entries`,
  resolución del 0 y canal directo MaskUnit → VLSU.
- **`common/vector_support.cc`:** admite memoria con `vm=0` y rechaza una
  carga enmascarada sobre `v0`.
- **`common/backend_task.hh`, `common/memory_types.hh`:** consumidor
  `Vlsu` y contrato de `byteEnable`.
- **`frontend/ara_sequencer.{hh,cc}`:** tarea de máscara para la memoria.
- **`vpu/mask/mask_unit.{hh,cc}`:** consumidor `Vlsu` por el canal
  directo.
- **`vpu/vlsu/ara_vlsu.{hh,cc}`:**
  - cola de predicados;
  - espera, salto y recorte de bloques;
  - byte enable en la petición y en las escrituras de carga;
  - descarte de predicados tras un fault;
  - estadísticas `maskedOffBlocks`, `inactiveElements`,
    `predicateWaitCycles`, `predicateRetries` y `discardedPredicates`.
- **`vpu/vlsu/vector_memory_backend.cc`:** byte enable parcial por
  fragmento y buffer propio para los stores.

Minor no cambia.

## Fuera de este paquete

- **3.2-D:** contrato del retorno escalar.
- Strided, indexed y segmentados enmascarados (hitos 4–5).
- Varias instrucciones de memoria en vuelo (3.4) y su integración con la
  máscara.
- Fault-only-first.

## Comprobación registrada el 23 de noviembre de 2026

`scons build/RISCV/gem5.opt` compila sin errores ni warnings nuevos, y
clang-format no añade avisos en las líneas cambiadas.

**Regresión del hito 2:** 13/13 PASS sin rangos y con chaining+WAR+WAW.
Los `simTicks` de los 28 `stats.txt` coinciden con las ejecuciones de
referencia de la 3.2-A.

**Prueba funcional local** (scratchpad de la sesión, no añadida al
repositorio). A los casos t1–t11 se añaden:

| Caso | Contenido |
| --- | --- |
| t12 | `vle32.v` enmascarada: los inactivos conservan `vd` |
| t13 | `vse32.v` enmascarado: la memoria inactiva no cambia |
| t14 | e8 m8, `vl=200`: carga y store enmascarados con 64 elementos inactivos seguidos, que dan bloques saltados; el tail no cambia |
| t15 | Cuatro elementos inactivos en una página sin mapear, en carga y store: sin fault |

PASS en las ocho configuraciones de offload de la 3.2-A, incluida la de
recursos mínimos.

Contraste con la referencia RVV nativa de gem5:

- Coincide en t12–t14.
- En t15 la referencia sí genera un fault en un elemento inactivo, lo que
  contradice la regla citada. No se usa como referencia en ese caso.

**Faults** (programa aparte, carga y store, e32, `vl=8`): elementos
activos 0, 2, 5, 6 y 7; los elementos 4–7 están en una página sin mapear.
El offload termina con el fault de página en `0x40001004`, y Minor traza
`element=5 vstart=5`: el elemento 4, inactivo y también sin mapear, no
falla. (La primera línea de traza, en `element=0`, es el primer acceso a
la página recién mapeada, que SE resuelve y reintenta.)

**Estadísticas:** aparecen `maskedOffBlocks`, `inactiveElements` y
`predicateWaitCycles`. La rama de descarte tras fault no se ejecutó en
estas pruebas: los predicados ya habían llegado antes del fault.

Estas pruebas acreditan corrección funcional y que los recursos actúan;
no son una evaluación temporal.

[plan-32]: <../Plan de evolución - Hitos 2 a 5.md#fase-32-predicación-y-escrituras-parciales>
[rvv]: https://riscv.github.io/riscv-unified-db/manual/html/isa/isa_20240411/chapters/v-st-ext.html
