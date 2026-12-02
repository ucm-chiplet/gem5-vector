# Fase 4.0-A: comprobación de direcciones al inicio

Primer paquete de la [fase 4.0][plan-40]. La propuesta se aprobó el 2 de
diciembre de 2026. La 4.0 se divide en cinco paquetes, en el orden que
dio el [contraste pareado con Ara][pareado]:

| Paquete | Cambio |
| --- | --- |
| **4.0-A** | Comprobación de direcciones al inicio del acceso (este documento) |
| 4.0-B | Memoria de la VPU en ráfagas |
| 4.0-C | Ruta de memoria propia de la VPU, de 4·lanes B/ciclo |
| 4.0-D | SlideUnit a 7 + 2 ciclos por palabra |
| 4.0-E | Ajuste de la latencia fija y eje de latencia en Ara |

Estado: **implementado y medido; cerrado como paso intermedio.** El
mecanismo es correcto y quita la espera por la barrera de seguridad allí
donde era el límite, pero por sí solo no acerca las razones pareadas al
criterio de la 4.0. El parámetro sigue desactivado por defecto hasta que
la 4.0 completa pase el criterio.

## Problema

Con `memory_compute_overlap` (fase 3.5-A), una instrucción que no es de
memoria no empieza mientras alguna memoria anterior pueda fallar por
traducción: es la barrera de seguridad (`faultGate` del sequencer). La
VLSU sólo avisaba de que las direcciones de una carga o un store no
podían fallar (`recvAddressesChecked`) cuando había planificado todos sus
bloques y los últimos estaban traducidos. Con 4 bloques de 64 B en vuelo,
en una carga de 4 KiB el aviso llegaba casi al final, y la `vfmacc` de
AXPY no podía encadenarse con sus cargas: en la campaña pareada esa
espera ocupaba alrededor del 60 % del ROI.

El addrgen de Ara comprueba las páginas de una instrucción antes de
generar sus ráfagas, así que la aritmética posterior puede empezar en
cuanto se sabe que no habrá excepción.

## Diseño

Parámetro `vlsu.early_address_check` (`memory_early_address_check` en
`VectorEngine`), desactivado por defecto; se activa con
`--vpu-set=vlsu.early_address_check=true`.

1. **Prueba al aceptar la tarea.** Al aceptar una tarea unit-stride no
   cancelada, `AraVLSU` calcula las páginas de todo su rango activo
   `[vstart, vl)`, con las mismas direcciones que `planMemoryBlock`, y
   envía un `AddressProbe` al backend: un tramo virtual por página.
2. **Traducción de prueba.** `VectorMemoryBackend::acceptProbe` traduce
   cada tramo con la MMU del contexto, en el mismo cupo de una traducción
   por evento que los bloques y con prioridad sobre ellos. No crea
   paquetes ni registra faults. Al terminar avisa a la VLSU con
   `notifyProbe(TaskKey, clean)`, dentro de la respuesta de la MMU, como
   `notifyTranslated`.
3. **Prueba limpia.** `addressesReady` es cierto aunque falten bloques por
   planificar, y el aviso sale al sequencer como antes: una vez, en orden
   de inicio y antes del `completed`.
4. **Prueba con fault.** El resultado se descarta y la tarea sigue el
   camino de la 3.5-A, que encuentra el fault en el elemento exacto. Con
   predicación la prueba incluye páginas de elementos inactivos; si alguna
   falla, también se vuelve a ese camino. La prueba **nunca crea un fault
   ni cambia `vstart`**: sólo puede adelantar el aviso cuando no hay fault.
5. **Bloques.** Cada bloque se sigue traduciendo por fragmento, porque
   necesita su dirección física. En SE la tabla de páginas sólo crece
   mientras la tarea está en vuelo, así que un bloque no puede fallar por
   traducción después de una prueba limpia.
6. **Fin de la tarea.** Una tarea no termina con su prueba pendiente, así
   que nunca llega un resultado de una tarea desconocida.

No cambian `VectorCommand`, el sequencer, Minor ni el protocolo de
`addressesChecked`. Los accesos strided e indexed no se prueban todavía;
la prueba se ampliará cuando entren en la 4.5.

Estadísticas nuevas:

| Estadística | Significado |
| --- | --- |
| `vlsu.earlyAddressChecks` | Tareas cuya prueba pasó |
| `vlsu.earlyAddressCheckFallbacks` | Tareas cuya prueba encontró un fault y volvieron al camino anterior |
| `vlsu.earlyAddressCheckTicks` | Ticks desde la aceptación hasta la prueba limpia, sumados |
| `memory.probeRequests` | Pruebas recibidas por el backend |
| `memory.probeTranslations` | Traducciones de página de las pruebas |
| `memory.probeFaults` | Pruebas que encontraron un fault |

