# Pendientes de Minor - Fase 3.5

**Estado (30 de noviembre de 2026).** Las tareas de este documento están
implementadas en Minor, desactivadas por defecto, según el [plan de
implementación de Minor][plan-minor]. Su sección 7 recoge las
comprobaciones y lo que queda pendiente. N4 espera a la primera
productora escalar.

Tareas de MinorCPU que la fase 3.5 necesita para que memoria y cálculo
vectorial se solapen desde el programa y para retirar como CVA6 con Ara.
Por la decisión del 23 de noviembre de 2026, Minor no se modifica en los
paquetes de la VPU: su integración corresponde a otra persona del equipo.

Documentos relacionados:

- [Fase 3.5-A](<Fase 3.5-A - Memoria y cálculo a la vez.md>).
- [Pendientes de Minor - Fase 3.4](<Pendientes de Minor - Fase 3.4.md>):
  M1–M6 siguen vigentes y son previas a estas.
- La sección 3.5 del [plan de evolución][plan-35], con el apartado
  «Progreso escalar con comandos vectoriales pendientes».
- La decisión de la ventana de Minor en la [entrega al hito 3][entrega],
  sección 5: la aritmética y las slides se retiran cuando la VPU las
  acepta, y la memoria cuando se sabe que ninguna de sus direcciones falla.

## Contrato que ya ofrece la VPU

| Evento | Cuándo llega | Garantía |
| --- | --- | --- |
| `accepted` | Al entrar el comando en la cola de la VPU | Sin cambios |
| `addressesChecked` (3.5-A) | Sólo memoria, una vez, después de `accepted` y antes de todo `completed` con `Success` | Ya no puede terminar con un fault de traducción. Los accesos pueden seguir en vuelo y un error de acceso tardío aún puede dar `MemoryFault` (3.5-C) |
| `completed` | Al terminar | Con `Success`, `MemoryFault` o `Cancelled` (3.4-B) |

Con `memory_compute_overlap`, la VPU no deja que un comando aritmético o
una slide escriba el VRF mientras quede memoria anterior sin comprobar.
Así, Minor puede despachar aritmética detrás de una memoria pendiente sin
que la VPU produzca efectos jóvenes indebidos ante un fault de traducción.

## Tareas

| # | Tarea | Motivo |
| --- | --- | --- |
| N1 | Admitir en la ventana joven pares memoria → aritmética/slide y aritmética/slide → memoria, además de los de M1 | Solapar memoria y cálculo desde el programa (cierre de la 3.5) |
| N2 | Retirar la aritmética y las slides en `accepted`, y la memoria en `addressesChecked`, conservando el seguimiento por `CommandKey` hasta `completed` aunque la instrucción haya dejado la cola de retirada | Retirada de CVA6 con Ara; la ventana deja de retener instrucciones terminadas |
| N3 | Aplicar los flags FP de un `completed` posterior a la retirada, y hacer que las lecturas de `fflags`/`fcsr` esperen a los comandos FP pendientes | En Ara los flags llegan después, de forma asíncrona |
| N4 | Que una instrucción con resultado escalar espere a su `completed` antes de retirarse | Contrato de la [3.2-D](<Fase 3.2-D - Contrato del retorno escalar.md>) |
| N5 | Definir cuándo se toma una interrupción con memoria vectorial despachada y sin comprobar. Una instrucción despachada no se descarta (`mustComplete`) | Interrupciones precisas sin efectos jóvenes indebidos |
| N6 | Dejar progresar el trabajo escalar independiente (aritmética, punteros, control de bucle) con comandos vectoriales pendientes, sin enviar comandos por caminos especulativos. Mantener las reglas escalar–vector de CVA6 (M2) | Apartado «Progreso escalar» del plan |
| N7 | Drain y cambios de configuración (`vsetvli`, CSR vectoriales) con comandos ya retirados y aún en la VPU | El seguimiento pendiente vive más que la instrucción |
| N8 | Estadísticas: tiempo con capacidad vectorial libre pero sin despacho por la ventana, ocupación del seguimiento y solapamiento escalar/vectorial | O6 |
| N9 | Si llega un `completed` con `MemoryFault` de una instrucción ya retirada en `addressesChecked` (error de acceso tardío), terminar con `fatal()`; si no se había retirado, tomar el trap como hoy | Contrato de la [3.5-C](<Fase 3.5-C - Errores de acceso tardíos.md>) |

## Errores de acceso tardíos

Un error de acceso (`isError`) llega con la respuesta del paquete, después
de `addressesChecked`. Desde la 3.5-C, la VPU lo entrega como fault
preciso cuando ninguna instrucción posterior tiene efectos ni se ha
notificado como segura. En los demás casos termina con `fatal()`, como
Minor con un error escalar (`Execute::handleMemResponse`). La tarea N9
cubre el caso en que Minor ya hubiera retirado la instrucción que falla.

[plan-35]: <../Plan de evolución - Hitos 2 a 5.md#fase-35-integrar-memoria-chaining-y-faults-precisos>
[entrega]: <../hito2/Entrega al hito 3 - Contratos y campaña.md>
[plan-minor]: <Plan de implementación de Minor - Fases 3.4 a 3.7.md>
