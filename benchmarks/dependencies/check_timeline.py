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

"""Comprueba el orden productor-consumidor en las trazas de la VPU.

Lee ``trace.out`` con dos flags y el desensamblado del binario:

- ``VectorTimeline``: ``dispatch``, ``start`` y ``complete`` de cada
  comando.
- ``VrfArbitration``: cada candidato de cada banco del VRF por ciclo, con
  lane, banco, fila (la palabra), lectura o escritura, comando y si se
  concedió.

Para cada comando busca, por cada registro fuente, el último comando
anterior que lo escribió (dependencia RAW) y aplica dos reglas:

- Por palabra, siempre: cada lectura concedida al consumidor sobre una
  palabra del registro debe ser posterior a la última escritura concedida
  al productor sobre esa misma palabra. Un banco aplica sus accesos en el
  orden de concesión, así que esto garantiza que el consumidor lee el
  valor nuevo. No depende del mecanismo que lo consigue.
- Por comando: el consumidor se inicia en el secuenciador en el mismo
  tick o después de que el productor complete, cuando la VPU resuelve la
  dependencia por comando completo. Con chaining por rangos
  (``range_chaining=true`` en el ``config.ini`` de la ejecución, fase
  3.3-A del hito 3) basta la regla por palabra entre aritmética, cargas y
  stores (3.5-B); con una slide, sólo si además ``range_slides=true``
  (3.6-A). Desde la fase 3.8 Minor entrega esos comandos juntos, así que
  estas cadenas pueden solaparse.

Para cada dependencia WAR (un comando sobrescribe un registro que leyó
otro anterior) aplica las reglas simétricas: por palabra, siempre, cada
escritura concedida al escritor es posterior a la última lectura
concedida al lector sobre esa palabra; por comando, el escritor no
empieza antes de que termine el lector, salvo con WAR por rangos
(``range_war=true``, fase 3.3-B), con las mismas reglas de memoria y
slides que el RAW.

Controles, para que la comprobación sea concluyente: en algún par
independiente ``vdiv.vv`` → ``vadd.vv`` la suma se inicia antes de que
termine la división, y con chaining alguna cadena aritmética empieza
antes de que termine su productor. Sin solapamiento, no verlo violado no
probaría nada.

Uso directo:
    check_timeline.py RUN_DIR BINARIO.disasm
"""

import collections
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "common"))

import vector_trace  # noqa: E402

# Pares que el kernel debe ejercitar, como (productor, consumidor).
EXPECTED_CHAINS = (
    ("vfmul.vv", "vadd.vv"),
    ("vdiv.vv", "vadd.vv"),
    ("vadd.vv", "vslide1down.vx"),
    ("vslide1down.vx", "vmin.vv"),
)


