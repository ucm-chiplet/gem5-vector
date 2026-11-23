# Fase 3.3-B: WAR por rangos entre comandos aritméticos

Segundo paquete de la fase 3.3 del [plan de evolución][plan-33],
aprobado el 16 de noviembre de 2026. Sustituye la espera WAR del
comando lector completo por la espera de cada palabra, entre comandos
aritméticos, con dos políticas de liberación.

Implementado, compilado y ejecutado (véase la comprobación). **Desactivado
por defecto** (`range_war = False`), como `range_chaining` y
`lane_admission = shared`, hasta el cierre de la fase 3.3.

## Comportamiento

Parámetros `range_war` (`--vpu-range-war`) y `range_war_release`
(`--vpu-range-war-release`):

| Riesgo | Lector anterior | Escritor nuevo | Con `range_war` |
| --- | --- | --- | --- |
| WAR | Aritmético | Aritmético | El escritor empieza y espera cada palabra |
| WAR | Slide o memoria, en cualquiera de los dos papeles | — | Conservador (3.6 y 3.4–3.5) |
| WAW | — | — | Conservador en este paquete; WAW por rangos planificado en 3.3-B2 |

| `range_war_release` | La palabra queda libre para el escritor cuando… | Dónde espera el escritor |
| --- | --- | --- |
| `read` (por defecto) | El lector anterior la ha leído. Es el límite que permite RVV. | En su writeback |
| `result` | El lector anterior ha escrito su propio resultado de esos elementos. Es el momento de Ara. | En la lectura de sus operandos |

`range_war` y `range_chaining` son independientes. Las slices de
disponibilidad se crean si está activo cualquiera de los dos.

## Por qué dos políticas

Ara encadena WAR con el mismo mecanismo que RAW
([ara_sequencer.sv:419-424][ara-war]): el escritor sólo puede **leer** su
operando k cuando el lector acaba de **escribir** un resultado
(`stall = hazard & ~vinsn_result_written_q`). La garantía es indirecta y
depende de que todo avance en orden y al mismo ritmo. La documentación de
Ara no explica la elección. Lo más probable es el coste: una tabla por
palabra en hardware necesitaría miles de biestables por lane y muchos
puertos de consulta en el camino crítico del VRF, frente a unos cientos
de bits de contadores; y en Ara la pérdida es sólo la latencia del
pipeline del lector, una vez por instrucción.

En el modelo, la tabla por palabra ya existe (3.3-A) y es correcta con
escrituras desordenadas, widening, clústeres y propietarios que no son
lanes. Por eso se mantiene como mecanismo, y `result` reproduce el momento
de Ara para comparar tiempos con él (O6). La diferencia entre las dos
políticas mide lo que una implementación por ritmo deja de ganar a cambio
de un hardware mucho más barato.

Diferencia con Ara que se conserva: en Ara, un escritor sin operandos
vectoriales (`vmv.v.x`) no se encadena; aquí podría, porque la espera
está en su writeback o en sus lecturas, no en el inicio.

## Diseño

- **Lecturas contadas por acceso** (`WordAvailability`). Un comando que lee
  dos veces la misma palabra (`vadd v0, v4, v4`, o el acumulador de `vmacc`
  sobre una fuente) declara dos lecturas; la palabra sólo queda libre cuando
  se publican las dos. Con la máscara de bytes de la 3.3-A, la primera
  lectura publicada habría liberado las dos. El perfil exige
  `max_bundle_bytes == lane_word_bytes`, así que cada operando lee cada
  palabra una sola vez; publicar de más o cerrar con lecturas pendientes es
  un `panic`.
- **`writable(comando, palabra)`**: ningún comando anterior tiene pendiente
  una lectura ni una escritura de esos bytes. La parte de escrituras no
  actúa hoy, porque el secuenciador bloquea WAW. Es un punto de partida
  para 3.3-B2, no evidencia de que eliminar ese bloqueo baste para resolver
  todas las interacciones de WAW con RAW, WAR y publicación segura.
