# Hito 3: documentos

Alcance y fases en el [plan de evolución][plan]. Decisiones de partida en
la sección 5 de la [entrega al hito 3][entrega].

| Documento | Contenido |
| --- | --- |
| [Fase 3.1-A - Lectura desacoplada de operandos](<Fase 3.1-A - Lectura desacoplada de operandos.md>) | Colas por operando en la lane, como `AluA`/`AluB` en Ara; diseño, archivos y resultados |
| [Fase 3.1-B - Lectura del destino como acumulador](<Fase 3.1-B - Lectura del destino como acumulador.md>) | Tercera cola por operando (vd previo) con `vmacc.vv/.vx` y `vfmacc.vv/.vf` FP32; ejecutado con el micro-kernel `macc` |
| [Fase 3.1-C - Unidad de la multiplicación entera](<Fase 3.1-C - Unidad de la multiplicación entera.md>) | Implementado, compilado y ejecutado; `integer_multiply_unit` (`alu` por defecto, `fpu` como la VMFPU de Ara) para `vmul` y `vmacc`. 13/13 con `alu` y mismos ticks; con `fpu`, resultados correctos y tres comprobaciones de benchmark que aún exigen trabajo en la ALU |
| [Fase 3.1-D - Esquema de contratos](<Fase 3.1-D - Esquema de contratos.md>) | Fuentes tipadas, máscara como operando, retorno escalar, descriptores strided/indexed/segmentados, puntos IME y familias de 4--5; preparación sin activar, compilado |
| [Fase 3.2-A - Unidad de máscaras y aritmética predicada](<Fase 3.2-A - Unidad de máscaras y aritmética predicada.md>) | Implementado, compilado y ejecutado; `MaskUnit` reparte `v0` por la red (`TransferKind::Predicate`) a una cola de predicados finita por lane; aritmética con `vm=0`, `mu/ma` conservando inactivos y sin flags de inactivos. Regresión 13/13 con tiempos idénticos y prueba funcional local en 8 configuraciones. Memoria (3.2-C) y retorno escalar (3.2-D) pendientes |
| [Fase 3.2-B - Slides enmascaradas](<Fase 3.2-B - Slides enmascaradas.md>) | Implementado, compilado y ejecutado; `vslide1up/down.vx` con `vm=0`. MaskUnit entrega los predicados a SlideUnit por un canal directo, reservados en el buffer de ensamblado; el escalar sólo se escribe si su elemento está activo. Regresión 13/13 con tiempos idénticos y prueba local en 8 configuraciones |
| [Fase 3.3-A - Chaining aritmético por palabras](<Fase 3.3-A - Chaining aritmético por palabras.md>) | RAW entre comandos aritméticos resuelto por palabra del VRF (`range_chaining`, desactivado por defecto); regresión del hito 2 en ambos modos, comprobación por palabra y micro-kernel `chaining` |
| [Fase 3.3-A2 - Admisión por clase de unidad](<Fase 3.3-A2 - Admisión por clase de unidad.md>) | Contextos de la lane y orden de envío por clase de unidad (`lane_admission`, `shared` por defecto), como las colas por unidad de Ara; FPU → ALU con m8 pasa de 761 a 15 ciclos hasta el primer resultado |
| [Fase 3.3-B - WAR por rangos](<Fase 3.3-B - WAR por rangos.md>) | WAR entre comandos aritméticos resuelto por palabra (`range_war`, desactivado por defecto), con liberación al leer (límite de RVV) o al escribir el resultado (momento de Ara); comparación con Ara y corrección de la expectativa sobre Pathfinder |
| [Fase 3.3-B2 - WAW por rangos](<Fase 3.3-B2 - WAW por rangos.md>) | Implementado, compilado y ejecutado; `range_waw`, desactivado por defecto. Regresión 13/13 en dos modos, `macc` y Pathfinder tiny; límites de cobertura y registro de pendientes de Minor. Memoria en 3.5 y slides en 3.6. |
| [Fase 3.3-C - Política del árbitro del VRF](<Fase 3.3-C - Política del árbitro del VRF.md>) | Implementado y compilado, sin ejecutar hasta la campaña de cierre; `vrf.arbitration` (`round_robin` por defecto, `priority` como Ara con ascenso tras `arbitration_max_wait` = 64 ciclos). Métricas de pérdidas por grupo, dentro y entre instrucciones. Pendiente de Minor: las slides no entran en la ventana joven, así que hoy no hay contienda entre niveles |
| [Requisitos de T1-T3 para las fronteras del hito 3](<Requisitos de T1-T3 para las fronteras del hito 3.md>) | Entrada para las propuestas de 3.1, 3.2, 3.3, 3.6, 3.7, 4.2 y 4.7: revisión del RTL de AraXL, piezas de Ara/AraXL fuera del modelo, cambios por plantilla y requisitos que no deben cerrarse |

[plan]: <../Plan de evolución - Hitos 2 a 5.md#hito-3-solapamiento-escalar-vectorial-chaining-y-memoria-concurrente>
[entrega]: <../hito2/Entrega al hito 3 - Contratos y campaña.md>