def analyse(run_dir, disasm):
    """Devuelve (errores, resumen) de las trazas de la ejecución."""
    insns = vector_trace.disassembly(disasm)
    cmds, accesses, _ = vector_trace.traces(Path(run_dir) / "trace.out")
    chaining = vector_trace.chaining_enabled(run_dir)
    slides = vector_trace.slides_enabled(run_dir)
    pairs, incomplete = vector_trace.raw_pairs(cmds, insns)
    errors = [
        f"comando {cid} sin inicio o fin en la traza" for cid in incomplete
    ]
    if not accesses:
        errors.append("la traza no tiene accesos VrfArbitration concedidos")

    chains = collections.Counter()
    command_checked = 0
    word_checked = 0
    chained_pairs = 0
    chained_overlaps = 0
    producers_of = collections.defaultdict(set)
    for pid, cid, regs in pairs:
        producer, consumer = cmds[pid], cmds[cid]
        producers_of[cid].add(pid)
        chains[(producer["insn"], consumer["insn"])] += 1
        for reg in regs:
            checked, found = vector_trace.word_errors(pid, cid, reg, accesses)
            word_checked += checked
            errors.extend(found)
        # Con chaining, una cadena resuelta por palabra sólo exige la regla
        # por palabra; las demás siguen siendo conservadoras.
        if vector_trace.resolved_by_ranges(
            producer["insn"], consumer["insn"], chaining, slides
        ):
            chained_pairs += 1
            if consumer["start"] < producer["end"]:
                chained_overlaps += 1
            continue
        command_checked += 1
        if consumer["start"] < producer["end"]:
            errors.append(
                f"{consumer['insn']} (cmd {cid}) empieza en "
                f"{consumer['start']} antes de que termine "
                f"{producer['insn']} (cmd {pid}) en {producer['end']}"
            )

    # WAR: el escritor no sobrescribe una palabra antes de que la lea un
    # lector anterior. Por palabra siempre; por comando cuando el WAR no
    # se resuelve por rangos (range_war y dos aritméticas).
    war_enabled = vector_trace.war_enabled(run_dir)
    war_word_checked = 0
    war_command_checked = 0
    war_relaxed = 0
    war_pairs = vector_trace.war_pairs(cmds, insns)
    for rid, wid, regs in war_pairs:
        reader, writer = cmds[rid], cmds[wid]
        for reg in regs:
            checked, found = vector_trace.war_errors(rid, wid, reg, accesses)
            war_word_checked += checked
            errors.extend(found)
        if vector_trace.resolved_by_ranges(
            reader["insn"], writer["insn"], war_enabled, slides
        ):
            war_relaxed += 1
            continue
        war_command_checked += 1
        if writer["start"] < reader["end"]:
            errors.append(
                f"{writer['insn']} (cmd {wid}) empieza en {writer['start']} "
                f"antes de que termine {reader['insn']} (cmd {rid}), que "
                f"lee lo que sobrescribe, en {reader['end']}"
            )

    # Control: vdiv seguida de una vadd que no depende de ella.
    control_overlaps = 0
    control_pairs = 0
    previous = None
    for cid, cmd in cmds.items():
        if "insn" not in cmd:
            continue
        if (
            previous is not None
            and previous[1]["insn"] == "vdiv.vv"
            and cmd["insn"] == "vadd.vv"
            and previous[0] not in producers_of[cid]
        ):
            control_pairs += 1
            if cmd["start"] < previous[1]["end"]:
                control_overlaps += 1
        previous = (cid, cmd)

    for chain in EXPECTED_CHAINS:
        if not chains[chain]:
            errors.append(f"no aparece la cadena {chain[0]} -> {chain[1]}")
    if not word_checked:
        errors.append(
            "ninguna lectura de un consumidor sigue a una escritura de su "
            "productor en la traza: la regla por palabra no es concluyente"
        )
    if not control_overlaps:
        errors.append(
            "ningún par independiente vdiv -> vadd se solapa: la traza no "
            "muestra solapamiento y la comprobación no es concluyente"
        )
    if chaining and not chained_overlaps:
        errors.append(
            "con chaining, ninguna cadena resuelta por palabra empieza "
            "antes de que termine su productor: el chaining no se ha "
            "ejercitado"
        )
    summary = {
        "commands": len(cmds),
        "range_chaining": chaining,
        "range_slides": slides,
        "raw_pairs_checked_per_command": command_checked,
        "consumer_word_reads_checked": word_checked,
        "chained_pairs": chained_pairs,
        "chained_pairs_overlapping": chained_overlaps,
        "range_war": war_enabled,
        "war_pairs": len(war_pairs),
        "war_pairs_checked_per_command": war_command_checked,
        "war_pairs_relaxed": war_relaxed,
        "writer_word_writes_checked": war_word_checked,
        "chains": {f"{p} -> {c}": n for (p, c), n in sorted(chains.items())},
        "control_pairs": control_pairs,
        "control_overlaps": control_overlaps,
    }
    return errors, summary


def check(run_dir, binary):
    """Comprobación para Benchmark.offload_run_checks de vpu_bench."""
    errors, summary = analyse(run_dir, Path(str(binary) + ".disasm"))
    lines = [f"{k}: {v}" for k, v in summary.items()]
    (Path(run_dir) / "timeline-check.txt").write_text(
        "\n".join(lines + [f"ERROR: {e}" for e in errors]) + "\n"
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
