# Requisitos de T1-T3 para las fronteras del hito 3

## Propósito y estado

Este documento es una entrada para las propuestas de las fases 3.1, 3.2,
3.3, 3.6, 3.7 y 4.7 del [plan de evolución][plan]. Recoge qué decisiones
de esas fases no deberían cerrar el camino a las plantillas T1, T2 y T3 ni
a una red entre clústeres tipo AraXL, y qué piezas de Ara y AraXL faltan
en el modelo.

No es soporte implementado ni plan aprobado. No añade trabajo activo a los
hitos 3--5 ni da por elegida ninguna plantilla. IME y T1/T2/T3 siguen
siendo líneas paralelas y de los hitos 6 y siguientes, según la sección
[Continuidad de investigación][continuidad] del plan. Un requisito de la
sección 6 sólo pasa al plan si se acepta en la propuesta de su fase.

Fuentes:

- [Objetivos a medio y largo plazo][objetivos], sección de plantillas.
- El plan de evolución, hitos 3--5 y continuidad.
- La presentación *CMOS2-VAMPIRE status and next steps*, borrador v10,
  diapositivas 7--15. Es contexto: sus recuentos (4 clústeres × 8 lanes,
  16 FUs por clúster, 4 L1, motor 8×4) son un punto de ejemplo de la DSE
  y sus fechas son objetivos de planificación, no compromisos.
- El RTL de AraXL en la copia local `/home/felix/TFM/AraXL` (commit
  `0d585c8`, sobre `pulp-platform/AraXL` `main` `a7f68c0` con cambios
  sólo de entorno). Revisión de código, sin ejecución.
- El código actual de `src/cpu/vector_engine/` para el estado de partida.

## Estado de partida en el código

A fecha de este documento, `VectorEngine.py` ya expone como parámetros el
número de lanes, `banks_per_lane`, los puertos por banco,
`alus_per_lane`, la FPU y la red (`interconnect_model`, con el modelo
`crossbar` todos-con-todos y capacidades finitas). Hay una única VLSU con
un único camino a la memoria de gem5. No hay clústeres, unidad de
máscaras, multicast, red jerárquica ni nada de IME. La multiplicación y la
división enteras están en la ALU. El mapeo del VRF (`word_striped`) no
depende de EEW.

## Distancia esperada al cerrar el hito 5

Si se cumple el plan, el modelo estará cerca de Ara en organización y
protocolos, no en ciclos. La equivalencia exacta de ciclos con Ara está
fuera del compromiso de los hitos 2--5.

### Frente a Ara

| Aspecto | Modelo tras el hito 5 (plan) | Ara |
| --- | --- | --- |
| Lanes, bancos, puertos y colas por operando | Parametrizables (hito 2, fase 3.1). | Fijos. |
| Chaining | Por rangos, también con slides (3.3, 3.6). | Sí. |
| Memoria | Generador de direcciones en orden, colas de loads y stores separadas, varias instrucciones en vuelo, strided (4) e indexed (5.5). | Equivalente en lo esencial. |
| Retirada | Al aceptar, como CVA6 (decisión del 13 de noviembre de 2026). | Igual. |
| Máscaras, reducciones, slides | Clases de tráfico y trabajos colectivos sobre una red modular; referencia plana con crossbar. | Unidades dedicadas todos-con-todos: MASKU, SLDU y reducción en tres fases. |
| Multiplicación entera | En la ALU. | En la VMFPU, en paralelo a la VALU. |
| Disposición del VRF | Independiente de EEW. | Dependiente de EEW, con operaciones RESHUFFLE insertadas por el dispatcher. |
| Repertorio | Subconjunto que piden los kernels acordados. | RVV casi completo. |
| Temporización | Perfiles calibrados donde haya evidencia. | Referencia RTL. |

### Cómo es AraXL

