# Copyright (c) 2026 Félix Garcia Narocki (UCM)
# All rights reserved.
#
# Redistribution and use in source and binary forms, with or without
# modification, are permitted provided that the following conditions are
# met: redistributions of source code must retain the above copyright
# notice, this list of conditions and the following disclaimer;
# redistributions in binary form must reproduce the above copyright
# notice, this list of conditions and the following disclaimer in the
# documentation and/or other materials provided with the distribution;
# neither the name of the copyright holders nor the names of its
# contributors may be used to endorse or promote products derived from
# this software without specific prior written permission.
#
# THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
# "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
# LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
# A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
# OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
# SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
# LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
# DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
# THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
# (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
# OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

"""Riesgos con memoria y slides: compila y ejecuta en gem5.

Pendiente del hito 3 (WAW con memoria y slides) y huecos de las fases
4.0-D y 4.0-D2. Con SEW 32 y m1 ejecuta, por tira:
- WAW carga→ALU, ALU→carga, slide→ALU y ALU (vdiv)→slide;
- vslide1down.vx con vd = vs2;
- un store cuyo dato sale de un vdiv seguido de una carga de las mismas
  direcciones (con stores por beats, el store sale antes que su dato);
- dos stores a las mismas direcciones (WAW en memoria).
Compila con make check, simula offload (VPU) y native (RVV de Minor) y
contrasta sus huellas; la verificación escalar comprueba que gana siempre
el escritor más joven. El resumen muestra las esperas WAW, las de orden de
memoria y los stores adelantados. Resultados en results/<fecha UTC>/.

Uso:
  python3 benchmarks/hazards/run.py                      # ambos modos
  python3 benchmarks/hazards/run.py --elements 100 -v    # salida detallada
"""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "common"))

import vpu_bench  # noqa: E402
from vpu_bench import (  # noqa: E402
    ENGINE,
    Benchmark,
    BuildOption,
)

BENCHMARK = Benchmark(
    name="hazards",
    directory=Path(__file__).resolve().parent,
    title="Riesgos con memoria y slides",
    roi_description="`runKernel()`",
    options=(
        BuildOption(
            "elements",
            "ELEMENTS",
            300,
            "Elements; above VLMAX, so the last strip is partial "
            "(default: 300)",
            type=int,
            positive=True,
        ),
    ),
    build_dir=lambda args: f"build/n{args.elements}",
    binary_name="hazards",
    summary_metrics=(
        ("Espera WAW (ticks)", ENGINE + "sequencer.wawWaitTicks"),
        ("WAW por rangos", ENGINE + "sequencer.rangeWawStarts"),
        ("Esperas de orden de memoria", ENGINE + "memory.orderWaits"),
        ("Stores diferidos", ENGINE + "memory.deferredStores"),
        ("Paquetes sin dato", ENGINE + "memory.deferredPackets"),
        ("Stores adelantados", ENGINE + "vlsu.earlyStoreRequests"),
        ("Pasos de la SLDU", ENGINE + "slide.rowSteps"),
    ),
)

if __name__ == "__main__":
    sys.exit(vpu_bench.run_main(BENCHMARK, __doc__))
