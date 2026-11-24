# Fase 3.5-B: chaining y WAR/WAW con memoria

Segundo paquete de la fase 3.5 del [plan de evolución][plan-35], dentro de
la propuesta aprobada el 24 de noviembre de 2026 (véase la
[3.5-A](<Fase 3.5-A - Memoria y cálculo a la vez.md>)). Minor no se
modifica; sus tareas están en
[Pendientes de Minor - Fase 3.5](<Pendientes de Minor - Fase 3.5.md>).

Estado: implementado y compilado en la VPU. La regresión y las pruebas
locales pasan, pero **el chaining entre memoria y cálculo no se ha
ejecutado**: Minor todavía no entrega memoria y aritmética a la vez
(tareas N1 y N2). La fase 3.5 no está cerrada.

## Objetivo y alcance

Resolver por palabras del VRF las dependencias de registros en las que
interviene la memoria, igual que entre comandos aritméticos (3.3-A, B y
B2):

| Riesgo | Ejemplo | Qué espera |
| --- | --- | --- |
| RAW desde una carga | `vle32 v1` → `vadd v2, v1, v3` | La lane lee cada palabra de `v1` en cuanto la carga confirma su escritura |
| RAW hacia un store | `vadd v1, …` → `vse32 v1` | La VLSU lee cada palabra de `v1` en cuanto la suma confirma su escritura |
| WAR con una carga | `vse32 v1` o `vadd …, v1` → `vle32 v1` | La carga escribe cada palabra cuando el lector anterior ya la ha leído |
| WAW con una carga | `vadd v1` o `vle32 v1` → `vle32 v1` | La carga escribe cada palabra tras el `WriteAck` del escritor anterior |

Las mismas reglas valen entre dos comandos de memoria (carga → store,
carga → carga). Atiende O2 y O6.

Sin parámetros nuevos: la memoria se registra cuando está activo alguno
de `range_chaining`, `range_war` o `range_waw` (desactivados por
defecto), y cada uno relaja su riesgo también con la memoria. Para que la
memoria y la aritmética estén activas a la vez hace falta además
`memory_compute_overlap` (3.5-A).

## Diseño

### Secuenciador

- Los comandos de memoria son encadenables: se registran en la
  disponibilidad al iniciar, y su reserva del scoreboard admite RAW, WAR
  y WAW por rangos con las opciones activas.
- La tarea llega a la VLSU con `MemoryTask::checkAvailability`, y la de
  máscara a MaskUnit con su `checkAvailability`, que ya existía.
- Al cerrar, un comando con fault o cancelado se da de baja **descartando**
  lo que tenga pendiente.

### Disponibilidad por palabras

La VLSU no cumple dos suposiciones de los comandos aritméticos:

- **Varios bloques por palabra.** Un bloque empieza en un elemento, quizá
  a mitad de palabra, así que una palabra puede repartirse entre dos
  bloques.
- **Elementos nunca tocados.** En una operación enmascarada, los bloques
  sin activos y los inactivos iniciales recortados no acceden al VRF.

Por eso los accesos de la memoria se siguen **por bytes**:

| Paso | Carga | Store |
| --- | --- | --- |
| Alta, al iniciar | Escribirá los bytes `[vstart, vl)` de `vd` (`expectWrite`) | Leerá los de `vs3` (`expectMemoryRead`, tabla nueva) |
| Publicación del LRF | Cierra los bytes del rango del acceso en la palabra, también los inactivos que su byte enable no escribe | Cierra los bytes leídos |
| Elementos que no tocará | `releaseMemory` al planificar el bloque | Igual |
| Fault o cancelación | Baja con descarte | Igual |
| Máscara | Lecturas de `v0` de MaskUnit (`expectMaskRead`) | Igual |

Se declaran todos los bytes al iniciar porque aún no se conoce la máscara.
Declararlos más tarde dejaría pasar a un comando posterior que consultara
antes.

**El descarte es seguro.** Los únicos comandos que podrían esperar lo
pendiente de una memoria con fault son posteriores. Con la barrera de la
3.5-A, esos posteriores son memoria y se cancelan sin tocar el VRF
(3.4-B).

Un store anterior libera cada byte para un escritor posterior en cuanto
lo lee, como la máscara. La política `result` de WAR no lo considera.

### VLSU

- Prepara las peticiones del bloque como antes, pero **ofrece cada acceso
  al LRF sólo cuando su palabra lo permite**:
  - store: `readable`, es decir, chaining hacia stores;
  - carga: `writable`, es decir, WAR y WAW.