Jerarquía: `ara_system` → `ara_cluster` → N × `ara_macro`
(`ara` + `ring_router`). Cada `ara` es un Ara2 completo con dispatcher,
sequencer, lanes, VLSU, SLDU y MASKU. AraXL añade las unidades globales
que los unen. La configuración probada es de 4 lanes por clúster y 2, 4,
8 o 16 clústeres.

| Pieza | Comportamiento en el RTL |
| --- | --- |
| Reparto de instrucciones (`req_fork_cut`) | Árbol binario de log2(C) niveles con un registro por nivel. La instrucción avanza cuando la aceptan todos los clústeres; la respuesta a CVA6 sale sólo del clúster 0. |
| Reparto de `vl` y elementos (`ara_dispatcher.sv`) | Cada clúster decodifica la instrucción y calcula su `vl` local. Los elementos se reparten en bloques de NrLanes: los primeros al clúster 0, los siguientes al 1, y así sucesivamente. VLEN total = C × VLEN por clúster. |
| Anillo (`ring_router.sv`) | Bidireccional, paquetes de 64 bits con lane y clúster de origen y destino, spill registers en entrada y salida, árbitros round-robin entre tráfico de paso y propio, y dirección más corta. Latencia adicional opcional (`ADD_RING_LATENCY`). Sin multicast. |
| Slides (`sldu.sv`) | Desplazamiento dentro del clúster y elementos de frontera por el anillo, como mucho 4 palabras de 64 bits por clúster. El RTL indica soporte sólo de distancia 1, aunque calcula distancias generales con un retardo fijo; `FUNCTIONALITIES.md` avisa de que no todos los valores están verificados. |
| Reducciones (`sldu.sv`) | Dentro de la lane, entre lanes con árbol logarítmico y entre clústeres por el anillo, con sincronización global de los clústeres que participan. |
| LSU global (`global_ldst.sv`) | Un único puerto AXI ancho. Unit-stride usa la petición del clúster 0 en ráfagas anchas; strided e indexed recorren los clústeres uno a uno, un elemento por petición, con un máximo de 8 en vuelo. |
| `shuffle_stage` y `align_stage` | Reparto de bytes entre clústeres en log2(C) etapas y alineación centralizada fuera de las VLSU de los clústeres. |
| Máscaras (`masku.sv`) | Una MASKU por clúster, sin conexión al anillo. |

AraXL es por tanto una red de anillo con unidades globales centralizadas.
Sirve de referencia para el experimento de clústeres del hito 4, no para
el fat-tree de T1, y no permite validar multicast.

Sin verificar: no se ha encontrado en el código cómo se combinan
`vcpop.m` y `vfirst.m` entre clústeres, ni se ha comprobado el
comportamiento de slides de distancia distinta de 1 que cruzan clústeres.
No se ejecutan comprobaciones RTL para esto por decisión del 16 de
noviembre de 2026; no se tomen como referencia de calibración.

### Frente a AraXL al cerrar el hito 5

| Aspecto | Al cerrar el hito 5 (plan) |
| --- | --- |
| Fronteras de clúster | Sí: identidad global separada de ubicación, transporte local o remoto, colectivos en dos niveles y métricas por grupo (3.7). |
| Experimento multiclúster | Dos clústeres con enlaces finitos frente a la organización plana (4.7). |
| Red entre clústeres | Sin topología comprometida; véase el requisito de red configurable. |
| LSU global o distribuida | Sólo si la propuesta de 4.7 lo decide; 3.4 deja preparado el reparto por direcciones entre puertos. |
| Escalado a 8--16 clústeres | Sin evidencia comprometida. |

## Piezas de Ara y AraXL fuera del modelo

