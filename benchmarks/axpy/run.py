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

"""Compila y ejecuta AXPY (RiVEC) en gem5 con VPU y con RVV nativo.

Benchmark de cierre del hito 3: ``vfmacc.vf`` binary64 con ``vle64.v`` y
``vse64.v`` (e64, m8). Usa el runner común de
``benchmarks/common/vpu_bench.py``: compila con ``make check`` (que
comprueba los 4 tipos RVV del kernel), simula los modos ``offload`` (VPU)
y ``native`` (RVV de MinorCPU) y contrasta sus huellas, que incluyen
``fflags``. El primer volcado de ``stats.txt`` cubre sólo
``axpy_vector()``. Los resultados se guardan en ``results/<fecha>/``,
ignorado por Git.

Uso:
  python3 benchmarks/axpy/run.py                     # 1024, datos de RiVEC
  python3 benchmarks/axpy/run.py --pattern ramp --elements 4096
  python3 benchmarks/axpy/run.py -v                  # salida detallada
  python3 benchmarks/axpy/run.py --mode offload --config-arg=--profile=hito2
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

BENCHMARK = Benchmark(
    name="axpy",
    directory=Path(__file__).resolve().parent,
    title="AXPY (RiVEC)",
    roi_description="`axpy_vector()`",
    options=(
        BuildOption(
            "elements",
            "ELEMENTS",
            1024,
            "Elements of dx and dy (default: 1024, as RiVEC on Ara)",
            type=int,
            positive=True,
        ),
        BuildOption(
            "pattern",
            "PATTERN",
            "ara",
            "ara: constant data of RiVEC; ramp: different per element",
            choices=("ara", "ramp"),
        ),
    ),
    build_dir=lambda args: f"build/{args.pattern}-n{args.elements}",
    binary_name="axpy",
    # Ya son los valores por defecto desde la fase 3.8; se fijan para que
    # el kernel (e64, m8) también se admita con --profile hito2.
    config_args=(
        "--vpu-set=supported_sews=8,16,32,64",
        "--vpu-set=supported_lmuls=-3,-2,-1,0,1,2,3",
    ),
    summary_metrics=(
        (
            "Elementos vfmacc FP64 (FPU)",
            ENGINE + "lane*.fpu.multiplyAdd64Elements",
        ),
        ("Comandos de load", ENGINE + "sequencer.loadCommands"),
        ("Comandos de store", ENGINE + "sequencer.storeCommands"),
        ("Inicios encadenados", ENGINE + "sequencer.chainedStarts"),
        ("Bloques de memoria (VLSU)", ENGINE + "vlsu.blocks"),
        ("Paquetes físicos de memoria", ENGINE + "memory.packetsSent"),
        ("Esperas por orden de memoria", ENGINE + "memory.orderWaits"),
        (
            "Ciclos con dos o más comandos en la VPU",
            CPU + "vectorMultiActiveCycles",
        ),
        (
            "Instrucciones escalares con comandos retirados en la VPU",
            CPU + "vectorScalarOverlapInsts",
        ),
    ),
    offload_checks=(
        vpu_bench.require_nonzero(
            "lane*.fpu.multiplyAdd64Elements", "vlsu.blocks"
        ),
    ),
)

if __name__ == "__main__":
    sys.exit(vpu_bench.run_main(BENCHMARK, __doc__))
