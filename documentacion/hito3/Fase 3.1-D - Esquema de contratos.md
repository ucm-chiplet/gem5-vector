# Fase 3.1-D: esquema de contratos para las familias de los hitos 4 y 5

Último paquete de contratos de la fase 3.1 del [plan de evolución][plan-31],
aprobado el 16 de noviembre de 2026. La 3.1-C (multiplicación entera en
una unidad configurable) se aplazó hasta confirmarla con el equipo; se
aprobó e implementó el 20 de noviembre de 2026
([documento](<Fase 3.1-C - Unidad de la multiplicación entera.md>)).

El plan pide que el cierre de la 3.1 entregue «un esquema que representa
las familias de 4--5 sin forzarlas a dos fuentes del mismo tipo», además
de preparar máscaras, retornos escalares, descriptores de memoria y los
puntos de un futuro comando IME. Este paquete es **preparación**: no
activa ninguna operación, la admisión sigue rechazando todo lo que
rechazaba. El código compila y no cambia los casos existentes.

## Cambios en el código

| Contrato | Antes | Ahora |
| --- | --- | --- |
| Fuentes tipadas (`OperandDescriptor`) | Comentario: acumuladores, predicados y destinos escalares «reservados» | Documentado como esquema común: papel, acceso, formato, EEW y EMUL por operando. Los consumidores no deben suponer que todos los grupos usan SEW/LMUL. |
| Máscara | `ElementFormat::Mask` y `OperandRole::Predicate` sin uso | `describeOperands` añade `v0` como `Predicate`/`Read`, formato `Mask`, EEW 1 y un registro, cuando el comando es enmascarado. El scoreboard verá así la dependencia de `v0`. |
| Secuenciador | Exigía a todo registro el grupo de LMUL | La máscara se comprueba aparte: debe ser `v0` con un registro. Sin este cambio, un comando enmascarado con LMUL > 1 fallaría al crear la tarea. |
| Retorno escalar | `ScalarResult{destination, value}` | Añade `registerClass` (x o f) y el contrato completo en el comentario. `ScalarDestination` lleva también la clase. `CpuVectorInterface::completed` sigue rechazando el campo hasta que exista un productor. |
| Indexed | `IndexedAddress{index, ordering}` | Añade `indexEewBits`, que en RVV es independiente de SEW. Documentados EMUL de los índices, truncado a XLEN y orden. |
| Strided | `StridedAddress{stride}` | Documentado: bytes, con signo, cero y negativo admitidos. |
| Segmentados | `fieldCount` sin descripción | Documentado: el campo f usa el grupo `dataReg.firstReg + f * regCount`, con `fieldCount * EMUL <= 8`. Así un comando expresa varios grupos de destino sin campos nuevos. |

Archivos: `common/operand_types.hh`, `common/vector_types.hh`
(`ScalarRegisterClass`), `common/operation_traits.{hh,cc}`,
`interface/vector_command.hh`, `interface/vector_completion.hh` y
`frontend/ara_sequencer.cc`.

Referencia: RVV 1.0, [manual oficial, edición 20240411][manual],
secciones *Vector Masking*, *Mask Register Layout*, *Vector Strided
Instructions*, *Vector Indexed Instructions*, *Vector Load/Store Segment
Instructions* y *Vector Operands*.

## Reglas del esquema

1. **La semántica la decide Minor; el esquema la describe.** El comando
   lleva la operación y sus operandos; `OperationTraits` y
   `describeOperands` derivan de ella papel, acceso, formato, EEW y EMUL.
   La VPU no vuelve a decodificar ni guarda dos copias de la misma
   información.
2. **Cada operando tiene su propio tipo.** EEW y EMUL son por operando; un
   grupo vectorial puede no coincidir con SEW/LMUL (widening, narrowing,
   índices, máscara). Hoy coinciden en todas las operaciones admitidas,
   salvo la máscara, que todavía no se admite.
3. **Los escalares llegan adaptados.** Minor captura una vez el escalar,
   lo normaliza (x[rs1] a SEW) o lo desempaqueta (f[rs1], NaN-boxing)
   según el formato de la ficha, y el comando lo conserva aunque la
   admisión espere.