| Pieza | Valoración |
| --- | --- |
| MASKU como unidad compartida y finita | Incorporar como recurso con capacidad propia, no sólo como tráfico. En Ara reúne operandos de todas las lanes y les reparte bits de máscara. |
| Multiplicación entera en una unidad separada de la ALU | Hacerla configurable. Por defecto sigue en la ALU (decisión del 16 de noviembre de 2026). |
| Disposición del VRF dependiente de EEW y RESHUFFLE | Estudiar para el hito 4: con precisión mixta, Ara paga reshuffles por la SLDU que el modelo no paga. |
| Colas por operando de store, slide y máscara | Revisar su estado; las de máscara acompañan a 3.2. |
| Invalidación de la caché escalar ante stores vectoriales (`axi_inval_filter`) | Revisar la coherencia del backend de memoria con la L1D escalar. |
| Mapeo por bloques de NrLanes por clúster | Incorporar como política de mapeo en 3.7/4.7. |
| Red entre clústeres | Configurable, con el anillo como modelo de referencia calibrable con el Verilator local de AraXL. |
| LSU global centralizada frente a distribuida | Configurable; la serialización de strided/indexed de AraXL contrasta con las LSU por hoja de T1. |
| Árbol de reparto con aceptación de todos los clústeres | Modelar como latencia log2(C) y condición de aceptación global. |
| `shuffle_stage`/`align_stage` | Sólo como latencia y ancho de un punto central. |
| Punto fijo, `vfrec7`/`vfrsqrt7`, power gating, dispatcher en la VPU | Fuera: alcance no acordado o decisión de diseño (Minor decodifica). |

## Cambios después del hito 5

### Comunes a T1, T2 y T3

1. **IME de extremo a extremo.** Especificación del subconjunto (λ,
   geometría de tiles, formatos, acumulación, máscara, `vl`, flags y
   excepciones); decodificación en `src/arch/riscv` y Minor; campos de
   comando matricial en `VectorCommand`; referencia funcional en QEMU.
2. **N clústeres.** Más allá del punto inicial de dos del hito 4.
3. **Varias memorias de primer nivel.** Fabric de petición/respuesta
   entre clústeres y memorias, slices de LSU por clúster u hoja y puerto
   remoto por lane para escribir en el VRF.
4. **Multicast en el transporte** para repartir paneles A/B.
5. **Modelo de energía y área.** Sin él, las palancas CMOS 2.0 se reducen
   a latencias y anchos (enlaces entre niveles, latencia y energía por
   acceso al VRF o L1, bancos, puertos y ancho de lectura).

### T1: lanes colectivas jerárquicas

- Red de hojas y fat-tree dentro del clúster y fat-tree exterior, detrás
  de la interfaz de transporte en lugar del crossbar, con multicast y
  reducción en los nodos.
- Shadows de fuentes y paneles en las hojas: buffers finitos con llenado,
  propiedad y liberación.
- FUs compartidas por tareas RVV y fragmentos IME, con arbitraje y
  política explícitos.
- `vfmmacc` descompuesta en fragmentos por lane, con reducción de
  productos parciales entre lanes. C vuelve al VRF antes de completar, de
  modo que dependencias y retirada no cambian.
- Validar que los árbitros escalan a cientos de bancos poco profundos.

Es la plantilla que más reutiliza: lanes, VRF, colectivos de 3.6 y
fronteras de 3.7.

### T2: SIMD/sistólica reconfigurable

- Celdas aritméticas como recurso propio, con extremos fijos lane--celda
  (una o dos celdas por lane en modo SIMD), en lugar de FUs internas de
  cada lane. Cambia la composición actual de la lane.
- Modo sistólico: array con inyectores A/B, FIFOs de skew y contextos de C
  dentro de las celdas.
- Cambio de modo como evento modelado: drenaje de comandos RVV en vuelo,
  coste de reconfiguración y stalls sincronizados.
- C fuera del VRF durante un panel: propiedad y comportamiento ante fault,
  interrupción o drain.

Es la plantilla que más altera la estructura actual de la lane.

### T3: motor dedicado con C residente

- Un motor matricial como módulo propio, con bancos A/B, staging de skew
  y almacenamiento de C residente.
- Puente finito entre VRF y motor (extremos, colas de petición/respuesta,
  gather/scatter) como cliente más de la interfaz de transporte.