- **`resultsWritten(comando, palabra)`** (política `result`): cada lector
  anterior de la palabra ya ha escrito su resultado de los mismos
  elementos. Al registrar el comando, cada lectura se asocia a la palabra
  del destino con el mismo desplazamiento en su grupo (mismo EEW en todas
  las operaciones admitidas; widening y narrowing ajustarán esa relación).
- **Lane.** Guarda al admitir el fragmento la palabra de destino. Si al
  llegar el resultado la palabra no es escribible, el writeback queda
  retenido (no se ofrece al LRF), la lane se evalúa cada ciclo y cuenta
  `rangeWriteWaitCycles`. Con `result`, las lecturas de operandos esperan
  además a `resultsWritten`.
- **Secuenciador y scoreboard.** `HazardSet::rangeWar`, análogo a
  `chainedRaw`; contador `rangeWarStarts`. Los comandos aritméticos se
  registran si está activo `range_chaining` o `range_war`.

### Por qué no puede bloquearse

El escritor sólo espera a lectores más antiguos, y un lector nunca espera
a un escritor más joven. En la misma clase, los flujos son en orden: cuando
un fragmento del escritor llega a writeback, las lecturas de los fragmentos
del lector ya se han pedido. Entre clases, con `per_class`, cada una avanza
con sus recursos; con `shared`, todos los fragmentos del lector en la lane
se admitieron antes. Con `result`, el escritor espera a resultados de
comandos anteriores, que tampoco dependen de él.

## Archivos

| Archivo | Cambio |
| --- | --- |
| `vpu/register_file/word_availability.{hh,cc}` | Lecturas por acceso, palabra resultado, `writable` y `resultsWritten` |
| `vpu/lanes/ara_lane.{hh,cc}` | Palabra de destino, writeback retenido, `rangeWriteWaitCycles`, lecturas con la política `result` |
| `frontend/vector_scoreboard.{hh,cc}`, `frontend/ara_sequencer.{hh,cc}` | `rangeWar`, `rangeWarStarts`, registro con cualquiera de los dos mecanismos |
| `common/vpu_parameters.hh`, `vector_engine.cc`, `VectorEngine.py`, `configuration.py`, `configs/example/riscv_vpu.py` | `WarRelease`, `range_war`, `range_war_release` y sus opciones |
| `benchmarks/common/vector_trace.py` | Pares WAR, regla WAR por palabra y `check_dependencies` |
| `benchmarks/dependencies/{check_timeline.py, README.md}` | Reglas WAR por palabra y por comando |
| `benchmarks/chaining/` | Variante `war`, métricas del escritor y barrido con las dos políticas |
| `benchmarks/macc/analyze.py` | Regla WAR |

## Comprobación

El 16 de noviembre de 2026, sobre `7ef119a34c` con las fases 3.3-A, 3.3-A2
y este paquete:

- `scons build/RISCV/gem5.opt` compila sin errores ni warnings nuevos.
- `run_hito2.py -j 6`, 13 de 13 PASS en cinco modos: por defecto;
  `range_war`; `range_war` y chaining; los dos con `per_class`; y lo mismo
  con la política `result`. Por defecto y con sólo `range_war` ningún
  tiempo cambia; con chaining sólo cambia `dependencies`, igual que sin
  este paquete. En `dependencies`, la regla WAR comprueba 168 pares y 624
  escrituras; 14 pares son aritméticos y se relajan, pero ninguno llegaba
  a bloquear el inicio.
- **Prueba negativa.** Con la retención del writeback desactivada a
  propósito (cambio temporal, retirado y recompilado), la regla WAR
  detecta 832 escrituras adelantadas en la variante `war` y el programa
  falla.
- **Pathfinder** con la geometría de Ara (`f33b_banks8_base`,
  `f33b_banks8_perclass`): 512/512 y 12.795 ciclos, igual que con sólo
  chaining. Sus WAR aritméticos ya no bloqueaban; la cabeza sigue
  esperando 1.206.000 ticks por WAW.
