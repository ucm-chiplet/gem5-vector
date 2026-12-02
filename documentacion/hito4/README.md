# Hito 4: fidelidad temporal, precisión mixta y evaluación de clústeres

Estado: **en curso: fase 4.0.** El alcance, las fases y los criterios
de cierre están en el [plan de evolución][plan-h4]. Aquí se guardan la
revisión del alcance, la evidencia que la justifica y el estado de cada
fase según avance.

| Fase | Contenido | Estado |
| --- | --- | --- |
| 4.0 | Fidelidad temporal frente a Ara (sensibilidad pareada) | En curso: [4.0-A][f40a] a [4.0-D2][f40d2] y [4.0-E][f40e] hechas; `--profile=ara` las activa. El criterio se cumple en lanes y VLEN para AXPY y Pathfinder small, pero no en el eje de latencia; queda una 4.0-F (interfaz CVA6–Ara y latencia de memoria) |
| 4.1 | Casos, perfil RAVE por ROI y formatos (incluidos los de IME) | Sin empezar |
| 4.2 | Geometría por operando genérica (factor 2 y 4) | Sin empezar |
| 4.3 | Perfil FP64/FP32 usado por las cargas | Sin empezar |
| 4.4 | Reducciones y retorno escalar a Minor | Sin empezar |
| 4.5 | Strided en los cuatro EEW y registros completos | Sin empezar |
| 4.6 | BF16 con acumulador FP32 y calidad numérica | Sin empezar |
| 4.7 | Primer experimento con dos clústeres | Sin empezar; requiere el criterio de 4.0 |
| 4.8 | Consolidación y entrega al 5 | Sin empezar |

El punto de partida (configuración por defecto, contratos activos o
representados y pendientes) está en la [entrega al hito 4][entrega].

## Revisión del alcance (2 de diciembre de 2026)

**Aprobada por el usuario el 2 de diciembre de 2026.** Sustituye al
alcance anterior del hito 4, que tenía tres rasgos:
- daba prioridad a FP16/BF16 con perfiles completos;
- incluía segmentados y `vcompress`;
- dejaba la evaluación temporal al final, junto al experimento de
  clústeres.

Cambios:

1. **Nueva fase 4.0 de fidelidad temporal**, antes del resto. Es condición
   para el experimento de clústeres de 4.7.
2. **Perfil FP64/FP32 cerrado por uso real** en RiVEC, BLIS y CSA/HCA.
3. **Poda** de las instrucciones que no usa ninguna de esas cargas ni
   necesitará IME (tablas de abajo).
4. **Se conserva lo que reutilizará el GEMM con IME:**
   - geometría genérica;
   - strided en los cuatro EEW;
   - registros completos de 1, 2, 4 y 8;
   - acumulación widening BF16;
   - un micro-kernel GEMM BF16 de referencia.
5. **Retorno escalar a Minor (N4)** adelantado al 4.
6. **Caso de vectores cortos de RiVEC** (Streamcluster) añadido a MatMul.
7. **El ejemplo de cierre pasa de FP16 a BF16.**

### Evidencia

Las tres fuentes están fuera de este repositorio. Se citan con su
procedencia y no son dependencias portables.

#### Perfil dinámico de RiVEC (RAVE Extended)

Fuente: «Análisis dinámico», del equipo de RAVE (Drive compartido del
proyecto, 1-dic-2026). Abarca los 12 benchmarks de RiVEC en cuatro tamaños,
con VLEN = 16384.

- **Mezcla:** memoria unit-stride, FP con FMA y movimientos/permutaciones/
  reducciones se reparten el trabajo a partes iguales.
  - Unit-stride: 20,9 % de media; strided, 1,5 %; indexed, 1,1 %.
  - Dentro de FP: `vfmacc.vv` 25,7 %, `vfadd.vv` 13,2 %, `vfmacc.vf` 9,8 %.
  - Movimientos: `vmv1r.v` 5,4 %, `vfmv.v.f` 4,3 %.
- **Prevalencia:** `vle64.v`, `vmv1r.v`, `vfmacc.vv` y `vmv.v.i` aparecen
  en 8 de 12 aplicaciones; `vfredosum.vs`, en 6.
