# Resumen de hitos: objetivos y alcance

Este documento resume la planificación. El hito 1 está cerrado; los demás
describen objetivos de desarrollo, no soporte ya implementado. El
[plan detallado][plan] desarrolla fases, dependencias y criterios de cierre.

La finalidad está en los [objetivos a medio y largo plazo][objetivos]:
estudiar entrega de datos en RVV+IME y comparar organizaciones candidatas
y escenarios CMOS 2.0 con controles planares. Los hitos 2--5 construyen la
base; no agotan ese resultado de investigación. Se prevén hitos 6 y
siguientes, por definir según los resultados. El repertorio de
instrucciones de 2--5 parte de un análisis preliminar y se revisará con la
caracterización de micro-kernels y cargas reales.

La campaña acordada tiene tres bloques: **micro-kernels RVV**, kernels de
álgebra lineal densa de **BLIS** y los bloques de atención **CSA/HCA de
DeepSeek V4 Flash**. El [plan de benchmarks][benchmarks] concreta sus fichas
y distribución; las antiguas listas genéricas de kernels quedan sustituidas.

| Hito | Objetivo | Resultado principal |
| --- | --- | --- |
| 1. Integración funcional de MinorCPU y VPU | Ejecutar desde MinorCPU configuración, cargas, sumas y stores vectoriales de 32 bits con una instrucción activa. | Base funcional comprobada por el equipo en modo de emulación de procesos (SE). |
| 2. Concurrencia aritmética, FP32 y recursos temporizados | Solapar aritmética vectorial independiente con enteros de 8/16/32/64 bits y coma flotante de 32 bits, y medir esperas por recursos finitos. | Unidades de cálculo, bancos y colas con tiempos explícitos; memoria por bloques y red modular. |
| 3. Solapamiento escalar-vectorial, chaining y memoria concurrente | Mantener CPU, memoria y cálculo vectorial en progreso, usando resultados parciales y varias instrucciones de memoria en vuelo sin perder precisión de excepciones. | Predicación, progreso escalar con comandos pendientes, resultados por rangos y preparación para clústeres. |
| 4. Fidelidad temporal, precisión mixta y evaluación de clústeres | Que gem5 siga en magnitud los cambios de hardware de Ara; ejecutar los casos FP64/FP32 y BF16 que usan las cargas y comparar organizaciones planas y agrupadas. | Criterio pareado con Ara, perfil FP64/FP32, BF16 con acumulador FP32, strided y registros completos, retorno escalar y primer experimento acotado de dos clústeres. |
| 5. Repertorio RVV y ejecución de kernels BLIS y atención | Cubrir las instrucciones vectoriales RISC-V que necesitan los micro-kernels, el álgebra lineal de BLIS y los bloques de atención seleccionados, y ejecutar esas cargas. | Resultados numéricos y temporales de los kernels acordados, con instrucciones, formatos y límites identificados. |

**Adelanto equilibrado aprobado:** Pathfinder al finalizar el **hito 2**,
AXPY al finalizar el **3** y MatMul al finalizar el **4**. Es planificación,
no soporte comprobado. El [plan de benchmarks][benchmarks] conserva el
inventario comunicado, los límites y la evidencia de cierre esperada para
O1, O2 y O6. Cada implementación requiere su propuesta específica.

La revisión aprobada el 4 de noviembre de 2026 exige sólo los tipos RVV
del kernel: **7 en Pathfinder, 4 en AXPY y 9 en MatMul**. Se emplea
`-O2 -fno-vectorize -fno-slp-vectorize` para mantener escalares la copia
inicial, la inicialización y la verificación. La ficha registrará toolchain,
opciones y desensamblado final para comprobar ese perfil.

### Cómo leer los ejemplos

Son fragmentos RV64 en sintaxis GNU, con registros de entrada preparados
por el programa que los invoca. El entorno habilita el estado vectorial
y FP cuando corresponda, deja `vstart=0` y usa redondeo FP RNE.
Los buffers están alineados al elemento, son válidos y no se solapan,
salvo las actualizaciones del mismo array indicadas expresamente.
No se muestran inicialización de memoria, llamada ni salida del programa.