- `macc`: la regla WAR se cumple en 277 pares y 1.108 escrituras.

### Micro-kernel `chaining`, variante `war`

`vdiv.vv v24, v8, v16` → `vadd.vv v0, v24, v8` → `vfadd.vv v8, v16, v16`.
El divisor no segmentado hace que el consumidor lea `v8` despacio, y el
escritor, en la FPU, podría escribirlo pronto. Variación del trío
(productor, consumidor y escritor) frente a la misma configuración sin WAR
por rangos, con chaining activado y 1024 elementos:

| Configuración | LMUL 1 `read` | LMUL 1 `result` | LMUL 4 `read` | LMUL 4 `result` | LMUL 8 `read` | LMUL 8 `result` |
| --- | --- | --- | --- | --- | --- | --- |
| Por defecto (`shared`) | −41,3 % | −9,2 % | −3,4 % | −3,4 % | −1,7 % | −1,7 % |
| `per_class` | −55,0 % | −10,1 % | −13,0 % | −8,1 % | −10,0 % | −7,3 % |
| Geometría de Ara | −2,0 % | −2,0 % | −0,5 % | −0,5 % | −0,3 % | −0,3 % |
| Geometría de Ara con `per_class` | −9,3 % | −7,0 % | −7,3 % | −6,7 % | −7,0 % | −6,6 % |

- Con `per_class`, `read` supera siempre a `result`: es lo que se pierde
  liberando las palabras en el momento de Ara. Con m4 y `per_class`, el
  escritor retiene sus writebacks 17.664 ciclos en total con `read` y
  ninguno con `result`, que espera antes, en sus lecturas.
- Con `shared` el escritor entra tarde en la lane (fase 3.3-A2), y las
  dos políticas casi coinciden.
- Todas las ejecuciones pasan con las reglas RAW y WAR por palabra.

## Corrección de una expectativa

La decisión del 13 de noviembre estimaba que WAR por rangos era «lo que
más influye en Pathfinder» (45–65 ciclos por tira frente a 105–120). En la
traza de Pathfinder con la geometría de Ara, sólo 5 de los 26 pares WAR
son entre dos instrucciones aritméticas (`vadd.vv` → `vmin.vv`); 8 tienen
una slide como escritora y 13 una carga. Esa ganancia depende de WAR con
slides (3.6) y con cargas (3.4–3.5). Además, los WAW aritméticos
(`vmin.vv` → `vmin.vv`, 11 pares) superan a los WAR aritméticos.

## Pendiente y fuera de este paquete

- **WAW por rangos, paquete 3.3-B2.** La decisión aprobada el 18 de
  noviembre de 2026 sustituye la revisión opcional por su incorporación
  obligatoria al hito 3: aritmética después de este paquete y antes de
  3.3-C, integración con memoria en 3.5 y con slides en 3.6. Véanse el
  [alcance y los criterios del plan][plan-waw]. Está planificado, no
  implementado ni validado en los resultados de este documento.
  Datos de las ejecuciones anteriores: 160.000 ticks de espera por WAW en
  `macc` (dos `vmacc` sobre el mismo `vd`) y 1.206.000 en el Pathfinder de
  Ara 7×512. El tiny oficial 32×32 con 100 repeticiones medido el 17 de
  noviembre acumula 46.500 ciclos WAW; es otra carga y no se mezclan sus
  unidades ni sus tiempos. `writable` ya incluye la condición de WAW, pero
  la implementación y su comprobación requieren una propuesta específica.
- WAR con slides o memoria (3.6, 3.4–3.5).
- Árbitro del VRF (3.3-C).

[plan-33]: <../Plan de evolución - Hitos 2 a 5.md#fase-33-disponibilidad-por-rangos-y-chaining-aritmético>
[plan-waw]: <../Plan de evolución - Hitos 2 a 5.md#h3-waw-por-rangos>
[ara-war]: <../../../ara/hardware/src/ara_sequencer.sv>