- **Formatos:** no aparece FP16, BF16 ni widening FP.
- **Ocupación VL/VLMAX:** baja con cualquier tamaño en Streamcluster
  (34 %), LavaMD, Canneal y SpMV. Ninguna carga actual de gem5 representa
  ese régimen.
- **Límites:**
  - una sola región global, de modo que `vle8ff.v`, `vfirst.m` y
    `vmseq.vi` vienen de glibc;
  - cuenta VL, no AVL;
  - las dependencias aún no están;
  - el autor marca algunos párrafos como redactados con IA; aquí sólo se
    usan las cifras.

#### Cobertura estática de RiVEC, BLIS y CSA/HCA

Fuente: «Informe: cobertura de RiVEC, BLIS y atención CSA/HCA al cierre
del hito 5», 24-nov-2026 (`Documentación/Cobertura de benchmarks/` del
espacio de trabajo). Clang 20.1.8 con las opciones del plan; tipos RVV por
función del kernel.

- Con el plan anterior, sólo 4 de los 12 RiVEC eran ejecutables al cerrar
  el 5.
- Los huecos son instrucciones FP sencillas (`vfsgnj*`, la familia
  `vfmadd`, `vfmv.*`), registros completos (spills) y el retorno escalar.
- BLIS no tiene rutas FP16/BF16.
- CSA/HCA no tiene port RVV: su lista de instrucciones es una
  descomposición analítica por etapas.

#### Sensibilidad pareada con Ara

Fuente: «¿Reproduce gem5 los cambios del hardware de Ara?», 2-dic-2026
(`Informes/Ara_vs_gem5/2026-12-02_Pathfinder_sensibilidad_pareada/` del
espacio de trabajo, con `campaign.py` y `axpy/campaign_axpy.py`).

- **Configuraciones:** Ara2 RTL con 2/4/8/16 lanes y VLEN 2048/4096,
  frente a seis configuraciones de gem5.
- **Cargas:** Pathfinder tiny y small, y AXPY con n entre 1 K y 32 K.
- **Signo y orden:** coinciden siempre.
- **Magnitud:** no coincide.
  - AXPY de 4 a 16 lanes: Ara −73,9 %; gem5 entre −5,3 % y −21,5 %
    (razón 0,07–0,30).
  - Pathfinder tiny: gem5 exagera el efecto de las lanes entre 1,4 y 2,9
    veces.
  - El error cambia de signo según el kernel.
- **Causas medidas:**
  - comprobación progresiva de direcciones, que serializa cargas e impide
    encadenar la carga con la FPU (62 % de la ROI de AXPY en espera);
  - VLSU en paquetes de 64 B con 4 en vuelo, frente a las ráfagas AXI de
    Ara;
  - ruta de memoria que no escala con las lanes y se comparte con la CPU;
  - SlideUnit con el doble de coste por palabra.
- **Efecto medido de una corrección:** con 16 paquetes en vuelo y el bus
  escalado, las razones de AXPY con 8 y 16 lanes suben a 0,93 y 0,83.

### Instrucciones: qué se mantiene, qué sale y qué depende de 4.1

**Se mantienen** por uso en las cargas:

| Instrucción o familia | Usuarios |
| --- | --- |
| `vsetivli`, `vfmacc.vv` FP64, `vmv.v.i`, `vmv1r.v`, `vlse64.v` | MatMul y otros RiVEC |
| `vfredosum.vs` | 6 RiVEC |
| `vfredusum.vs`, `vfredmax.vs` | BLIS (`dotv`, `amaxv`); CSA/HCA |
| `vlse32/64.v`, `vsse32/64.v` | MatMul, LavaMD; BLIS `sifive_rvv` |
| `vfadd`, `vfsub`, `vfmul`, `vfdiv` (`.vv`, `.vf`) | 9 RiVEC; BLIS; CSA/HCA |
| `vfmin.vf`, `vfmax.vv/.vf`, `vfsqrt.v` | 4 RiVEC; CSA/HCA |
| `vfmadd.vv/.vf`, `vfmsub.vf`, `vfmsac.vf`, `vfnmsac.vf` | 5 RiVEC; BLIS |
| `vfsgnjn.vv` (`vfneg`), `vfsgnjx.vv` (`vfabs`) | 5 RiVEC; BLIS; CSA/HCA |
| `vfmv.v.f`, `vfmv.f.s`, `vfmv.s.f` | 9 RiVEC; BLIS |
| `vl1re*.v`, `vs1r.v` | Spills de Canneal, Somier y Swaptions |
| `vfwcvtbf16.f.f.v`, `vfncvtbf16.f.f.w`, `vfwmaccbf16` | CSA/HCA; GEMM BF16 de referencia |

