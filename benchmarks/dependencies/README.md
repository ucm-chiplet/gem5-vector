# Cadenas productor--consumidor

Micro-kernel del criterio 2 del [hito 2][cierre]: un consumidor no lee
resultados que su productor todavía no ha escrito. Sin chaining, eso
significa que no empieza hasta que su productor termina. Cuatro cadenas
RAW entre unidades de latencia distinta, con SEW 32 y m1:

| Cadena | Productor | Consumidor |
| --- | --- | --- |
| FPU → ALU | `vfmul.vv v3, v13, v14` | `vadd.vv v4, v3, v13` |
| Divisor → ALU | `vdiv.vv v5, v1, v2` | `vadd.vv v6, v5, v1` |
| ALU → slide | `vadd.vv v7, v1, v2` | `vslide1down.vx v8, v7, x` |
| Slide → ALU | `vslide1down.vx v9, v1, x` | `vmin.vv v10, v9, v2` |
| Control (independiente) | `vdiv.vv v11, v1, v2` | `vadd.vv v12, v1, v2` |

`vadd.vv v4` suma como enteros los bits del producto FP32 y del operando
FP32: un registro vectorial no tiene tipo. Los divisores nunca son 0.
Con 60 elementos y VLMAX 8 hay 8 tiras, la última parcial.

## Comprobación

En offload, `run.py` activa las trazas `VectorTimeline` (despacho, inicio
en el secuenciador y fin de cada comando) y `VrfArbitration` (cada acceso
concedido a cada banco del VRF, con su palabra y su comando). También sube
la ventana de Minor a 4 (`--minor-vector-window=4`), para que el
consumidor espere en la VPU y no en Minor.
[`check_timeline.py`](check_timeline.py) busca, para cada comando y cada
registro fuente, el último comando anterior que lo escribió, y aplica:

- **Regla por palabra, siempre.** Cada lectura concedida al consumidor
  sobre una palabra del registro es posterior a la última escritura
  concedida al productor sobre esa palabra. Un banco aplica sus accesos
  en orden de concesión, así que el consumidor lee el valor nuevo. Es una
  comprobación independiente del mecanismo que lo consigue.
- **Regla por comando.** El consumidor se inicia en el mismo tick o
  después de que el productor complete. Sin chaining se exige a todas las
  dependencias RAW, también las de cargas y stores. Con chaining por
  rangos (`--config-arg=--vpu-range-chaining`, fase 3.3-A del hito 3;
  se detecta en el `config.ini` de la ejecución) sólo a las que tienen
  una slide, una carga o un store, que siguen siendo conservadoras.
- **WAR**, con las reglas simétricas: por palabra, siempre, cada
  escritura concedida a un escritor es posterior a la última lectura
  concedida a un lector anterior sobre esa palabra; por comando, el
  escritor no empieza antes de que termine el lector, salvo con WAR por
  rangos (`--config-arg=--vpu-range-war`, fase 3.3-B) entre dos
  instrucciones aritméticas.
- Exige que aparezcan las cuatro cadenas de la tabla.

Controles, para que no ver una violación sea concluyente:

- Alguna `vadd.vv` de control se inicia antes de que termine su
  `vdiv.vv`: la traza muestra solapamiento cuando las dependencias lo
  permiten.
- La regla por palabra comprueba al menos una lectura.
- Con chaining, alguna cadena aritmética empieza antes de que termine su
  productor.

El resultado queda en `results/<fecha>/offload/timeline-check.txt`. El
script también se puede usar por separado:

```bash
python3 benchmarks/dependencies/check_timeline.py RUN_DIR BINARIO.disasm
```

Las slides no entran en la ventana de Minor (matiz 2 de la
[revisión de extremo a extremo][revision]): en las cadenas con slide,
Minor también serializa. La comprobación sigue siendo válida, porque mide
el inicio en el secuenciador.

## Uso

```bash
python3 benchmarks/dependencies/run.py --help
python3 benchmarks/dependencies/run.py             # ambos modos
python3 benchmarks/dependencies/run.py --elements 100 -v
python3 benchmarks/dependencies/run.py --config-arg=--vpu-range-chaining
```

En offload exige además productos FP32, divisiones, mínimos y slides en
la VPU.

[cierre]: <../../documentacion/hito2/Hito 2 - Concurrencia, FPU, anchos e interconexión.md#153-criterios-de-cierre-del-hito>
[revision]: <../../documentacion/hito2/Revisión de extremo a extremo - Minor y VPU.md>