El `vsetvli` inicial devuelve en `t0` el número real de elementos del
bloque; un fragmento sin bucle procesa sólo ese bloque, no necesariamente
todo N. Los cambios de formato posteriores pueden usar `zero` como destino
para descartar el valor devuelto, como se muestra en el hito 4.
Se requiere una configuración SEW/LMUL admitida por el modelo. Se usa
`tu,mu` para preservar tail y elementos inactivos cuando la operación
lo permite; los destinos de máscara conservan sus reglas propias.
Las operaciones sin `v0.t` no están predicadas. Las operaciones FP
deben acumular los flags correspondientes aunque aquí no se lean.

El hito 1 describe el baseline cerrado; los ejemplos de 2--5 son objetivos
de ejecución futura. Ensamblar un fragmento sólo comprueba su sintaxis:
la concurrencia, chaining y progreso escalar necesitan evidencia temporal.
Tampoco se cubren aquí reinicio con `vstart` no nulo, accesos inválidos ni
todos los casos FP; sus garantías siguen siendo requisitos del hito.

**Referencia normativa:** RVV 1.0, [manual oficial, edición
20240411][manual-ejemplos]. Secciones consultadas para estos fragmentos:

| Ejemplos | Secciones del manual |
| --- | --- |
| Todos | Configuration-Setting Instructions; Vector Operands; Vector Masking; Vector Tail Agnostic and Vector Mask Agnostic; Vector Unit-Stride Instructions. |
| Hito 1 | Vector Single-Width Integer Add and Subtract. |
| Hito 2 | Vector Single-Width Integer Multiply Instructions; Vector Single-Width Floating-Point Add/Subtract Instructions; Vector Single-Width Floating-Point Multiply/Divide Instructions; Vector Slide1down Instruction. |
| Hito 3 | Vector Single-Width Integer Add and Subtract; Mask Register Layout. |
| Hito 4 | Del [capítulo BF16, edición 20260120][manual-bf16]: Zvfbfmin - Vector BF16 Converts; Zvfbfwma - Vector BF16 widening mul-add. |
| Hito 5 | Vector Indexed Instructions; Vector Integer Shift Instructions; Vector Integer Compare Instructions; Vector Integer Move Instructions; Vector Single-Width Integer Reduction Instructions; Integer Scalar Move Instructions; Vector Single-Width Floating-Point Fused Multiply-Add Instructions. |

### Políticas undisturbed/agnostic y LMUL

`tu/ta` se respetan desde el baseline para las instrucciones admitidas
y en cada ampliación del hito 2. `mu/ma` adquieren efecto sobre elementos
enmascarados en la fase 3.2, al incorporar predicación. Conservar valores
es válido también con agnostic; una optimización que aproveche `ta/ma`
no tiene etapa asignada y requiere su propuesta. Los destinos de máscara
mantienen su regla particular de tail agnostic.

La fase 2.1 fija la matriz SEW×LMUL. **La fase 2.2 debe cerrar suma y
memoria con `m1/m2/m4/m8` y `mf2/mf4/mf8`** en las combinaciones del perfil
legal acordado. Se integran primero los grupos enteros y después `mf2`,
seguido de `mf4/mf8`, con una instrucción activa. La matriz exacta se
concreta en la propuesta de 2.1; los factores son objetivos acordados,
no soporte ya implementado. El baseline de referencia sigue usando `m1`.

Las fases posteriores del 2 conservan ese soporte y lo extienden a las
operaciones incorporadas según su formato. El 4 amplía la geometría para
precisión mixta e IME (factor 2 y 4) y el 5 cierra la campaña conjunta. Los ejemplos `m1/m2`
no limitan el perfil.