**Se mantienen por IME (GEMM)**, aunque hoy no tengan otro usuario. IME no
se implementa en el 4 y su revisión no está fijada. La referencia es el
borrador del equipo: `vfmmacc.vv` con C ← A·Bᵀ + C, acumulador C de 2 a 16
registros, reducción entre lanes y cargas de tile 2D.

| Pieza | Para qué la quiere IME |
| --- | --- |
| Geometría por operando genérica (factor 2 y 4) | C es más ancho que A y B y ocupa varios registros |
| `vlse8/16.v`, `vsse8/16.v` | Una carga de tile 2D es strided por filas; las tiles de baja precisión son e8/e16 |
| Registros completos de 2, 4 y 8 | Mover, salvar o poner a cero un acumulador de varios registros sin depender de `vl` |
| `vfwmaccbf16.vf` con escalar BF16 en Minor | Micro-kernel GEMM RVV de referencia en el mismo formato que IME |
| Subconjunto widening FP16 | Sólo si 4.1 fija FP16 como formato de IME |
| Transporte en ráfagas (4.0) | Sin él, la VLSU no pasa de unos 15 B/ciclo y la mayor intensidad de IME no se vería |

**Salen del hito** (ninguna carga ni IME las usa; vuelven si una carga
nueva las usa):
- aritmética FP16 no widening;
- conversiones FP32↔FP64 y `vfwmacc` FP32→FP64;
- `vfwredosum`/`vfwredusum` y `vfredmin.vs`;
- `vfrec7.v`/`vfrsqrt7.v`;
- `vfnmacc`, `vfnmadd`, `vfnmsub` y las formas FMA sin usuario;
- `vfsgnj` y las formas `.vf` de la inyección de signo;
- `vcompress.vm`;
- widening/narrowing enteros y `vzext`/`vsext`.

**Dependen de la ruta BLIS que se elija en 4.1:**
- **Segmentados unit-stride de dos campos:** entran si se eligen los GEMM
  complejos.
- **Segmentados strided de 2–8 campos:** entran si se elige el `packm` de
  `sifive_rvv` o el empaquetado de paneles para IME los necesita.
- **`vxor.vv`:** hay que adelantarlo si se elige el GEMM real de `rviv`.

## Decisiones pendientes para 4.1

- **Ruta BLIS:** `rviv` o `sifive_rvv`, y si entran los complejos.
- **Formatos de entrada de IME** (BF16, FP16, FP8, int8), al menos de
  forma provisional. Decide si entra el subconjunto widening FP16 y si la
  geometría se activa con factor 4.
- **Caso de vectores cortos:** se confirma Streamcluster, con Jacobi-2D
  como alternativa FP64.
- **Perfil RAVE por ROI con VLEN = 4096** de MatMul, AXPY, Pathfinder, el
  caso de vectores cortos y el GEMM BF16, a cargo del equipo de RAVE.
- **Scripts de la campaña pareada:** decidir si se incorporan a
  `benchmarks/` para que 4.0 se pueda reproducir desde el repositorio.

[plan-h4]: <../Plan de evolución - Hitos 2 a 5.md#hito-4-fidelidad-temporal-precisión-mixta-y-evaluación-de-clústeres>
[entrega]: <../hito3/Entrega al hito 4 - Contratos y campaña.md>
[f40a]: <Fase 4.0-A - Comprobación de direcciones al inicio.md>
[f40b]: <Fase 4.0-B - Memoria en ráfagas.md>
[f40c]: <Fase 4.0-C - Ruta de memoria y entrega por beats.md>
[f40d]: <Fase 4.0-D - SlideUnit al ritmo de Ara.md>
[f40d2]: <Fase 4.0-D2 - Stores por beats.md>
[f40e]: <Fase 4.0-E - Latencias y cierre.md>
