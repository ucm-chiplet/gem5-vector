# Fase 3.2-D: contrato del retorno escalar

Cuarto paquete de la fase 3.2 del [plan de evolución][plan-32]. El plan
pide aquí «preparar el retorno escalar con aceptación, finalización y
retirada por identidad». La propuesta aprobada el 23 de noviembre de 2026
lo deja **sólo documentado**: no hay en el hito 3 ninguna operación que
produzca un escalar, y una ruta compilada sin productor no podría
ejecutarse ni comprobarse.

Estado: contrato documentado. No cambia código. La activación corresponde
a la fase que incorpore la primera instrucción productora: `vmv.x.s` y
`vfmv.f.s` en los hitos 4–5, `vcpop.m` y `vfirst.m` en el 5 (véase la
[3.1-D](<Fase 3.1-D - Esquema de contratos.md>)).

## Por qué un contrato propio

Un resultado escalar es el único efecto de la VPU que escribe un registro
de la CPU. Esto plantea tres problemas:

- **Retirada temprana:** rompe la retirada al aceptar decidida para la 3.5
  (como CVA6 con Ara), porque los consumidores escalares necesitan el
  valor.
- **Rango vacío:** con `vstart>=vl` o `vl=0` la instrucción sigue
  escribiendo el registro, cuando hoy el secuenciador cierra esos
  comandos sin tarea.
- **Productor colectivo:** en `vcpop.m` y `vfirst.m` el valor reúne
  contribuciones de todas las lanes (3.6).

Este documento fija quién produce, transporta, valida y publica el valor.
Así ninguna fase posterior tiene que inventar un mecanismo global nuevo,
como exige el cierre del hito 3.

Atiende O2 (frontera CPU–VPU con recursos y dependencias explícitos) y O6
(qué evidencia acreditará la activación).

## Referencia normativa

RVV 1.0, [manual oficial, edición 20240411][rvv]. Citas tomadas el 23 de
noviembre de 2026:

| Regla | Texto | Sección | Estado |
| --- | --- | --- | --- |
| Escritura con rango vacío | «Instructions that write an `x` register or `f` register do so even when `vstart` ≥ `vl`, including when `vl`=0» | *Prestart, Active, Inactive, Body, and Tail Element Definitions* | Verificada |
| `vmv.x.s` | «copies a single SEW-wide element from index 0 of the source vector register to a destination integer register» | *Integer Scalar Move Instructions* | Verificada |
| `vmv.x.s`, SEW > XLEN | «the least-significant XLEN bits are transferred and the upper SEW-XLEN bits are ignored» | Ídem | Verificada |
| `vmv.x.s`, SEW < XLEN | «the value is sign-extended to XLEN bits» | Ídem | Verificada |
| `vmv.x.s` con rango vacío | «performs its operation even if `vstart` ≥ `vl` or `vl`=0» | Ídem | Verificada |
| `vmv.x.s` enmascarada | «The encodings corresponding to the masked versions (`vm=0`) … are reserved» | Ídem | Verificada |
| `vfmv.f.s` | Copia el elemento 0 a un registro `f`, también con rango vacío; versión enmascarada reservada | *Floating-Point Scalar Move Instructions* | Verificada |
| NaN-boxing en `vfmv.f.s` | Si FLEN > SEW, el valor se escribe NaN-boxed; SEW > FLEN es reservado | *Vector Arithmetic Instruction encoding* (formas OPFVF); regla específica de `vfmv.f.s` | Pendiente de cita textual |
| `vcpop.m` | Cuenta los elementos activos de la máscara fuente con valor 1; con `vl=0` escribe 0; `vstart≠0` es instrucción ilegal; los traps se informan con `vstart=0` | *Vector count population in mask* | Pendiente de cita textual |
| `vfirst.m` | Índice del primer elemento activo con valor 1, o −1; `vstart≠0` es instrucción ilegal | *vfirst find-first-set mask bit* | Pendiente de cita textual |

La fase que active cada instrucción debe registrar el texto pendiente
antes de implementarla.

## Contrato por etapa

### 1. Decodificación y comando (Minor)

- **Captura del destino:** Minor decodifica el registro destino `rd` y su
  clase (`x` o `f`) y los guarda en el comando como `ScalarDestination`
  (3.1-D). La VPU no decodifica ni elige el registro.