El [plan detallado](<Plan de evolución - Hitos 2 a 5.md#políticas-tailmáscara-y-perfiles-lmul-por-hito>)
fija las garantías, el reparto y la evidencia necesaria. La referencia es
el [manual RVV 1.0, edición 20240411][manual-ejemplos], secciones de
políticas tail/mask, agrupación de registros y mapeo con LMUL fraccional.


## Hito 1: Integración funcional de MinorCPU y VPU

**Objetivo:** ejecutar programas vectoriales desde MinorCPU en modo de
emulación de procesos (SE), delegando en la VPU las cargas, sumas y stores
de enteros de 32 bits, con accesos contiguos y una instrucción activa.
La configuración vectorial mediante `vsetvli` se ejecuta en la CPU.

**Estado:** baseline comprobado y cerrado por el equipo. Es el punto de
partida; no se añade una fase para repetir su comprobación.

### Ejemplo al cierre: suma de vectores y operando escalar

Entradas: `a0=N>0`, `a1=A`, `a2=B`, `a3=C` y `a4=K`.
A, B y C contienen enteros de 32 bits. Se procesa un bloque de `t0`
elementos, con resultado `C[i] = A[i] + B[i] + K` módulo `2^32`.

```asm
vsetvli t0, a0, e32, m1, tu, mu
vle32.v v1, (a1)
vle32.v v2, (a2)
vadd.vv v3, v1, v2
vadd.vx v3, v3, a4
vse32.v v3, (a3)
```

Si el bloque tiene cuatro elementos, A=[1,2,3,4], B=[10,20,30,40]
y K=5 producen C=[16,27,38,49].

Ilustra el recorrido CPU--VPU--memoria. Las instrucciones vectoriales se
ejecutan de una en una; no se exige solapamiento ni chaining.

## Hito 2: Concurrencia aritmética, FP32 y recursos temporizados

**Objetivo:** ejecutar varias instrucciones aritméticas vectoriales
independientes a la vez, con enteros de 8/16/32/64 bits y coma flotante de
32 bits (FP32). Modelar la capacidad y los tiempos de colas, bancos,
unidades de cálculo y red para explicar sus esperas y límites de servicio.

**Alcance:** enteros de 8/16/32/64 bits, suma y Mul/Div/resto en ALUs,
FPU dedicada a FP32, varias instrucciones aritméticas independientes,
memoria unit-stride por bloques e interconexión modular con ambas slide1.
Consolida contratos, capacidades, métricas y procedimiento de extensión.
Prepara la VPU para ser componible: módulos con parámetros propios, mapeo
seleccionable, contadores por recurso y tráfico medido por enlace.

**Límite de cierre:** el consumidor espera al productor completo; memoria
mantiene una instrucción, un bloque y un paquete físico activos. Precisión
mixta y nuevos perfiles FP se incorporan en el 4, salvo el subconjunto de
AXPY anticipado en el 3. La fase 2.1 fija la
matriz SEW×LMUL y la 2.2 cierra suma y memoria con los grupos enteros y
fraccionales acordados, aplicando `tu/ta`. Ese soporte se conserva en las
ampliaciones posteriores del hito.

**Benchmark de cierre:** Pathfinder. Añade `vmin.vv` de 32 bits,
con signo, sobre memoria y slides ya previstas; la fase 2.8 integra los
7 tipos RVV del kernel y la copia inicial escalar con las barreras del
hito. Las transferencias completas dejan de ser requisitos de este caso.

### Ejemplo al cierre: aritmética FP32 independiente

**FP32: dos cálculos independientes.** `a0=N>0`; `a1=A`,
`a2=B`, `a3=P` y `a4=S` apuntan a arrays FP32.
El bloque produce `P[i] = A[i] * B[i]` y `S[i] = A[i] + B[i]`,
con el redondeo FP correspondiente. Para un bloque de tres elementos,
A=[1,2,3] y B=[0.5,1.5,2] producen P=[0.5,3,6] y S=[1.5,3.5,5].

```asm
vsetvli t0, a0, e32, m1, tu, mu
vle32.v v1, (a1)
vle32.v v2, (a2)
vfmul.vv v3, v1, v2
vfadd.vv v4, v1, v2
vse32.v v3, (a3)
vse32.v v4, (a4)
```

Las dos operaciones aritméticas pueden solaparse si hay recursos. En el
hito 2 las cargas y stores siguen siendo barreras y los consumidores esperan
al productor completo. El ensamblador no prescribe latencias ni acredita
por sí solo que el modelo haya solapado instrucciones.

El [plan detallado][plan] añade ejemplos de enteros de 16 bits y slides.

## Hito 3: Solapamiento escalar-vectorial, chaining y memoria concurrente

**Objetivo:** permitir que la CPU escalar, los accesos a memoria y el cálculo
vectorial progresen simultáneamente. Los consumidores podrán usar partes
ya escritas de un resultado sin esperar al vector completo (chaining), y
Minor podrá preparar y despachar nuevos comandos mientras otros siguen
activos. Incorporar selección de elementos mediante máscaras y preservar
el estado correcto ante excepciones, con recursos de capacidad finita.

**Alcance:** predicación, es decir, seleccionar con una máscara sobre qué
elementos actúa cada instrucción; chaining para usar resultados parciales;
varias instrucciones de memoria en vuelo y solapamiento con cálculo.
Incluye progreso escalar con comandos vectoriales pendientes: ejecutar
trabajo independiente, actualizar punteros/contadores y alimentar nuevos
comandos con sus resultados mientras la VPU sigue activa, con control de
bucle resuelto y publicación arquitectónica segura. El mecanismo concreto
de retirada o retención se definirá junto con memoria y faults precisos.
Incluye resultados escalares/máscaras, ejecución colectiva, faults precisos
y preparación para agrupar lanes en clústeres dentro de una VPU, incluidos
varios puertos o memorias de primer nivel por clúster.
La fase 3.2 integra `mu/ma` con la predicación y las escrituras parciales.

**Límite de cierre:** una organización inicial de un grupo utiliza las
interfaces preparadas. El progreso escalar exige solapamiento útil y
seguimiento hasta cerrar comandos; ampliar colas por sí solo no basta.
El experimento parametrizable de clústeres pertenece
al 4 y sus tamaños iniciales no fijan la arquitectura final.

**Benchmark de cierre:** AXPY. Se anticipa del 4 `vfmacc.vf` FP64, con
escalar FP capturado, lectura del acumulador, redondeo/flags y recursos
finitos; se hereda memoria de 64 bits y `vsetvli` permanece en CPU.
La fase 3.8 integra los 4 tipos RVV del kernel, con inicialización escalar,
para estudiar memoria/cálculo y chaining. No requiere `vfmv.v.f` ni
`vs2r.v`; este adelanto no incorpora todo FP64 ni precisión mixta.

### Ejemplo al cierre: alimentar la VPU desde trabajo escalar

Entradas: `a0=N>0`, `a1=A`, `a2=B`, `a3=C` y `a4=K`,
con datos enteros de 32 bits. En el bloque, `C[i]=A[i]+B[i]+K+1`
módulo `2^32`.

```asm
vsetvli t0, a0, e32, m1, tu, mu
vle32.v v1, (a1)
vle32.v v2, (a2)
vadd.vv v3, v1, v2
addi t2, a4, 1
vadd.vx v4, v3, t2
vse32.v v4, (a3)
```

La suma escalar debe poder preparar el operando del nuevo comando mientras
continúa trabajo vectorial anterior. Las dos cargas pueden coexistir y el
consumidor puede usar rangos ya escritos por su productor. Estas son metas
temporales del hito 3: este mismo código puede ejecutarse serializado antes,
pero eso no demuestra progreso escalar, memoria concurrente ni chaining.

El [plan detallado][plan] desarrolla el bucle y la predicación con máscara.

## Hito 4: Fidelidad temporal, precisión mixta y evaluación de clústeres

Alcance revisado el 2 de diciembre de 2026 con el perfil RAVE de RiVEC, la
cobertura de RiVEC/BLIS/CSA-HCA y la comparación pareada con Ara RTL
([detalle][hito4]).

**Objetivo:** que el modelo reproduzca en magnitud los cambios de hardware
de Ara (lanes, VLEN, tamaño de carga). Sobre esa base:
- ejecutar el repertorio FP64/FP32 y de movimientos que domina las cargas
  caracterizadas;
- incorporar la precisión mixta de los casos ML y del futuro GEMM con IME,
  BF16 con acumulador FP32;
- comparar una organización plana con un primer reparto de las lanes en
  dos clústeres.

**Alcance:**
- **Fidelidad temporal (4.0):** comprobación de direcciones al inicio,
  memoria de la VPU en ráfagas y con ruta propia, y SlideUnit a la ley de
  Ara. Criterio: razón Δgem5/ΔAra entre 0,8 y 1,25 con mismo signo.
- **Perfil FP64/FP32 cerrado por uso:** aritmética, mínimo/máximo, raíz,
  variantes FMA, `vfneg`/`vfabs` y `vfmv.*`.
- **Reducciones:** `vfredosum`, `vfredusum` y `vfredmax`, con retorno
  escalar a Minor.
- **Memoria y movimientos:** familia strided en los cuatro EEW y
  registros completos de 1, 2, 4 y 8.
- **BF16:** conversiones y `vfwmaccbf16`. FP16, sólo su subconjunto
  widening y sólo si IME lo usa.

La geometría por operando es genérica (factor 2 y 4) porque el acumulador
de IME la necesitará. Evalúa FP8 y revisa FP4 del indexador CSA con
representación y ruta explícitas. Los segmentados dependen de la ruta
BLIS elegida en 4.1.

El experimento de dos clústeres exige el criterio temporal de 4.0. El
número de clústeres, los puertos de memoria y la red se combinan desde la
configuración, sin exigir una topología adicional. Ese control estudia
organización lógica; la comparación planar/3D requiere además particiones
y costes tecnológicos explícitos.

**Fuera del 4**, porque no lo usa ninguna carga ni IME:
- aritmética FP16 no widening;
- conversiones FP32↔FP64;
- reducciones widening;
- `vfredmin`;
- `vfrec7`/`vfrsqrt7`;
- `vcompress`.

**Límite de cierre:**
- MatMul, un caso de vectores cortos de RiVEC (Streamcluster) y un
  micro-kernel GEMM BF16 de referencia para IME, ejecutados;
- primeros kernels GEMM de BLIS;
- referencias por etapas de CSA/HCA, cuya integración corresponde al 5.

Los experimentos FP8/FP4 y el soporte de instrucciones nativas se declaran
por separado. IME no se implementa en este hito.

**Benchmark de cierre:** MatMul. Reutiliza el subconjunto FP64 de AXPY y
añade `vfmacc.vv`, `vfredosum.vs`, `vlse64.v`, `vmv.v.i` y `vmv1r.v`,
con configuración en CPU, incluido `vsetivli`. MatMul exige los 9 tipos
RVV del kernel, con preparación y verificación escalares. La familia
strided completa es una ampliación independiente de ese mínimo. La fase
4.8 reúne su evidencia funcional y temporal junto a la del caso de
vectores cortos y el GEMM BF16.

### Ejemplo al cierre: BF16 con acumulador FP32 y salida BF16

Entradas: `a0=N>0`, `a1=A16`, `a2=B16`, `a3=C32` y `a4=D16`. A16 y B16
son BF16 y C32 contiene el acumulador FP32 inicial. El bloque actualiza
C32 mediante una multiplicación-acumulación fusionada y convierte su
resultado a BF16 en D16.

```asm
vsetvli t0, a0, e16, m1, tu, mu
vle16.v v1, (a1)
vle16.v v2, (a2)
vsetvli zero, t0, e32, m2, tu, mu
vle32.v v8, (a3)
vsetvli zero, t0, e16, m1, tu, mu
vfwmaccbf16.vv v8, v1, v2
vsetvli zero, t0, e32, m2, tu, mu
vse32.v v8, (a3)
vsetvli zero, t0, e16, m1, tu, mu
vfncvtbf16.f.f.w v4, v8
vse16.v v4, (a4)
```

- **Registros:** `v8--v9` forman el grupo FP32; `v1`, `v2` y `v4` no se
  solapan con él.
- **Configuración:** las configuraciones e16/m1 y e32/m2 tienen el mismo
  VLMAX y conservan el número de elementos del bloque. Las dos
  instrucciones BF16 exigen SEW=16.
- **Redondeo:** `vfwmaccbf16` suma el producto sin redondear al acumulador
  y redondea una vez en FP32. La conversión posterior redondea a BF16.
- **Valores:** para un bloque de tres elementos, A16=[1,2,3],
  B16=[0.5,1.5,2] y C32 inicial=[10,20,30] producen
  C32=D16=[10.5,23,36]. Estos valores se representan exactamente en ambos
  formatos.
- **Lo que requiere:** el perfil BF16 de Zvfbfmin/Zvfbfwma y grupos de dos
  registros. No representa FP16 ni instrucciones FP8/FP4.
- **Uso en 4.7:** el mismo código sirve para comparar la organización
  plana y la de dos clústeres. Cambian los recursos y el transporte, no las
  instrucciones ni el resultado.

## Hito 5: Repertorio RVV y ejecución de kernels BLIS y atención

**Objetivo:** completar el subconjunto de instrucciones vectoriales RISC-V
(RVV) y los auxiliares de biblioteca necesarios para ejecutar los
micro-kernels acordados, kernels de álgebra lineal densa de BLIS y los
bloques de atención CSA/HCA de DeepSeek V4 Flash. Obtener resultados
numéricos y temporales sobre los mecanismos y formatos de los hitos 2--4.

**Alcance:** enteras habituales, máscaras, selección, movimientos,
reducciones adicionales, slides/gathers y memoria indexed; reutiliza la
familia strided completada en el 4.
Completa los micro-kernels acordados: memoria, gathers, máscaras,
reducciones, permutaciones, widening, LMUL, `vsetvl` y tail. Integra la
selección de kernels BLIS y los bloques CSA/HCA, con los auxiliares y
funciones de biblioteca que necesiten. La campaña conjunta de LMUL y tail
reúne y amplía la evidencia de 2--4; no aplaza su soporte a este hito.

**Límite de cierre:** instrucciones, formatos y kernels concretos con
evidencia numérica y temporal; no equivale a completar RVV ni a soportar
cualquier framework ni a ejecutar el LLM completo. Los casos ejecutables
del 4 ya deben tener sus dependencias resueltas antes de empezar este hito.

### Ejemplo al cierre: carga indexada, máscara y reducción

Entradas: `a0=N>0`, `a1=I` apunta a índices uint32 y `a2=X` a
datos int32. Los índices son menores que `2^30` y señalan posiciones
válidas de X. El bloque devuelve en `a3` la suma de los valores negativos
seleccionados, módulo `2^32` y extendida con signo a RV64.

```asm
vsetvli t0, a0, e32, m1, tu, mu
vle32.v v1, (a1)
vsll.vi v2, v1, 2
vluxei32.v v3, (a2), v2
vmslt.vx v0, v3, zero
vmv.v.i v4, 0
vredsum.vs v5, v3, v4, v0.t
vmv.x.s a3, v5
```

Los índices se convierten a desplazamientos en bytes; `ei32` indica el
ancho de esos desplazamientos, mientras e32 fija el ancho del dato cargado.
La carga se hace sin máscara: el filtro se aplica después a la reducción.
`v4[0]=0` es la semilla y el resultado queda en `v5[0]`.

Por ejemplo, si el bloque abarca `I=[3,0,1]` y
`X=[5,-2,7,-4]`, devuelve `a3=-6`. Estas formas ilustran el perfil que
debe concretar la fase 5.1; no acreditan una biblioteca ni atención completas.

El [plan detallado][plan] incluye además un paso de cálculo denso con FMA.

## Medio y largo plazo: continuidad del proyecto

En paralelo se caracterizan las cargas y se preparan ports RVV/IME. Quedan
propuestas específicas para IME y sus tiles, T1 con FUs compartidas, T2
SIMD/sistólica y T3 con motor dedicado y C residente. Se priorizan estudios
T1/T3 y costes de modo T2 según los perfiles y datos disponibles.

Después se incorporan modelos tecnológicos calibrados y una exploración
conjunta de carga, arquitectura y tecnología. Los tamaños son parámetros;
las ventajas 3D deben demostrarse o rechazarse, no darse por supuestas.
Se prevén hitos 6 y siguientes para incorporarlas, por definir según los
resultados y sin fechas cerradas. Como mínimo admitirán IME en el modelo y
las organizaciones que dependen de él; la componibilidad que no depende de
IME se prepara en los hitos 2--4.

[manual-ejemplos]: https://riscv.github.io/riscv-unified-db/manual/html/isa/isa_20240411/chapters/v-st-ext.html
[plan]: <Plan de evolución - Hitos 2 a 5.md>
[benchmarks]: <Plan de benchmarks.md>
[objetivos]: <Objetivos a medio y largo plazo.md>
[hito4]: <hito4/README.md>
[manual-bf16]: https://docs.riscv.org/reference/isa/v20260120/unpriv/bfloat16.html
