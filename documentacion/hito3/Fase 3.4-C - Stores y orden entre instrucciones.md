# Fase 3.4-C: stores y orden entre instrucciones de memoria

Tercer paquete de la fase 3.4 del [plan de evolución][plan-34], dentro de
la propuesta aprobada el 23 de noviembre de 2026 (véase la
[3.4-A](<Fase 3.4-A - Varios bloques y paquetes en vuelo.md>)). Sigue a la
[3.4-B](<Fase 3.4-B - Varias cargas en vuelo.md>). Minor no se modifica;
sus tareas están en
[Pendientes de Minor - Fase 3.4](<Pendientes de Minor - Fase 3.4.md>).

Estado: implementado y compilado en la VPU. La regresión y las pruebas
locales pasan, pero **la convivencia de instrucciones no se ha ejecutado**:
Minor todavía envía un único comando de memoria cada vez (tareas M1–M4).
La fase 3.4 no está cerrada.

## Objetivo y alcance

Permitir que cargas y stores estén en vuelo a la vez en la VPU, con una
política explícita para cada combinación:

| Anterior → posterior | Política |
| --- | --- |
| load → load | Sin orden: pueden adelantarse (3.4-B) |
| load → store | El store no se envía mientras una carga anterior pendiente comparta bytes físicos con él |
| store → load | La carga no se envía mientras un store anterior pendiente comparta bytes físicos con ella |
| store → store | El posterior no se envía mientras el anterior pendiente comparta bytes físicos con él |

Atiende O2 (orden de memoria con recursos finitos) y O6 (esperas por
orden, separadas del resto).

Referencia normativa: RVV 1.0, edición 20240411, sección «Vector Memory
Consistency Model» del [manual][manual-rvv]: «Vector memory instructions
appear to execute in program order on the local hart». Entre harts se
sigue RVWMO. El modelo es más estricto, porque nunca reordena accesos
solapados, y no especula con direcciones: si no puede probar la
independencia, espera.

No hay parámetros nuevos: se usan `vlsu.task_entries`, `vlsu.active_blocks`
y `memory.max_outstanding_packets`, a 1 por defecto. Con esos valores sólo
hay un bloque en vuelo y la comparación nunca retiene nada.

## Diseño

### Secuenciador

La barrera de memoria separa sólo memoria de no memoria: cualquier
combinación de cargas y stores puede estar activa a la vez, con el límite
de `task_entries` de la VLSU. La memoria sigue sin convivir con aritmética
ni slides hasta la 3.5.

Las dependencias de registros siguen resueltas por el scoreboard de forma
conservadora, como en la 3.4-B. Por ejemplo, `vle32 v1` seguido de
`vse32 v1` no empieza el store hasta que termina la carga.

### VLSU: datos disponibles

- Acepta tareas de carga y de store juntas, en orden de programa, y
  planifica sus bloques en ese orden (addrgen de la 3.4-B).
- Un bloque de store reúne sus bytes del VRF en cuanto se planifica y se
  entrega al backend con ellos. A partir de ahí sólo le falta el permiso
  para escribir.
- La VLSU no compara direcciones: las virtuales no prueban la
  independencia.

### Backend: permiso para escribir

Un fragmento traducido sólo se envía a memoria si se cumplen dos
condiciones:

1. **Sin fault de traducción anterior.** Lo garantiza la traducción en
   orden de la 3.4-A.
2. **Sin solape pendiente.** Ningún fragmento de una transacción anterior
   todavía sin respuesta comparte bytes físicos con él cuando uno de los dos
   es un store. Sin respuesta quiere decir listo, rechazado por el puerto o
   en vuelo.

Detalles de la comparación:

- **Direcciones físicas.** Dos direcciones virtuales distintas pueden
  referirse a los mismos bytes. Como la traducción va en orden, cuando un
  fragmento joven está traducido todos los anteriores ya lo están.
- **Rango completo del fragmento.** No se mira el byte enable de la
  predicación. Es conservador: nunca adelanta un acceso.
