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

"""Multiplicación-acumulación con vd previo (fase 3.1-B): compila y ejecuta.

Ejecuta vmacc.vv/.vx con SEW 8, 16, 32 y 64, vfmacc.vv/.vf en binary32
(también con un escalar mal NaN-boxed, que debe dar la NaN canónica),
una cadena vmul.vv -> vmacc.vv y dos vmacc seguidos sobre el mismo vd
(WAW). Compila con make check, simula offload (VPU) y native (RVV de
Minor) y contrasta sus huellas, que incluyen fflags tras el kernel. El
programa verifica cada elemento contra una referencia escalar y exige NX
y ningún otro flag.

En offload activa las trazas VectorTimeline y VrfArbitration; analyze.py
aplica la regla por palabra a cada dependencia, también la del
acumulador, y cuenta los ciclos denegados por puerto del VRF (AluC y
FpuC leen el acumulador) en offload/macc-analysis.json. Se habilitan
SEW 8 y 64, y la ventana de Minor sube a 4. Resultados en
results/<fecha UTC>/.

Uso:
  python3 benchmarks/macc/run.py
  python3 benchmarks/macc/run.py --config-arg=--vpu-range-chaining
  python3 benchmarks/macc/sweep.py                # colas, puertos, chaining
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
    name="macc",
    directory=Path(__file__).resolve().parent,
    title="Multiplicación-acumulación (vmacc, vfmacc)",
    roi_description="`runKernel()`",
    options=(
        BuildOption(
            "elements",
            "ELEMENTS",
            64,
            "Elements per array (default: 64)",
            type=int,
            positive=True,
        ),
    ),
    build_dir=lambda args: f"build/n{args.elements}",
    binary_name="macc",
    config_args=(
        "--minor-vector-window=4",
        "--vpu-set=supported_sews=8,16,32,64",
    ),
    gem5_args=(
        "--debug-flags=VectorTimeline,VrfArbitration",
        "--debug-file=trace.out",
    ),
    summary_metrics=(
        (
            "Elementos vmacc (ALU)",
            ENGINE + "lane*.alu*.multiplyAddElements",
        ),
        (
            "Elementos vmacc (FPU)",
            ENGINE + "lane*.fpu.integerMultiplyAddElements",
        ),
        (
            "Elementos vfmacc (FPU)",
            ENGINE + "lane*.fpu.multiplyAdd32Elements",
        ),
        ("Inicios encadenados", ENGINE + "sequencer.chainedStarts"),
        ("Espera por RAW (ticks)", ENGINE + "sequencer.rawWaitTicks"),
        ("Espera por WAW (ticks)", ENGINE + "sequencer.wawWaitTicks"),
        (
            "Conflictos de banco (ciclos)",
            ENGINE + "lrf*.conflictWaitCycles::*",
        ),
        ("Espera de puerto (ciclos)", ENGINE + "lrf*.portWaitCycles::*"),
        ("Espera de VRF (ticks)", ENGINE + "lrf*.grantWaitTicks"),
    ),
    sweep_metrics=(
        ("Conflictos de banco", ENGINE + "lrf*.conflictWaitCycles::*"),
        ("Espera de puerto", ENGINE + "lrf*.portWaitCycles::*"),
        ("Espera por RAW", ENGINE + "sequencer.rawWaitTicks"),
        ("Espera por WAW", ENGINE + "sequencer.wawWaitTicks"),
    ),
    default_sweep=(
        {"label": "base", "args": []},
        {
            "label": "q1",
            "args": [
                "--vpu-set=lane.alu.operand_entries_per_source=1",
                "--vpu-set=lane.fpu.operand_entries_per_source=1",
            ],
        },
        {
            "label": "ports2",
            "args": [
                "--vpu-set=bank.read_write_ports=2",
                "--vpu-set=bank.access_entries=2",
            ],
        },
        {"label": "chaining", "args": ["--vpu-range-chaining"]},
    ),
    offload_checks=(
        vpu_bench.require_nonzero("lane*.fpu.multiplyAdd32Elements"),
        # vmacc va a la ALU (hito 2) o a la FPU, como la VMFPU de Ara
        # (integer_multiply_unit, por defecto desde la fase 3.8).
        vpu_bench.require_any_nonzero(
            "vmacc",
            "lane*.alu*.multiplyAddElements",
            "lane*.fpu.integerMultiplyAddElements",
        ),
    ),
    offload_run_checks=(analyze.check,),
)

if __name__ == "__main__":
    sys.exit(vpu_bench.run_main(BENCHMARK, __doc__))
