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

"""Cadena productor-consumidor (fase 3.3-A del hito 3): compila y ejecuta.

Cada tira carga a y b, ejecuta un productor (vmul.vv o vfmul.vv) y un
consumidor que lee su resultado (vadd.vv o vfadd.vv), y guarda ambos.
Compila con make check, simula offload (VPU) y native (RVV de Minor) y
contrasta sus huellas. En offload activa las trazas VectorTimeline y
VrfArbitration; analyze.py exige que cada lectura de un consumidor siga
a la escritura de su productor en esa palabra y escribe las métricas de
la cadena en offload/chaining-analysis.json. La ventana de Minor sube a
4 para que la cadena llegue entera a la VPU, y se habilitan m4 y m8.

El chaining por rangos está desactivado por defecto en la VPU; se activa
con --config-arg=--vpu-range-chaining. sweep.py compara ambos casos con
varias configuraciones. Resultados en results/<fecha UTC>/.

Uso:
  python3 benchmarks/chaining/run.py                     # int, m1
  python3 benchmarks/chaining/run.py --variant fp --lmul 8 \\
      --config-arg=--vpu-range-chaining
  python3 benchmarks/chaining/run.py --dependent 0      # control
  python3 benchmarks/chaining/run.py --variant war --lmul 4 \\
      --config-arg=--vpu-range-war
"""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "common"))
sys.path.insert(0, str(Path(__file__).resolve().parent))

import analyze  # noqa: E402
import vpu_bench  # noqa: E402
from vpu_bench import (  # noqa: E402
    ENGINE,
    Benchmark,
    BuildOption,
)

BENCHMARK = Benchmark(
    name="chaining",
    directory=Path(__file__).resolve().parent,
    title="Cadena productor-consumidor",
    roi_description="`runKernel()`",
    options=(
        BuildOption(
            "variant",
            "VARIANT",
            "int",
            "int: vmul->vadd; fp: vfmul->vfadd; mixed: vfmul->vadd; "
            "war: vdiv->vadd plus a vfadd that overwrites a consumer source",
            choices=("int", "fp", "mixed", "war"),
        ),
        BuildOption(
            "lmul",
            "LMUL",
            1,
            "Register group size: 1, 4 or 8 (default: 1)",
            type=int,
            choices=(1, 4, 8),
        ),
        BuildOption(
            "dependent",
            "DEPENDENT",
            1,
            "1: consumer reads the producer; 0: same mix without RAW",
            type=int,
            choices=(0, 1),
        ),
        BuildOption(
            "elements",
            "ELEMENTS",
            1024,
            "Elements per array (default: 1024)",
            type=int,
            positive=True,
        ),
    ),
    build_dir=lambda args: (
        f"build/{args.variant}-m{args.lmul}-d{args.dependent}"
        f"-n{args.elements}"
    ),
    binary_name="chaining",
    config_args=(
        "--minor-vector-window=4",
        "--vpu-set=supported_lmuls=0,2,3",
    ),
    gem5_args=(
        "--debug-flags=VectorTimeline,VrfArbitration",
        "--debug-file=trace.out",
    ),
    summary_metrics=(
        ("Inicios encadenados", ENGINE + "sequencer.chainedStarts"),
        ("Inicios con WAR por rangos", ENGINE + "sequencer.rangeWarStarts"),
        ("Espera por RAW (ticks)", ENGINE + "sequencer.rawWaitTicks"),
        ("Espera por WAR (ticks)", ENGINE + "sequencer.warWaitTicks"),
        (
            "Espera de escritura por WAR (ciclos)",
            ENGINE + "lane*.*Class.rangeWriteWaitCycles",
        ),
        (
            "Espera por dependencias (ticks)",
            ENGINE + "sequencer.hazardWaitTicks",
        ),
        (
            "Espera de lectura por rango (ciclos, ALU)",
            ENGINE + "lane*.aluClass.rangeWaitCycles",
        ),
        (
            "Espera de lectura por rango (ciclos, FPU)",
            ENGINE + "lane*.fpuClass.rangeWaitCycles",
        ),
        ("Espera de VRF (ticks)", ENGINE + "lrf*.grantWaitTicks"),
    ),
    sweep_metrics=(
        ("Inicios encadenados", ENGINE + "sequencer.chainedStarts"),
        ("Espera por RAW", ENGINE + "sequencer.rawWaitTicks"),
        ("Espera por rango ALU", ENGINE + "lane*.aluClass.rangeWaitCycles"),
        ("Espera por rango FPU", ENGINE + "lane*.fpuClass.rangeWaitCycles"),
        ("Espera por WAR", ENGINE + "sequencer.warWaitTicks"),
        (
            "Escritura retenida por WAR",
            ENGINE + "lane*.*Class.rangeWriteWaitCycles",
        ),
    ),
    offload_checks=(
        vpu_bench.require_nonzero("sequencer.arithmeticCommands"),
    ),
    offload_run_checks=(analyze.check,),
)

if __name__ == "__main__":
    sys.exit(vpu_bench.run_main(BENCHMARK, __doc__))