- **Formas reservadas:** las formas enmascaradas de `vmv.x.s` y
  `vfmv.f.s` se rechazan en la admisión con `InvalidRegisterGroup` o
  `InvalidPayload`, y Minor eleva instrucción ilegal, igual que el
  solapamiento con `v0` de la 3.2-A.
- **`vstart≠0` en `vcpop.m` y `vfirst.m`:**
  - es una instrucción ilegal y la detecta la admisión, antes de enviar
    nada;
  - no es un fault de la VPU ni se convierte en `finalVstart`;
  - los traps de estas instrucciones se informan con `vstart=0`.
- **Payload:** cada familia aporta su forma de comando, sin campos
  opcionales en `ArithmeticCommand`:
  - una forma «sin segundo operando» o un payload de movimiento escalar
    para `vmv.x.s` y `vfmv.f.s`;
  - un payload de reducción de máscara para `vcpop.m` y `vfirst.m`.
- **Operandos:** `describeOperands` añade el destino escalar y las fuentes
  vectoriales. La máscara, si existe, es un `Predicate` como en 3.2-A.

### 2. Dependencias en Minor

- gem5 declara `rd` como destino de estas instrucciones
  (`arch/riscv/isa/decoder.isa`).
- El scoreboard de Minor lo reserva al emitir y lo libera al retirar el
  offload (`Execute::commitInst`, `clearInstDests`). Un consumidor escalar
  espera, por tanto, hasta la retirada sin otro mecanismo.
- Una instrucción con resultado escalar **no se retira al ser aceptada**
  (decisión del 13 de noviembre de 2026). En la ventana de la 3.5 es un
  punto de sincronización para la parte escalar: los comandos vectoriales
  posteriores pueden seguir avanzando si no leen `rd`.

### 3. Secuenciador y rango vacío

- **Con rango vacío también se crea tarea.** Hoy `vstart>=vl` cierra el
  comando con una finalización sintética, sin tarea. Para un comando con
  `ScalarDestination` no se puede: se crea igualmente la tarea que produce
  el valor:
  - `vmv.x.s` y `vfmv.f.s` leen el elemento 0 aunque `vl=0`;
  - `vcpop.m` escribe 0 y `vfirst.m` escribe −1 sin leer la máscara.
- **Tarea vectorial vacía:** no escribe ningún registro vectorial, así que
  no registra palabras en la disponibilidad por rangos ni reserva destino
  vectorial en el scoreboard.
- **Fuentes:** sí se reservan (RAW sobre `vs2` y sobre `v0`).

### 4. Productor y transporte dentro de la VPU

- **Movimientos (`vmv.x.s`, `vfmv.f.s`):** el productor es la lane que
  posee la palabra del elemento 0 según el `AddressMapper`, no un índice
  fijo de lane. Basta una lectura del VRF.
- **Reducciones de máscara (`vcpop.m`, `vfirst.m`):** el productor es un
  trabajo colectivo (3.6). Cada lane o clúster aporta su recuento o su
  primer índice y la combinación se hace en el estado colectivo, no en un
  punto central fijo (requisito de T1–T3). `vfirst.m` combina por mínimo
  índice y `vcpop.m` por suma.
- **Finalización interna:** la unidad devuelve el valor en su
  `UnitCompletion`, que se amplía con un `std::optional<RegVal>` del valor
  ya adaptado. Es la única finalización de la tarea; no hay mensajes
  escalares sueltos ni por fragmento.
- **Adaptación del valor**, hecha por el productor:

  | Caso | Adaptación |
  | --- | --- |
  | `x`, SEW < XLEN | Extensión de signo |
  | `x`, SEW > XLEN | Truncado a XLEN |
  | `f`, FLEN > SEW | NaN-boxing |
  | `f`, SEW > FLEN | Reservado; lo rechaza la admisión |

  `ScalarResult::value` llega listo para escribirse (contrato de la 3.1-D).
- **Paso a la CPU:** el secuenciador copia el valor a
  `VectorCompletion::scalarResult` y repite `destination` y
  `registerClass` desde el comando. La VPU no los recibe de la unidad.

### 5. Validación en la frontera (`CpuVectorInterface::completed`)

Sustituye el rechazo actual de `scalarResult` por estas reglas:

- `scalarResult` existe si y sólo si el comando tiene `ScalarDestination`
  y el estado es `Success`.
- `destination` y `registerClass` coinciden con los del comando conservado
  por `CommandKey`.
- Con `MemoryFault`, `IllegalInstruction` o `Cancelled` no hay valor y
  `rd` no se escribe.
- Ningún comando sin destino escalar puede traer valor.

### 6. Publicación en Minor (retirada)

- **Punto de escritura:** en la fase `Completed`, en el mismo punto seguro
  donde se aplican `fflags`, `vstart` y `mstatus.vs`, Minor escribe `rd`
  con `thread->setReg` según la clase (`IntRegClass` o `FloatRegClass`).
- **Estado FP:** si escribe un registro `f`, marca `mstatus.fs = DIRTY`.
- **Orden respecto al scoreboard:** la escritura va antes de liberar el
  scoreboard (`clearInstDests`).
- **Callbacks:** un callback de la VPU nunca escribe registros CPU;
  `completed()` sólo guarda la finalización.
- **Retirada en orden:** el registro nunca se escribe antes de que se
  retiren las instrucciones anteriores.

### 7. Faults, interrupciones, squash y drain

- **Sin especulación:** Minor no despacha comandos por caminos
  especulativos, así que un comando con resultado escalar no se anula
  después de enviarse. Si llegara a cancelarse, no se escribe `rd`.
- **Drain:** espera la finalización como cualquier comando aceptado.
- **Interrupciones:** se toman en el límite de instrucción. Una
  instrucción con resultado escalar no se retira, y no escribe `rd`, hasta
  su finalización.
- **Faults:** `vcpop.m` y `vfirst.m` no acceden a memoria. `vmv.x.s` y
  `vfmv.f.s` tampoco. Sólo pueden fallar como instrucción ilegal, en la
  admisión.

## Recursos y temporización

El recorrido del valor (lane o colectivo → secuenciador → CPU) es un
parámetro del modelo, no una latencia de RVV. Cuando se active, se medirá
por separado:

- el tiempo hasta la finalización;
- la espera de los consumidores escalares en el scoreboard de Minor;
- en `vcpop.m` y `vfirst.m`, el coste del colectivo.

En Ara el resultado vuelve a CVA6 por la respuesta del dispatcher; no se
copia su latencia.

## Cambios previstos al activar la primera productora

Sólo enumera puntos de sustitución; cada fase concretará su propuesta.

| Módulo | Cambio |
| --- | --- |
| `src/cpu/minor/decode.cc`, `vector_types.hh` | Decodificar la familia y su `rd`/clase |
| `src/cpu/minor/execute.cc` | No retirar al aceptar; escribir `rd` en `Completed`; FS dirty |
| `interface/vector_command.hh`, `common/operation_traits.*` | Payload de la familia y `ScalarDestination` en `describeOperands` |
| `common/vector_support.cc` | Formas reservadas y `vstart≠0` ilegal |
| `frontend/ara_sequencer.cc` | Tarea también con rango vacío; copia del valor a `VectorCompletion` |
| `common/unit_completion.hh` | Valor escalar opcional en `UnitCompletion` |
| Lane o unidad colectiva (3.6) | Producción y adaptación del valor |
| `interface/cpu_vector_interface.cc` | Validación de la sección 5 |

## Evidencia sugerida para la activación

No se crean pruebas en este paquete. Al activar cada instrucción se
propone comprobar:

- **`vmv.x.s`:** SEW 8–64 con extensión de signo, y `vl=0` escribiendo
  igualmente `rd`.
- **`vfmv.f.s`:** NaN-boxing con FP32 y FLEN=64.
- **`vcpop.m` y `vfirst.m`:** con y sin máscara, con `vl=0`, y
  `vstart≠0` elevando instrucción ilegal.
- **Dependencias:** un consumidor escalar inmediato espera a la retirada
  y lee el valor correcto, mientras otro comando vectorial independiente
  sigue progresando.
- **Faults:** ningún `rd` escrito ante un fault de un comando anterior.

[plan-32]: <../Plan de evolución - Hitos 2 a 5.md#fase-32-predicación-y-escrituras-parciales>
[rvv]: https://riscv.github.io/riscv-unified-db/manual/html/isa/isa_20240411/chapters/v-st-ext.html