## Verificación

- **Regresión del hito 2, desactivado:** los 14 casos pasan con ticks
  idénticos a la regresión del 30 de noviembre de 2026 (`--profile=ara`).
- **Regresión del hito 2, activado**
  (`--config-arg=--vpu-set=vlsu.early_address_check=true`): los 14 casos
  pasan. En `faults` el fault y el `vstart` son los correctos, lo que sólo
  ocurre si la prueba falla y la tarea vuelve al camino anterior; en el
  resto todas las pruebas salen limpias.
- **Campaña pareada:** las variantes gem5 de la campaña del 2 de diciembre
  (Pathfinder tiny y small, AXPY con n = 1024, 8192 y 32768; seis modelos
  de memoria y cinco puntos de lanes y VLEN), desactivado y activado: 240
  ejecuciones sin errores. Desactivado, cada ROI coincide con el de la
  campaña original; todos los checksums coinciden con los de Ara, que no
  se vuelve a ejecutar. Scripts y datos: `Informes/Hito4/2026-12-02_Fase_4.0-A/`
  del espacio de trabajo (`campaign_40a.py`, `analyze_40a.py`,
  `resultados.json`).

## Resultados

ROI con 4 lanes y VLEN 4096, y espera en la barrera de seguridad como
porcentaje del ROI:

| Carga | ROI, desactivado → activado | Espera en la barrera |
| --- | --- | --- |
| Pathfinder tiny | −3,4 % a +0,7 % | 3–4 % → 0,7–0,8 % |
| Pathfinder small | −19 % a −26 % | 14 % → 0,1 % |
| AXPY n = 1024 | −4 % a −20 % | 57–60 % → 15–17 % |
| AXPY n = 8192 | −3 % a −22 % | 59–64 % → 43–57 % |
| AXPY n = 32768 | −2 % a −21 % | 60–65 % → 46–61 % |

Razones Δgem5/ΔAra dentro de [0,8; 1,25] (sin contar VLEN 2048 cuando Ara
apenas cambia, |ΔAra| < 2 %):

| Carga | Desactivado | Activado |
| --- | --- | --- |
| Pathfinder tiny | 4/18 | 2/18 |
| Pathfinder small | 10/21 | 10/21 |
| AXPY n = 1024 | 0/18 | 0/18 |
| AXPY n = 8192 | 1/18 | 0/18 |
| AXPY n = 32768 | 1/18 | 0/18 |

En Pathfinder small la razón del eje de VLEN mejora (de 0,26–0,50 a
0,69–0,98). En el eje de lanes de AXPY empeora: por ejemplo, sin cachés y
con 16 lanes pasa de 0,07 a 0,01.

## Interpretación

- **La barrera era el límite en vectores cortos y en Pathfinder small**, y
  ahí la mejora es directa.
- **En AXPY grande, el límite es el transporte de memoria.** Con n = 8192
  y 4 lanes, ampliando las entradas de tarea de la VLSU de 4 a 16 la espera
  en la barrera cae a 0, pero el ROI no cambia (18 200 → 18 188 ciclos).
  gem5 mueve unos 10,8 B/ciclo; Ara usa sus 16 B/ciclo (12 530 ciclos). Al
  quitar la barrera, todas las configuraciones de lanes chocan con ese
  mismo límite y la sensibilidad a las lanes baja todavía más. Es lo que
  debe resolver la 4.0-B.
- **La espera que queda en AXPY grande** viene de dónde se lanza la prueba:
  al aceptar la tarea en la VLSU. Con 4 entradas, las cargas y el store de
  la tira siguiente esperan a que termine una tarea anterior
  (`vlsu.retries` = 15 837 con n = 8192) y no se prueban hasta entonces. En
  Ara el addrgen comprueba las instrucciones en orden aunque los datos de
  la anterior sigan en vuelo.

## Pendiente

- **Lanzar la prueba al iniciar el comando** en el sequencer, sin depender
  de las entradas de tarea de la VLSU. Toca el sequencer y el contrato de
  `recvAddressesChecked` (que hoy exige la tarea aceptada). Hoy no cambia el
  ROI; se medirá después de la 4.0-B, cuando el transporte deje de ser el
  límite.
- **Valor por defecto:** se decide al cerrar la 4.0, con la campaña pareada
  y la regresión.

[plan-40]: <../Plan de evolución - Hitos 2 a 5.md#fase-40-fidelidad-temporal-frente-a-ara>
[pareado]: <README.md#sensibilidad-pareada-con-ara>
