# Instrucciones enmascaradas

Micro-kernel de instrucciones con `v0.t` y la política `tu, mu`, con SEW 32
y LMUL m1 y m4. Cubre dos pendientes:
- los casos enmascarados de la regresión, del [cierre del hito 3][cierre3];
- las slides enmascaradas, que la [fase 4.0-D][f40d] dejó sin ejecutar.

## Kernel

Para cada LMUL y cada tira, un bloque:

1. carga los bits de máscara de la tira en `v0` (`vle8.v` con SEW 8);
2. precarga todos los destinos con valores «viejos»;
3. ejecuta, todas enmascaradas:
   - `vadd.vv` (ALU);
   - `vmacc.vv` (multiplicación-suma entera);
   - `vslide1up.vx` y `vslide1down.vx` (SlideUnit);
   - `vle32.v` sobre los valores viejos;
   - `vse32.v` sobre un centinela en memoria.

La máscara tiene bytes enteros a cero y a uno y bytes pseudoaleatorios.
`ELEMENTS` (300) supera VLMAX con m1, así que hay varias tiras y la última
es parcial. La verificación escalar reconstruye los límites de cada tira
para las slides.

Referencia: RVV 1.0, edición 20240411, *Vector Masking*. Con `mu`, los
elementos inactivos conservan el valor del destino, y un store enmascarado
no escribe los bytes de los elementos inactivos.

## Uso

```bash
python3 benchmarks/masked/run.py --help
python3 benchmarks/masked/run.py                  # ambos modos
python3 benchmarks/masked/run.py --elements 100 -v
make -C benchmarks/masked help
```

- **Opciones fijas:** en offload, `run.py` añade siempre `--vpu-set
  supported_sews=8,16,32,64` y `supported_lmuls=0,2`, para el `vle8.v` de
  la máscara y para m4 con `--profile hito2`.
- **Comprobación en offload:** la unidad de máscara tiene que haber leído
  `v0` (`mask.v0Reads`).

[cierre3]: <../../documentacion/hito3/Cierre del hito 3 - Estado de los criterios.md>
[f40d]: <../../documentacion/hito4/Fase 4.0-D - SlideUnit al ritmo de Ara.md>