4. **La máscara es un operando, no un atributo.** Tiene su dependencia,
   su lectura y su transporte. Si viaja por el VRF de cada lane o por la
   red queda abierto para la propuesta de 3.2. Un recurso finito de
   máscaras (MASKU) es requisito de 3.2/3.6 según los
   [requisitos de T1-T3][t1t3].
5. **Un resultado escalar se publica una sola vez, al retirar.** Va en la
   finalización única del comando, con su `CommandKey`. Una instrucción
   que lo produce no se retira al ser aceptada.

## Familias de los hitos 4 y 5

Qué ya se puede representar y qué tendrá que ampliar la fase que active
cada familia. Las secciones son las de RVV 1.0, edición 20240411.

| Familia (hito) | Operandos según RVV | Representación hoy | Ampliación pendiente |
| --- | --- | --- | --- |
| FMA FP64 de AXPY, `vfmacc.vf` (3.8) | vd acumulador, vs2, f[rs1] | Completa desde la 3.1-B; falta FP64 en la ficha y la FPU | Ancho 64 en la ficha y en la FPU |
| Widening, `vwadd`, `vfwmacc` (4) | vd con EEW 2·SEW y EMUL 2·LMUL; fuentes con SEW, o vs2 con 2·SEW en las formas `.w` | `widthMode` y EEW/EMUL por operando | `describeOperands` por papel; grupos de distinto tamaño en distribuidor y lane |
| Narrowing, `vnsrl`, `vfncvt` (4) | vs2 con EEW 2·SEW; vd con SEW | Igual que widening | Igual que widening |
| Conversiones unarias, `vfcvt`, `vfwcvt` (4) | Una sola fuente vectorial | `secondOperand` exige un segundo operando | Alternativa «sin operando» en `ArithmeticOperand` |
| Inmediatos `.vi` (4--5) | simm5 o uimm5 | `int64_t` en `ArithmeticOperand`; Minor no lo produce | Decode y normalización en Minor |
| Comparaciones que producen máscara, `vmseq`, `vmflt` (4--5) | vd en formato `Mask`, tail agnostic siempre | Formato `Mask` y EEW 1 por operando | Destino de máscara en ficha, lane y escritura parcial (3.2) |
| Lógicas de máscara, `vmand.mm` (5) | Todas las fuentes y el destino en formato `Mask` | Igual que la fila anterior | Igual que la fila anterior |
| `vcpop.m`, `vfirst.m` (5) | Fuente en formato `Mask` y resultado en x[rd] | `ScalarDestination` y `ScalarResult` con la clase de registro | Productor colectivo (3.6) y escritura en Minor |
| `vmv.x.s`, `vfmv.f.s` (4--5) | vs2[0] hacia x[rd] o f[rd] | Igual que la fila anterior | Igual que la fila anterior |
| `vmv.s.x`, `vfmv.s.f` (4--5) | Escalar hacia vd[0] | Escalar capturado y destino vectorial | Escritura de un solo elemento |
| Reducciones, `vredsum.vs`, `vfredosum.vs` (4--5) | vd[0] = op(vs1[0], vs2[*]); orden obligatorio en `vfredosum` | Dos fuentes vectoriales con EMUL distinto (vs1 usa el elemento 0) | Trabajo colectivo (3.6) y EMUL por operando |
| `vrgather.vv`, `vrgatherei16.vv` (5) | Índices en vs1 con SEW, o con EEW 16 en `ei16`; vd no puede solapar fuentes | EEW por operando | Colectivo o permutación (3.6) y regla de solapamiento en la ficha |
| `vcompress.vm` (4) | Máscara en vs1, no en v0 | Formato `Mask` en un operando que no es `Predicate` | Unidad de compactación |
| Strided (4) | Stride en bytes desde x[rs2] | `StridedAddress` | Activar en la admisión y en la VLSU |
| Indexed (5) | Índices con su propio EEW | `IndexedAddress::indexEewBits` | Activar; reparto de direcciones por elemento |
| Segmentados (4) | NFIELDS grupos de datos | `fieldCount` y la regla de grupos | Activar en la VLSU y en el scoreboard (varios grupos) |

