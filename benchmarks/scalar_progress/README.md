# Progreso escalar con comandos vectoriales pendientes

Micro-kernel del pendiente del [cierre del hito 3][cierre3] (criterios 2, 4
y 7): el mismo trabajo vectorial con su trabajo escalar fuera o entre las
instrucciones vectoriales. Sigue la evidencia que sugiere el
[plan][plan]: una secuencia vectorial consecutiva frente a otra
equivalente intercalada con aritmética escalar y actualización de
punteros.

## Kernel

Por tira (SEW 32, m1):
- **Trabajo vectorial:** `vle32.v` a y b, `vdiv.vv` q = a / b,
  `vadd.vx` r = a + s y dos `vse32.v`.
- **Trabajo escalar:** el escalar de la tira, s = ((s · 31 + 7) ^ k) & 1023,
  y el avance de los cuatro punteros.

| Variante | Dónde va el trabajo escalar |
| --- | --- |
| `consecutive` | s antes de las instrucciones vectoriales, que van seguidas, y los punteros después |
| `interleaved` | s mientras el `vdiv` ejecuta, y lo usa el `vadd.vx` siguiente; cada puntero avanza tras su último uso |

En las dos variantes:
- **Espera por memoria:** tras cada tira, una carga escalar lee el último
  elemento que acaba de guardar `vse32.v`, así que tiene que esperar a ese
  store.
- **Control del bucle:** depende del `vl` de `vsetvli`.
- **Resultado:** las dos variantes producen las mismas salidas.

## Uso

```bash
python3 benchmarks/scalar_progress/run.py --variant consecutive
python3 benchmarks/scalar_progress/run.py --variant interleaved -v
```

- **Comprobación en offload:** si hay retirada al aceptar (perfil `ara`),
  alguna instrucción escalar tiene que haberse retirado con comandos
  vectoriales aún en la VPU (`vectorScalarOverlapInsts`). Con `--profile
  hito2` no se exige.
- **Resumen:** muestra el solapamiento, la ocupación del seguimiento y las
  esperas escalares. La comparación entre variantes se hace con los ciclos
  de ambas.

[cierre3]: <../../documentacion/hito3/Cierre del hito 3 - Estado de los criterios.md>
[plan]: <../../documentacion/Plan de evolución - Hitos 2 a 5.md#progreso-escalar-con-comandos-vectoriales-pendientes>
