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

"""Progreso escalar con comandos vectoriales pendientes: compila y ejecuta.

Pendiente del hito 3 (criterios 2, 4 y 7). El mismo trabajo vectorial por
tira (vle32 a y b, vdiv.vv, vadd.vx con un escalar calculado en la tira y
dos vse32) con su trabajo escalar (el escalar de la tira y el avance de
cuatro punteros) en dos variantes:
- consecutive: el escalar antes y los punteros después de las
  instrucciones vectoriales, que van seguidas;
- interleaved: el escalar se calcula mientras el vdiv ejecuta y lo usa el
  vadd.vx siguiente; cada puntero avanza tras su último uso.
Tras cada tira, una carga escalar lee el último elemento guardado por
vse32.v (espera por memoria vectorial) y el control del bucle depende del
vl. Compila con make check, simula offload (VPU) y native (RVV de Minor) y
contrasta sus huellas. Con retirada al aceptar (perfil ara) exige en
offload instrucciones escalares retiradas con comandos vectoriales aún en
la VPU (vectorScalarOverlapInsts). Resultados en results/<fecha UTC>/.

Uso:
  python3 benchmarks/scalar_progress/run.py --variant interleaved
  python3 benchmarks/scalar_progress/run.py --elements 256 -v
"""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "common"))

import vpu_bench  # noqa: E402
from vpu_bench import (  # noqa: E402
    CPU,
    ENGINE,
    Benchmark,
    BuildOption,
)


def require_scalar_overlap(stats):
    """Con retirada al aceptar, el escalar debe progresar con la VPU activa.

    Con --profile hito2 (retirada al completar) no se exige.
    """
    if not vpu_bench.metric(stats, CPU + "vectorRetiredOnAccept"):
        return []
    if vpu_bench.metric(stats, CPU + "vectorScalarOverlapInsts"):
        return []
    return [
        "vectorScalarOverlapInsts vale 0: ninguna instrucción escalar se "
        "retiró con comandos vectoriales retirados aún en la VPU"
    ]


BENCHMARK = Benchmark(
    name="scalar_progress",
    directory=Path(__file__).resolve().parent,
    title="Progreso escalar con comandos vectoriales pendientes",
    roi_description="`runKernel()`",
    options=(
        BuildOption(
            "variant",
            "VARIANT",
            "consecutive",
            "consecutive: scalar work around the vector instructions; "
            "interleaved: between them",
            choices=("consecutive", "interleaved"),
        ),
        BuildOption(
            "elements",
            "ELEMENTS",
            1024,
            "Elements (default: 1024)",
            type=int,
            positive=True,
        ),
    ),
    build_dir=lambda args: f"build/{args.variant}-n{args.elements}",
    binary_name="scalar_progress",
    summary_metrics=(
        (
            "Escalares retiradas con la VPU activa",
            CPU + "vectorScalarOverlapInsts",
        ),
        ("Retiradas al aceptar", CPU + "vectorRetiredOnAccept"),
        (
            "Retiradas al comprobar direcciones",
            CPU + "vectorRetiredOnAddressCheck",
        ),
        (
            "Ciclos con retirados en la VPU",
            CPU + "vectorRetiredPendingCycles",
        ),
        (
            "Esperas escalares por memoria vectorial",
            CPU + "vectorScalarMemoryWaits",
        ),
        (
            "Esperas escalares de sincronización",
            CPU + "vectorScalarSyncWaits",
        ),
        ("Seguimiento lleno", CPU + "vectorRetiredTrackerFull"),
        (
            "Bloqueos de ventana Minor: capacidad",
            CPU + "vectorBlockedCapacity",
        ),
        (
            "Espera por dependencias (ticks)",
            ENGINE + "sequencer.hazardWaitTicks",
        ),
    ),
    offload_checks=(require_scalar_overlap,),
)

if __name__ == "__main__":
    sys.exit(vpu_bench.run_main(BENCHMARK, __doc__))