## Puntos de un futuro comando IME

Sólo para no cerrar caminos; la semántica y las rutas activas necesitan
su propuesta (líneas paralelas, hitos 6 y siguientes):

- **Grupos A, B y C.** Encajan en `OperandDescriptor` como tres grupos
  vectoriales con EEW/EMUL propios. C es `Accumulator`/`ReadWrite`, igual
  que el `vd` de `vfmacc`: la tercera cola de la 3.1-B sirve para leerlo.
- **Geometría del tile y λ.** No caben en `VectorConfig`, que sólo lleva
  el estado RVV. Irían en un payload propio (`MatrixCommand`), como
  alternativa de `VectorCommandPayload`, y no como campos opcionales de
  `ArithmeticCommand`.
- **Fases.** Carga de paneles, acumulación y escritura de C serían
  `TaskKey` distintas del mismo `CommandKey`, con terminación única por
  comando como ahora.
- **Propiedad de C.** Si C reside fuera del VRF (T3) o en las celdas (T2),
  la disponibilidad por rangos de 3.3 debe identificar a un propietario
  que no es una lane, como piden los [requisitos de T1-T3][t1t3]. La 3.3
  tendrá que revisarlo.

## Identidad y ubicación

No hay cambio de código. `LaneId` sigue siendo una identidad global y
plana, y `AddressMapper` resuelve qué lane posee cada byte. La relación
lane--clúster y el servicio de ubicación son trabajo de la 3.7. Lo que fija
este paquete es la regla para las fases intermedias: ningún contrato
nuevo de 3.2--3.6 debe deducir la ubicación a partir de índices privados
de lane.

## Fuera de este paquete

- Activar cualquier familia de la tabla anterior: cada una entra en su
  fase.
- Que Minor escriba un resultado escalar (sigue con `panic` hasta que
  exista un productor).
- La alternativa «sin segundo operando» de `ArithmeticOperand`: se añadirá
  con la primera operación unaria, para no tocar ahora cada `std::visit`
  sin un consumidor.
- La 3.1-C, entonces aplazada; implementada después en su
  [propio paquete](<Fase 3.1-C - Unidad de la multiplicación entera.md>).

## Comprobación

El 16 de noviembre de 2026, con 3.1-B y 3.1-D juntas sobre `ca13a95b9c`:

- `scons build/RISCV/gem5.opt` compila sin errores ni warnings nuevos.
- `benchmarks/run_hito2.py -j 8`: 13 de 13 casos PASS. Los `simTicks` de
  offload coinciden caso por caso con la ejecución guardada anterior
  (`hito2-20261113T132637`, sobre `1a522680a9-dirty`).
- Kernel de Ara con la geometría de Ara (`results/f31bd_banks8`): 512/512
  resultados correctos, 12.835 ciclos y 576 ciclos de conflicto por lane,
  todos `AluA + AluB`. Es lo mismo que `f31_banks8` tras la 3.1-A.

Estas pruebas acreditan que las operaciones que ya existían no cambian.
Ninguna ejecuta `vmacc` ni `vfmacc`, así que esas instrucciones siguen
implementadas y compiladas, pero sin ejecución registrada.

Ningún cambio de este paquete altera el recorrido de los comandos que hoy
se admiten:

- El predicado sólo aparece con `masked`, y la admisión rechaza `vm=0`
  antes de llegar al secuenciador.
- `indexEewBits` y `registerClass` tienen valores por defecto y no los lee
  ninguna ruta activa.

[plan-31]: <../Plan de evolución - Hitos 2 a 5.md#fase-31-operandos-resultados-y-contexto-extensibles>
[t1t3]: <Requisitos de T1-T3 para las fronteras del hito 3.md>
[manual]: https://riscv.github.io/riscv-unified-db/manual/html/isa/isa_20240411/chapters/v-st-ext.html
