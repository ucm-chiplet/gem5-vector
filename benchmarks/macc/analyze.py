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

"""Puertos del VRF y dependencias de macc a partir de las trazas.

Lee ``trace.out`` (flags ``VectorTimeline`` y ``VrfArbitration``) y el
desensamblado, y escribe ``macc-analysis.json`` con:

- ``denied_cycles_by_port``: ciclos en que un candidato de cada puerto no
  fue concedido, sumando las lanes. ``AluC`` y ``FpuC`` son los flujos
  del acumulador (vd previo) de la fase 3.1-B.
- Lecturas y escrituras comprobadas con las reglas RAW y WAR por palabra
  de ``common/vector_trace.py``. Incluyen el acumulador: cada vmacc lee
  su vd después de que lo escriba su productor (la carga o la
  multiplicación-acumulación anterior), y nadie sobrescribe una fuente
  antes de que la lea su lector.

Sólo las reglas por palabra devuelven errores.

Uso directo:
    analyze.py RUN_DIR BINARIO.disasm
"""

import collections
import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "common"))

import vector_trace  # noqa: E402


def analyse(run_dir, disasm):
    """Devuelve (errores, resumen) de la ejecución."""
    insns = vector_trace.disassembly(disasm)
    cmds, accesses, denials = vector_trace.traces(Path(run_dir) / "trace.out")
    _, _, incomplete, checks, errors = vector_trace.check_dependencies(
        cmds, insns, accesses
    )
    errors = [f"comando {cid} sin inicio o fin" for cid in incomplete] + errors
    if not checks["consumer_word_reads_checked"]:
        errors.append("la regla por palabra no comprobó ninguna lectura")
    by_port = collections.Counter()
    for (_, port), cycles in denials.items():
        by_port[port] += cycles
    summary = {
        "range_chaining": vector_trace.chaining_enabled(run_dir),
        "range_war": vector_trace.war_enabled(run_dir),
        "commands": len(cmds),
        **checks,
        "denied_cycles_by_port": dict(sorted(by_port.items())),
    }
    return errors, summary


def check(run_dir, binary):
    """Comprobación para Benchmark.offload_run_checks de vpu_bench."""
    errors, summary = analyse(run_dir, Path(str(binary) + ".disasm"))
    summary["errors"] = errors
    (Path(run_dir) / "macc-analysis.json").write_text(
        json.dumps(summary, indent=2, ensure_ascii=False) + "\n"
    )
    return errors


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    errors, summary = analyse(sys.argv[1], sys.argv[2])
    for key, value in summary.items():
        print(f"{key}: {value}")
    for error in errors:
        print(f"ERROR: {error}")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
