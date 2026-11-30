# Pendientes de Minor - Fase 3.6

**Estado (30 de noviembre de 2026).** Las tareas de este documento están
implementadas en Minor, desactivadas por defecto, según el [plan de
implementación de Minor][plan-minor]. Su sección 7 recoge las
comprobaciones y lo que queda pendiente.

Tareas de MinorCPU que la fase 3.6 necesita para que el chaining y los
riesgos por rangos con slides se ejecuten desde el programa. Como en la
3.4 y la 3.5, Minor no se modifica en los paquetes de la VPU: su
integración corresponde a otra persona del equipo (decisión del 23 de
noviembre de 2026, confirmada el 25 de noviembre para la 3.6).

Documentos relacionados:

- [Fase 3.6-A](<Fase 3.6-A - Chaining y WAR-WAW con slides.md>).
- [Pendientes de Minor - Fase 3.4](<Pendientes de Minor - Fase 3.4.md>)
  y [Fase 3.5](<Pendientes de Minor - Fase 3.5.md>): M1–M6 y N1–N9
  siguen vigentes. N1 y N2 ya nombran las slides.
- El pendiente «Slides en la ventana de despacho joven» de la
  [3.3-C](<Fase 3.3-C - Política del árbitro del VRF.md>).

## Situación actual

`Execute::advanceVectorDispatch()` (`src/cpu/minor/execute.cc`) sólo
despacha una instrucción joven si ella y la anterior son
`DecodedArithmeticOp` y tienen `execSeqNum` consecutivos. Una slide sólo
sale en cabeza, y nada joven sale mientras no se retira. Por eso, desde el
programa, **una slide nunca coincide con otro comando en la VPU**:

- `range_slides` no cambia los tiempos: ningún comando anterior o
  posterior está activo a la vez que la slide.
- La cadena crítica de Pathfinder (`vslide1down` → `vmin`) sigue
  serializada en Minor aunque la VPU la admita.
- La prioridad del árbitro del VRF (3.3-C) no puede actuar entre slides y
  aritmética.

## Contrato que ya ofrece la VPU (3.6-A)

Con `range_slides` y alguno de `range_chaining`, `range_war` o
`range_waw`, la VPU puede tener una slide activa junto a comandos
aritméticos y de memoria que compartan registros con ella:

| Caso | Comportamiento de la VPU |
| --- | --- |
| Productor → slide (RAW sobre `vs2`) | La slide inicia y lee cada palabra fuente tras el `WriteAck` del productor |
| Slide → consumidor (RAW sobre `vd`) | El consumidor inicia y lee cada palabra tras el `WriteAck` de la slide |
| WAR y WAW con la slide en cualquier papel | El escritor posterior espera, palabra a palabra, la lectura o escritura anterior |
| Barrera de seguridad de fault (3.5-A) | Sin cambios: la slide no escribe el VRF mientras quede memoria anterior sin comprobar |

Una sola slide se ejecuta a la vez en SlideUnit; otra posterior puede
iniciar en el secuenciador y espera su turno (`Retry`).

## Tareas

| # | Tarea | Motivo |
| --- | --- | --- |
| P1 | Admitir en la ventana joven pares aritmética → slide y slide → aritmética, además de los de M1 y N1. Una slide se retira al ser aceptada por la VPU (N2) | Ejecutar chaining con slides desde el programa (cierre de la 3.6 y del hito 3) |
| P2 | Admitir pares slide → slide cuando se decida tener varias slides en vuelo. Hoy la VPU las serializa en SlideUnit | Coherencia con la capacidad de la VPU; no es necesario para Pathfinder |
| P3 | Revisar la condición de `execSeqNum` consecutivos: en Pathfinder, la slide y su consumidor quedan separados por trabajo escalar (punteros y control de bucle). Esto se coordina con el progreso escalar (N6) | Sin ello, P1 no alcanza la cadena `vslide1down` → `vmin` del bucle real |
| P4 | Estadísticas: tiempo con una slide lista sin despacho por la regla de la ventana | O6: separar las esperas de Minor de las de SlideUnit (`rangeReadStalls`, `rangeWriteStalls`) |

## Evidencia que queda pendiente de estas tareas

Se proponen, sin crearlas, para acordarlas con el equipo:

- Pathfinder tiny con y sin `range_slides`: `vmin` empieza antes del
  último `WriteAck` de `vslide1down` (`chainedStarts` del secuenciador) y
  el resultado no cambia.
- Un productor aritmético de `vs2` seguido de la slide: `rangeReadStalls`
  mayor que cero y la slide termina antes que sin rangos.
- WAR y WAW con la slide en cada papel, con resultado contrastado.

[plan-minor]: <Plan de implementación de Minor - Fases 3.4 a 3.7.md>
