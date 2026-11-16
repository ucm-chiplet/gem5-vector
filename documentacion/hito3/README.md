# Hito 3: documentos

Alcance y fases en el [plan de evolución][plan]. Decisiones de partida en
la sección 5 de la [entrega al hito 3][entrega].

| Documento | Contenido |
| --- | --- |
| [Fase 3.1-A - Lectura desacoplada de operandos](<Fase 3.1-A - Lectura desacoplada de operandos.md>) | Colas por operando en la lane, como `AluA`/`AluB` en Ara; diseño, archivos y resultados |
| [Fase 3.1-B - Lectura del destino como acumulador](<Fase 3.1-B - Lectura del destino como acumulador.md>) | Tercera cola por operando (vd previo) con `vmacc.vv/.vx` y `vfmacc.vv/.vf` FP32; compilado, sin ejecución de las nuevas instrucciones |
| [Fase 3.1-D - Esquema de contratos](<Fase 3.1-D - Esquema de contratos.md>) | Fuentes tipadas, máscara como operando, retorno escalar, descriptores strided/indexed/segmentados, puntos IME y familias de 4--5; preparación sin activar, compilado |
| [Requisitos de T1-T3 para las fronteras del hito 3](<Requisitos de T1-T3 para las fronteras del hito 3.md>) | Entrada para las propuestas de 3.1, 3.2, 3.3, 3.6, 3.7, 4.2 y 4.7: revisión del RTL de AraXL, piezas de Ara/AraXL fuera del modelo, cambios por plantilla y requisitos que no deben cerrarse |

[plan]: <../Plan de evolución - Hitos 2 a 5.md#hito-3-solapamiento-escalar-vectorial-chaining-y-memoria-concurrente>
[entrega]: <../hito2/Entrega al hito 3 - Contratos y campaña.md>