- **Sin bloqueo en cabeza.** Un fragmento retenido no detiene a los
  posteriores que no se solapan con nada anterior pendiente. Éstos también
  lo comparan a él, así que no lo adelantan si comparten bytes. Es el
  equivalente a las colas separadas de loads y stores de Ara (VLDU, VSTU).
- **Desbloqueo.** La respuesta del acceso anterior despierta el backend,
  que reevalúa el envío. No se sondea cada ciclo.

### Faults

No cambia nada respecto a la 3.4-B:

- un store posterior a un fault de traducción no se ha traducido, así que
  se cancela sin efectos;
- un error de acceso tardío con un bloque posterior ya enviado sigue
  siendo el `panic` explícito que debe sustituir la 3.5.

## Interfaces

| Cambio | Archivo |
| --- | --- |
| Barrera sólo memoria/no memoria; se elimina `isStore` | `frontend/ara_sequencer.{hh,cc}` |
| Se elimina la restricción «sólo cargas» de `acceptTask` | `vpu/vlsu/ara_vlsu.{hh,cc}` |
| `overlapsOlder`, `sendable`, `recordOrderWaits` y el permiso en `nextToSend` | `vpu/vlsu/vector_memory_backend.{hh,cc}` |
| Descripción de `task_entries` | `common/vpu_parameters.hh`, `configuration.py` |

Estadísticas nuevas del backend (`memory`):

- `orderWaits`: fragmentos traducidos retenidos por un acceso anterior
  solapado.
- `orderWaitTicks`: ticks de esa espera, desde la primera evaluación que
  los retuvo hasta su envío.

## Fuera de este paquete

- **3.5:** memoria con aritmética, chaining desde cargas y hacia stores,
  retención y sustitución del `panic` de error de acceso impreciso.
- **Varios puertos** y el resto de T1–T3: aplazados.
- **Tareas de Minor M1–M5:** sin ellas, lo nuevo de este paquete no se
  ejecuta desde un programa.
- **Al final de la fase 3:** los nuevos valores por defecto.

## Comprobación registrada el 23 de noviembre de 2026

`scons build/RISCV/gem5.opt` compila sin errores ni warnings nuevos, y
clang-format no añade avisos en las líneas cambiadas.

**Regresión del hito 2:**

| Configuración | Resultado | Tiempos |
| --- | --- | --- |
| Por defecto | 13/13 PASS | 28 `stats.txt` idénticos a `hito2-f31c-alu-20261120…` |
| 4 tareas, 4 bloques, 4 paquetes | 13/13 PASS | 28 `stats.txt` idénticos a los de la 3.4-B en la misma configuración |

La igualdad es la esperada:

- sin varias instrucciones de memoria a la vez no hay solapes entre
  transacciones, porque los bloques de una misma instrucción son
  disjuntos;
- con Minor sin cambios no llegan dos instrucciones de memoria a la vez.

**Pruebas locales** (scratchpad):

- Prueba de máscaras t1–t15: PASS en las 12 configuraciones de la VPU,
  incluidas `task_entries=4` y la de reintentos del puerto.
- Faults en carga y store, enmascarados y e8 m8, con 4 tareas, 4 bloques y
  4 paquetes: mismas direcciones que en la 3.4-A y la 3.4-B.

**Evidencia que falta**, una vez completadas las tareas M1–M4 de Minor:

- un store y una carga posterior sobre los mismos bytes: la carga lee el
  valor del store y `orderWaits` es mayor que cero;
- una carga y un store posterior sobre los mismos bytes: la carga lee el
  valor anterior;
- dos stores a los mismos bytes: queda el valor del segundo;
- accesos que no se solapan, en las mismas combinaciones: se solapan en el
  tiempo y no hay esperas por orden.

[plan-34]: <../Plan de evolución - Hitos 2 a 5.md#fase-34-varias-instrucciones-de-memoria-en-vuelo>
[manual-rvv]: https://riscv.github.io/riscv-unified-db/manual/html/isa/isa_20240411/chapters/v-st-ext.html