- Directorio de propiedad que indica si la copia vigente de C está en el
  VRF o en el motor. Como en IME C es estado arquitectónico del VRF, un
  acceso RVV a esos registros debe forzar materialización o invalidación,
  y scoreboard, disponibilidad por rangos, faults, drain y cambio de
  contexto deben conocer ese estado.
- Concurrencia real entre RVV y el motor, con dependencias que cruzan el
  puente.

## Requisitos sobre las fases en curso

No piden implementar nada de las plantillas. Piden que la propuesta de la
fase no cierre la posibilidad y que lo justifique en su revisión.

| Fase | Requisito | Lo motiva | Evidencia de revisión en la propuesta |
| --- | --- | --- | --- |
| 3.1 | Una FU puede recibir trabajo de más de una clase de tarea sin cambiar su protocolo de operandos y resultados. | FUs compartidas RVV/IME de T1. | Descripción de cómo se añadiría una segunda clase de tarea a una FU existente. |
| 3.1 | La unidad que ejecuta la multiplicación entera es configurable; por defecto sigue en la ALU. | VMFPU de Ara. | Parámetro y recorrido de un `vmul` en ambas configuraciones. |
| 3.2, 3.6 | Las máscaras se sirven mediante un recurso finito con capacidad propia, además de su tráfico. | MASKU de Ara y cuello de botella global de máscaras. | Capacidad, colas y contrapresión del recurso de máscaras. |
| 3.3, 3.7 | La disponibilidad por rangos y las confirmaciones de escritura identifican a un propietario que puede no ser una lane (motor, buffer o clúster remoto). | C residente de T3, celdas de T2, shadows de T1. | Recorrido de un productor no-lane en el contrato de disponibilidad. |
| 3.6 | El transporte admite un destino múltiple (multicast) con reserva de recepción por destino, aunque la red de referencia lo resuelva con envíos separados. | Paneles A/B en T1, T2 y T3. | Mensaje y contabilidad de un envío a varias lanes. |
| 3.6 | El estado de una reducción vive en los trabajos colectivos y el transporte, no en un punto central fijo, de modo que pueda combinarse en nodos intermedios. | Reducción en árbol de T1; reducción por anillo de AraXL. | Recorrido de una reducción en dos niveles con el orden que exija la operación. |
| 3.7, 4.7 | Existe una política de mapeo que reparte elementos en bloques de NrLanes por clúster. | Reparto de AraXL. | Ubicación de los elementos de un registro con dos clústeres. |
| 4.7 | La red entre clústeres es configurable (al menos crossbar y anillo) detrás de la misma interfaz, y admite añadir un árbol. | AraXL y T1. | Puntos de sustitución y parámetros de cada red. |
| 4.7 | La VLSU puede configurarse como unidad global centralizada o distribuida por clúster. | LSU global de AraXL y LSU por hoja de T1. | Recorrido de un load unit-stride y uno strided en ambas configuraciones. |
| 4.7 | El reparto de comandos a los clústeres modela su latencia y la condición de aceptación de todos los clústeres. | Árbol de reparto de AraXL. | Latencia de arranque de un comando con dos clústeres. |
| 4.2 | Se estudia una disposición del VRF dependiente de EEW con coste de reshuffle. | RESHUFFLE de Ara con precisión mixta. | Coste de un cambio de EEW frente a la política actual. |

## Fuera de alcance

Implementar IME, cualquier plantilla, multicast o una red jerárquica
dentro de los hitos 3--5, salvo aprobación de propuestas específicas.
Tampoco se fija aquí la plantilla de la primera ola ni sus recuentos.

[plan]: <../Plan de evolución - Hitos 2 a 5.md>
[continuidad]: <../Plan de evolución - Hitos 2 a 5.md#continuidad-de-investigación-y-líneas-paralelas>
[objetivos]: <../Objetivos a medio y largo plazo.md#plantillas-t1-t2-y-t3>
