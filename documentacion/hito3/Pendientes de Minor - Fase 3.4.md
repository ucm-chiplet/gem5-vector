# Pendientes de Minor - Fase 3.4

**Estado (30 de noviembre de 2026).** Las tareas de este documento están
implementadas en Minor, desactivadas por defecto, según el [plan de
implementación de Minor][plan-minor]. Su sección 7 recoge las
comprobaciones y lo que queda pendiente. M6 sigue abierta.

Tareas de MinorCPU que la fase 3.4 necesita para que varias instrucciones
de memoria vectorial estén en vuelo desde el programa. Por decisión del 23
de noviembre de 2026, Minor no se modifica en los paquetes de la VPU: su
integración corresponde a otra persona del equipo. Este documento recoge
qué falta, por qué y qué contrato ofrece ya la VPU.

Documentos relacionados:

- [Fase 3.4-A](<Fase 3.4-A - Varios bloques y paquetes en vuelo.md>),
  [Fase 3.4-B](<Fase 3.4-B - Varias cargas en vuelo.md>) y
  [Fase 3.4-C](<Fase 3.4-C - Stores y orden entre instrucciones.md>).
- La sección 3.4 del [plan de evolución][plan-34].
- Los [pendientes de Minor de WAW por rangos](<Fase 3.3-B2 - WAW por rangos.md>),
  que siguen vigentes.

## Situación actual

- **Ventana joven:** `Execute::advanceVectorDispatch()` sólo despacha una
  instrucción joven si es aritmética y su anterior también. La memoria
  vectorial sólo sale en cabeza de la ventana.
- **Una sola memoria en vuelo:** desde el programa, la VPU recibe un único
  comando de memoria cada vez. 3.4-B y 3.4-C están implementadas en la
  VPU, pero su concurrencia entre instrucciones no se puede ejecutar de
  extremo a extremo hasta completar estas tareas.
- **Orden escalar–vector:**
  - las cargas y stores escalares ya esperan a los stores vectoriales
    anteriores (`hasPendingVpuStoreBefore`);
  - la memoria vectorial en cabeza espera a que se vacíe el store buffer
    escalar;
  - el resto de reglas del modo consistente de CVA6 se cumple porque Minor
    retira en orden y la instrucción vectorial espera a `Completed`.
- **Protección del descarte:** una instrucción ya despachada a la VPU no
  se descarta (`mustComplete`). Una finalización `Cancelled` se retira sin
  efectos (`committed = false`).

## Tareas

| # | Tarea | Motivo | Contrato que ya ofrece la VPU |
| --- | --- | --- | --- |
| M1 | Admitir en la ventana joven pares de memoria vectorial consecutivos (load–load en 3.4-B; load–store, store–load y store–store en 3.4-C), con `execSeqNum` consecutivos como ahora. Los pares memoria–aritmética siguen fuera hasta 3.5. | Varias instrucciones de memoria en vuelo desde el programa (criterio de cierre del hito 3) | La VPU ordena los accesos entre instrucciones: traducción en orden y comparación de rangos físicos cuando interviene un store (3.4-C) |
| M2 | Exigir el store buffer escalar vacío en **cada** despacho de memoria vectorial, no sólo en cabeza | Regla de CVA6: la memoria vectorial espera a los stores escalares pendientes | — |
| M3 | Dejar de despachar en cuanto llegue una finalización con fault de cualquier comando en vuelo, hasta tomar el trap. Tampoco usar una reserva (`GrantToken`) obtenida antes para un comando posterior | Faults precisos: lo despachado después no sabría que debe cancelarse | Al cerrar un fault, la VPU cancela (`CompletionStatus::Cancelled`) los comandos posteriores que ya tiene, activos o en cola (3.4-B) |
| M4 | Retirar como `Cancelled`, sin efectos, las instrucciones jóvenes protegidas del descarte tras un trap. Hoy `commitInst()` escribe `vstart` (y aplica `fflags`) a partir de la finalización **antes** de mirar su estado: con `Cancelled` dejaría `vstart = 0` después del trap de la instrucción que falló. Esas escrituras deben limitarse a `Success` y `MemoryFault`. | Hoy la ruta existe, pero ningún comando llegaba a cancelarse | Cada comando cancelado tiene su finalización terminal única, sin fault, flags ni `vstart` (3.4-B); puede llegar antes o después que la del fault |
| M5 | Estadísticas: tiempo con memoria vectorial lista pero sin despacho por la regla de la ventana o por el store buffer, y comandos cancelados | O6: separar las esperas de Minor de las de la VPU | La VPU expone comandos, bloques y paquetes en vuelo, y las esperas por orden de memoria (`orderWaits`, `orderWaitTicks`) |
| M6 | Al final de la fase 3, revisar con el equipo los valores por defecto de `--minor-vector-window`, `vlsu.active_blocks`, `memory.max_outstanding_packets` y `vlsu.task_entries` | Hoy los valores por defecto conservan los tiempos del hito 2 | — |

## Dependencias con la fase 3.5

La retirada al aceptar, el progreso escalar y la memoria solapada con
aritmética siguen en la 3.5, con los pendientes ya registrados en la
3.3-B2.

El `panic` ante un error de acceso tardío (`isError`) con un bloque
posterior ya en memoria se sustituyó en la
[3.5-C](<Fase 3.5-C - Errores de acceso tardíos.md>): fault preciso
cuando nada posterior tiene efectos y `fatal()` en otro caso. Cómo lo ve
Minor si ya retiró la instrucción es la tarea N9 de los
[pendientes de la 3.5](<Pendientes de Minor - Fase 3.5.md>).

[plan-34]: <../Plan de evolución - Hitos 2 a 5.md#fase-34-varias-instrucciones-de-memoria-en-vuelo>
[plan-minor]: <Plan de implementación de Minor - Fases 3.4 a 3.7.md>
