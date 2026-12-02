# Entrega al hito 4: contratos y campaña

Punto de partida del hito 4 al terminar la fase 3.8 (30 de noviembre de
2026). Hace para el hito 4 lo que la [entrega al hito 3][entrega-h3] hizo
para el 3: qué contratos están activos, cuáles sólo representados, con qué
valores por defecto se empieza y qué datos de partida hay. El estado de
los criterios del hito 3 está en su [documento de cierre][cierre].

## 1. Configuración de partida

Desde la 3.8, la configuración por defecto sigue a Ara: 4 lanes, VLEN
4096, 8 bancos por lane, sus colas y todos los mecanismos del hito 3
activados. Minor retira como CVA6 con Ara. Los valores, sus fuentes en el
RTL y las desviaciones están en [Valores por defecto - de hito 2 a
Ara][valores]. `--profile hito2` reproduce los anteriores con los mismos
ticks.

## 2. Contratos para las familias de los hitos 4 y 5

Revisión de la tabla de familias de la [3.1-D][31d] frente a lo
implementado hasta la 3.8. «Activo» significa ejecutado desde un programa;
«representado», que existe en los contratos sin ninguna instrucción que lo
use.

| Familia | Estado al cerrar el 3 | Qué necesita su fase | ¿Mecanismo global nuevo? |
| --- | --- | --- | --- |
| FMA FP64 (`vfmacc.vf`; `.vv` usa la misma ficha) | Activo (3.8) | El resto de FP64 de MatMul (4.3) amplía la ficha y la FPU | No |
| `vfredosum.vs` FP64 (MatMul) | Colectiva y retorno escalar representados (3.6-C, 3.7-C); `Sequential` rechazado | Recorrido por elementos y FU de la lane (4.4) | No: plan colectivo y `UnitCompletion` existentes |
| `vlse64.v` (MatMul) | `StridedAddress` representado | Activar en admisión y VLSU (4.5) | No: mismo orden y faults que unit-stride |
| `vmv.v.i`, `vmv1r.v` (MatMul) | Sin decode; inmediato representado | Decode y payload de movimiento (4.5) | No |
| Widening y narrowing (4) | `widthMode` y EEW/EMUL por operando | Grupos de tamaño distinto en distribuidor y lane | No |
| Comparaciones y lógicas de máscara (4--5) | Formato `Mask` y MaskUnit activa (3.2-A) | Destino de máscara en la lane | No |
| `vcpop.m`, `vfirst.m`, `vmv.x.s` (5) | Contrato completo (3.2-D); Minor N4 sin activar | Productora y escritura de `rd` en Minor (N4) | No |
| `vrgather`, `vcompress` (4--5) | EEW por operando; multicast como contrato (3.6-B) | Permutación por la red | No |
| Indexed y segmentados (4--5) | `IndexedAddress`, `fieldCount` | Reparto de direcciones por elemento | No |

Ninguna familia exige un mecanismo global nuevo de dependencias o de
publicación arquitectónica. Todas usan la disponibilidad por palabras, la
barrera de seguridad de fault, la retirada por clases de Minor y la
finalización única por `CommandKey`. Es una revisión documental: cada
fase lo confirmará con su propuesta.

## 3. Datos de partida

Ciclos de la ROI con la configuración por defecto (perfil de Ara):

| Carga | Ciclos | Con `--profile hito2` |
| --- | --- | --- |
| AXPY, 1024 elementos, datos de RiVEC | 2513 | — |
| AXPY, 4096 elementos, rampa | 9892 | 100737 |
| Pathfinder tiny | 6026 | 48943 |

El peso de cada mecanismo y de la memoria en vuelo está en el
[documento de cierre][cierre], sección «Campaña ejecutada». La memoria en
vuelo es lo que más pesa: con una sola tarea de memoria, AXPY tarda más del
triple.

## 4. Campaña sugerida para el hito 4

> **Actualización (2 de diciembre de 2026).** El contraste con Ara RTL
> propuesto abajo ya se hizo: Pathfinder y AXPY, 2–16 lanes y VLEN
> 2048/4096. Sus resultados motivaron la [revisión del hito 4][h4]. La
> campaña pasa a ser la fase 4.0, con criterio de cierre pareado. `vcompress`
> y los indexed/segmentados de la tabla de la sección 2 ya no son familias
> del 4, salvo los segmentados que elija 4.1.

Se proponen, sin crearlas, para acordarlas con el equipo:

- **Contraste con Ara RTL** de Pathfinder y AXPY con la geometría por
  defecto (4 lanes, VLEN 4096). La comparación del hito 2 usó 2 lanes y
  VLEN 256.
- **MatMul** (cierre del 4), con su perfil de 9 tipos.
- **Pendientes del hito 3:**
  - casos enmascarados en la regresión;
  - WAW con memoria y slides;
  - micro-kernel de progreso escalar intercalado frente a consecutivo.
- **4.7, primer experimento con dos clústeres:** red entre grupos,
  recursos por grupo y latencia del reparto de comandos (puntos de
  sustitución de la [revisión de la 3.7][revision-37]).

## 5. Pendientes heredados

| Pendiente | Origen | Nota |
| --- | --- | --- |
| Revisión de contratos de la 3.7 por el equipo | 3.7 | Reserva del cierre |
| M4, N9 e interrupciones con comandos en vuelo, sin ejecutar | Plan de Minor | Requieren manejador de traps o una memoria que responda con error |
| N4, resultado escalar en Minor | 3.2-D | Con la primera productora |
| Fallo de Minor: `ecall` antes de vaciar el store buffer | Hallazgo de la 3.8 | Corregido (`mustWaitForScalarStores`) |
| Serialización de `VectorEngine` | Hallazgo de la 3.8 | Sólo si se necesitan checkpoints |
| Fase local de las colectivas en las FU de la lane | 3.6-C | Al activar la primera reducción (4.4) |

[entrega-h3]: <../hito2/Entrega al hito 3 - Contratos y campaña.md>
[cierre]: <Cierre del hito 3 - Estado de los criterios.md>
[valores]: <Valores por defecto - de hito 2 a Ara.md>
[31d]: <Fase 3.1-D - Esquema de contratos.md>
[revision-37]: <Fase 3.7 - Revisión de las fronteras de clúster.md>
[h4]: <../hito4/README.md#revisión-del-alcance-2-de-diciembre-de-2026>