- Un acceso retenido no detiene a los demás del bloque y se reevalúa cada
  ciclo, como el writeback retenido de las lanes.
- Al planificar libera los elementos que ningún bloque cubrirá.
- Si un fault cancela un bloque de store que aún reúne datos, sus lecturas
  retenidas ya no se ofrecen; el bloque sólo espera las concedidas.

### Consumidores

Las lanes y MaskUnit no cambian: ya consultan `readable` y `writable` y
ahora ven también los rangos de la memoria. Una carga publica cada
palabra cuando el LRF confirma su escritura, y desde ese momento un
consumidor la puede leer: es el chaining desde cargas.

## Interfaces

| Cambio | Archivo |
| --- | --- |
| `expectMemoryRead`, `releaseMemory`, `close(…, discard)`, publicación por bytes de la VLSU y registro de memoria en `openCommandRanges` | `vpu/register_file/word_availability.{hh,cc}` |
| `MemoryTask::checkAvailability` | `common/backend_task.hh` |
| Memoria encadenable y baja con descarte | `frontend/ara_sequencer.{hh,cc}` |
| Ofertas por disponibilidad, liberación y referencia a las slices | `vpu/vlsu/ara_vlsu.{hh,cc}`, `vector_engine.cc` |

Estadística nueva en `vlsu`:

- `rangeWaitCycles`: evaluaciones con algún acceso al VRF retenido por la
  disponibilidad.

Las de inicio del secuenciador (`chainedStarts`, `rangeWarStarts` y
`rangeWawStarts`) cuentan ahora también la memoria.

## Fuera de este paquete

- **3.5-C:** sustituir el `panic` del error de acceso tardío.
- **Slides:** siguen resolviéndose por comando completo hasta la 3.6.
- **Bypass** directo de la VLSU a las lanes: el consumidor sigue leyendo
  del VRF tras la confirmación de escritura.
- **Minor:** sus [pendientes](<Pendientes de Minor - Fase 3.5.md>).

## Comprobación registrada el 24 de noviembre de 2026

`scons build/RISCV/gem5.opt` compila sin errores ni warnings nuevos, y
clang-format no añade avisos en las líneas cambiadas.

**Regresión del hito 2:**

| Configuración | Resultado | Tiempos |
| --- | --- | --- |
| Por defecto | 13/13 PASS | 28 `stats.txt` idénticos a `hito2-f31c-alu-20261120…` |
| Chaining + WAR + WAW | 13/13 PASS | 28 `stats.txt` idénticos a las referencias de la 3.2-C, la 3.4-A y la 3.4-B con esa configuración |
| Lo anterior + `memory_compute_overlap` + 4 tareas, 4 bloques y 4 paquetes | 13/13 PASS | Sin referencia previa en esta combinación |

La igualdad es la esperada: con Minor sin cambios, la memoria nunca está
activa junto a otro comando que comparta registros con ella. En `widths`,
`rangeWaitCycles` de la VLSU es cero.

**Pruebas locales** (scratchpad):

- Prueba de máscaras t1–t15: PASS en las 14 configuraciones de la VPU.
  Las que activan los rangos ya registran la memoria. Así ejercitan la
  publicación por bytes, la liberación de los elementos enmascarados y la
  baja sin nada pendiente, que haría `panic` si faltara algún byte.
- Faults en carga y store, enmascarados y e8 m8, con rangos, solapamiento,
  4 tareas, 4 bloques y 4 paquetes: mismas direcciones que en la 3.4
  (`0x40001004` y `0x40001000`), con baja por descarte.

**Evidencia que falta**, una vez completadas las tareas N1 y N2 de Minor:

- `vle32 v1` seguido de `vadd v2, v1, v3`: la suma empieza antes de que
  termine la carga (`chainedStarts`) y lee cada palabra tras su escritura;
- `vadd v1` seguido de `vse32 v1`: el store reúne cada palabra en cuanto
  se escribe (`rangeWaitCycles` mayor que cero);
- WAR y WAW de una carga sobre un registro que lee o escribe un comando
  aritmético anterior, con el resultado correcto;
- un bucle tipo AXPY con chaining en los dos sentidos, comparado con la
  configuración sin rangos.

[plan-35]: <../Plan de evolución - Hitos 2 a 5.md#fase-35-integrar-memoria-chaining-y-faults-precisos>
