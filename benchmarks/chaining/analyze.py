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

"""Métricas de la cadena productor-consumidor a partir de las trazas.

Lee ``trace.out`` (flags ``VectorTimeline`` y ``VrfArbitration``) y el
desensamblado. Empareja en cada tira el productor (``vmul.vv`` o
``vfmul.vv``) con la instrucción aritmética siguiente, el consumidor, y
calcula, en ticks:

- ``start_gap``: inicio del consumidor menos inicio del productor.
- ``overlap``: tiempo en que ambos están activos a la vez.
- ``first_result``: primera escritura concedida al consumidor menos su
  inicio (tiempo hasta el primer resultado).
- ``pair_span``: fin del consumidor menos inicio del productor; es lo que
  el chaining acorta.

En la variante ``war`` hay además un escritor, la aritmética siguiente al
consumidor, que sobrescribe una de sus fuentes (WAR, fase 3.3-B):

- ``writer_start_gap``: inicio del escritor menos inicio del consumidor.
- ``writer_first_write``: primera escritura concedida al escritor menos
  su inicio; con WAR por rangos incluye la espera por palabra.
- ``trio_span``: fin del escritor menos inicio del productor; es lo que
  el WAR por rangos acorta.

Con DEPENDENT=0 el consumidor no lee al productor: es el control de
concurrencia sin dependencia, el límite de lo que el chaining puede
acercar.

Además aplica las reglas RAW y WAR por palabra de
``common/vector_trace.py`` a todas las dependencias de la traza: son la
comprobación de corrección y lo único que devuelve errores.

Uso directo:
    analyze.py RUN_DIR BINARIO.disasm
"""

import json
import statistics
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "common"))

import vector_trace  # noqa: E402

PRODUCERS = ("vmul.vv", "vfmul.vv", "vdiv.vv")
METRICS = (
    "start_gap",
    "overlap",
    "first_result",
    "pair_span",
    "writer_start_gap",
    "writer_first_write",
    "trio_span",
)


def first_write(cmd, accesses):
    """Tick de la primera escritura concedida a cmd, o None."""
    ticks = [
        tick
        for (owner, kind, _), entries in accesses.items()
        if owner == cmd and kind == "W"
        for tick, _ in entries
    ]
    return min(ticks) if ticks else None


def next_arithmetic(ordered, index):
    """Primera aritmética después de la posición index, o None."""
    return next(
        (
            entry
            for entry in ordered[index + 1 :]
            if vector_trace.is_arithmetic(entry[1]["insn"])
        ),
        None,
    )


def analyse(run_dir, disasm):
    """Devuelve (errores, resumen) de la ejecución."""
    insns = vector_trace.disassembly(disasm)
    cmds, accesses, _ = vector_trace.traces(Path(run_dir) / "trace.out")
    _, war, incomplete, checks, errors = vector_trace.check_dependencies(
        cmds, insns, accesses
    )
    errors = [f"comando {cid} sin inicio o fin" for cid in incomplete] + errors
    war_set = {(rid, wid) for rid, wid, _ in war}

    # Productor, la aritmética siguiente (consumidor) y, en la variante
    # war, la siguiente a ésta si sobrescribe una fuente del consumidor.
    ordered = [(cid, cmd) for cid, cmd in cmds.items() if "insn" in cmd]
    positions = {cid: index for index, (cid, _) in enumerate(ordered)}
    samples = {name: [] for name in METRICS}
    for index, (pid, producer) in enumerate(ordered):
        if producer["insn"] not in PRODUCERS:
            continue
        consumer_entry = next_arithmetic(ordered, index)
        if consumer_entry is None:
            continue
        cid, consumer = consumer_entry
        written = first_write(cid, accesses)
        samples["start_gap"].append(consumer["start"] - producer["start"])
        samples["overlap"].append(
            max(0, min(producer["end"], consumer["end"]) - consumer["start"])
        )
        if written is not None:
            samples["first_result"].append(written - consumer["start"])
        samples["pair_span"].append(consumer["end"] - producer["start"])

        writer_entry = next_arithmetic(ordered, positions[cid])
        if writer_entry is None or (cid, writer_entry[0]) not in war_set:
            continue
        wid, writer = writer_entry
        writer_written = first_write(wid, accesses)
        samples["writer_start_gap"].append(writer["start"] - consumer["start"])
        if writer_written is not None:
            samples["writer_first_write"].append(
                writer_written - writer["start"]
            )
        samples["trio_span"].append(writer["end"] - producer["start"])

    if not samples["pair_span"]:
        errors.append("no aparece ningún par productor-consumidor")
    summary = {
        "range_chaining": vector_trace.chaining_enabled(run_dir),
        "range_war": vector_trace.war_enabled(run_dir),
        "commands": len(cmds),
        "pairs": len(samples["pair_span"]),
        "writers": len(samples["trio_span"]),
        **checks,
    }
    for name, values in samples.items():
        summary[f"{name}_mean"] = (
            round(statistics.mean(values), 1) if values else None
        )
        summary[f"{name}_total"] = sum(values)
    return errors, summary


def check(run_dir, binary):
    """Comprobación para Benchmark.offload_run_checks de vpu_bench.

    Escribe chaining-analysis.json y devuelve sólo los errores de
    corrección (regla por palabra y pares ausentes).
    """
    errors, summary = analyse(run_dir, Path(str(binary) + ".disasm"))
    summary["errors"] = errors
    (Path(run_dir) / "chaining-analysis.json").write_text(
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
