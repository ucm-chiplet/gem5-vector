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

"""Lectura de las trazas de la VPU que comparten los micro-kernels.

``trace.out`` con los flags ``VectorTimeline`` (``dispatch``, ``start`` y
``complete`` de cada comando) y ``VrfArbitration`` (cada candidato de cada
banco del VRF por ciclo, con lane, banco, fila, lectura o escritura,
comando y si se concedió), más el desensamblado del binario.

Las reglas por palabra son la comprobación de corrección de los riesgos
por rangos, sea cual sea el mecanismo que los resuelve. Un banco aplica
sus accesos en orden de concesión, así que basta comparar concesiones:

- RAW (``word_errors``): cada lectura concedida a un consumidor sobre una
  palabra es posterior a la última escritura concedida a su productor
  sobre esa misma palabra. El consumidor lee el valor nuevo.
- WAR (``war_errors``): cada escritura concedida a un escritor sobre una
  palabra es posterior a la última lectura concedida, sobre esa palabra,
  a cada lector anterior. El lector lee el valor viejo.
"""

import collections
import re
from pathlib import Path

DISPATCH = re.compile(r"^\s*(\d+): \S+: dispatch cmd=(\d+) pc=(0x[0-9a-f]+)")
START = re.compile(r"^\s*(\d+): \S+: start cmd=(\d+)")
COMPLETE = re.compile(r"^\s*(\d+): \S+: complete cmd=(\d+)")
VRF = re.compile(
    r"^\s*(\d+): \S+: lane=(\d+) cycle=\d+ in=\d+ bank=(\d+) row=(\d+) "
    r"([RW]) req=\S+ port=(\S+) cmd=(\d+) reg=(\d+) granted=([01])"
)
INSN = re.compile(r"^\s*([0-9a-f]+):\s+(?:[0-9a-f]{2} ?)+\s+(\S+)\s*(.*)$")
VREG = re.compile(r"\bv(\d+)\b")
CHAINING = re.compile(r"^range_chaining=true$", re.M)


def is_arithmetic(mnemonic):
    """Instrucción que ejecutan las lanes (ni memoria ni slide)."""
    memory = re.match(r"v[ls]e\d+\.v$", mnemonic)
    return not memory and not mnemonic.startswith("vslide")


def chaining_enabled(run_dir):
    """Indica si la ejecución activó range_chaining (config.ini)."""
    config = Path(run_dir) / "config.ini"
    return config.is_file() and bool(CHAINING.search(config.read_text()))


def war_enabled(run_dir):
    """Indica si la ejecución activó range_war (config.ini)."""
    config = Path(run_dir) / "config.ini"
    return config.is_file() and bool(
        re.search(r"^range_war=true$", config.read_text(), re.M)
    )


def slides_enabled(run_dir):
    """Indica si la ejecución activó range_slides (config.ini, fase 3.6-A)."""
    config = Path(run_dir) / "config.ini"
    return config.is_file() and bool(
        re.search(r"^range_slides=true$", config.read_text(), re.M)
    )


def is_slide(mnemonic):
    """Slide de un elemento (vslide1up/vslide1down)."""
    return mnemonic.startswith("vslide")


def resolved_by_ranges(first, second, option_enabled, slides):
    """Indica si la VPU resuelve por palabra el riesgo entre dos comandos.

    option_enabled es la opción del riesgo (range_chaining para RAW,
    range_war para WAR). Con ella, la aritmética y, desde la fase 3.5-B,
    las cargas y los stores esperan cada palabra. Una slide sólo entra en
    la disponibilidad por palabras con range_slides (fase 3.6-A). En los
    demás casos el riesgo se resuelve por comando completo.
    """
    if not option_enabled:
        return False
    if is_slide(first) or is_slide(second):
        return slides
    return True


def disassembly(path):
    """Dirección -> (mnemónico, registros escritos, registros leídos).

    Cada operando es el primer registro de su grupo, como en la traza
    VrfArbitration (reg=). Un store lee su primer operando (vs3); vmacc
    y vfmacc leen además su destino; las demás instrucciones lo escriben.
    """
    insns = {}
    for line in Path(path).read_text().splitlines():
        m = INSN.match(line)
        if not m or not m.group(2).startswith("v"):
            continue
        mnemonic = m.group(2)
        regs = [int(r) for r in VREG.findall(m.group(3))]
        if not regs or mnemonic.startswith("vset"):
            continue
        if mnemonic.startswith("vs") and not mnemonic.startswith("vsl"):
            writes, reads = set(), set(regs)
        elif mnemonic.startswith(("vmacc", "vfmacc")):
            writes, reads = {regs[0]}, set(regs)
        else:
            writes, reads = {regs[0]}, set(regs[1:])
        insns[int(m.group(1), 16)] = (mnemonic, writes, reads)
    return insns


def traces(trace):
    """Comandos en orden de despacho y accesos al VRF.

    Devuelve (cmds, accesses, denials):

    - cmds: OrderedDict cmd -> {"pc", "start", "end"} en ticks.
    - accesses[(cmd, kind, reg)]: lista de (tick, palabra) concedidos, con
      kind "R" o "W" y palabra = (lane, banco, fila).
    - denials: Counter de (lane, puerto) -> ciclos en que un candidato de
      ese puerto no fue concedido.
    """
    cmds = collections.OrderedDict()
    accesses = collections.defaultdict(list)
    denials = collections.Counter()
    for line in Path(trace).open():
        if m := VRF.match(line):
            tick, lane, bank, row, kind, port, cmd, reg, granted = m.groups()
            if granted == "1":
                word = (int(lane), int(bank), int(row))
                accesses[(int(cmd), kind, int(reg))].append((int(tick), word))
            else:
                denials[(int(lane), port)] += 1
        elif m := DISPATCH.match(line):
            cmds[int(m.group(2))] = {"pc": int(m.group(3), 16)}
        elif m := START.match(line):
            cmds[int(m.group(2))]["start"] = int(m.group(1))
        elif m := COMPLETE.match(line):
            cmds[int(m.group(2))]["end"] = int(m.group(1))
    return cmds, accesses, denials


def word_errors(pid, cid, reg, accesses):
    """Lecturas de cid sobre reg que no siguen a la escritura de pid.

    Devuelve (lecturas comprobadas, errores). Una palabra que el
    productor no escribe (tail) no es una dependencia y no se cuenta.
    """
    last_write = {}
    for tick, word in accesses.get((pid, "W", reg), ()):
        last_write[word] = max(tick, last_write.get(word, tick))
    checked = 0
    errors = []
    for tick, word in accesses.get((cid, "R", reg), ()):
        if word not in last_write:
            continue
        checked += 1
        if tick <= last_write[word]:
            errors.append(
                f"cmd {cid} lee v{reg} en lane/banco/fila {word} en {tick}, "
                f"no después de la escritura de cmd {pid} en "
                f"{last_write[word]}"
            )
    return checked, errors


def raw_pairs(cmds, insns):
    """Recorre los comandos y devuelve sus dependencias RAW.

    Rellena cmd["insn"] y devuelve una lista de (pid, cid, regs) en orden,
    con regs los registros que cid lee de pid. Un comando sin inicio o
    fin en la traza se omite y se informa en la segunda lista.
    """
    pairs = []
    incomplete = []
    last_writer = {}
    for cid, cmd in cmds.items():
        if "start" not in cmd or "end" not in cmd:
            incomplete.append(cid)
            continue
        mnemonic, writes, reads = insns.get(cmd["pc"], ("?", set(), set()))
        cmd["insn"] = mnemonic
        producers = {}
        for reg in reads:
            if reg in last_writer:
                producers.setdefault(last_writer[reg], set()).add(reg)
        for pid, regs in producers.items():
            pairs.append((pid, cid, regs))
        for reg in writes:
            last_writer[reg] = cid
    return pairs, incomplete


def war_pairs(cmds, insns):
    """Dependencias WAR: (rid, wid, regs) en orden de despacho.

    wid escribe los registros regs que leyó rid después de la última
    escritura anterior de cada uno. Un comando que lee y escribe el mismo
    registro no es un WAR consigo mismo.
    """
    pairs = []
    readers = collections.defaultdict(set)
    for wid, cmd in cmds.items():
        if "start" not in cmd or "end" not in cmd:
            continue
        _, writes, reads = insns.get(cmd["pc"], ("?", set(), set()))
        found = {}
        for reg in writes:
            for rid in readers[reg]:
                if rid != wid:
                    found.setdefault(rid, set()).add(reg)
        for rid, regs in sorted(found.items()):
            pairs.append((rid, wid, regs))
        for reg in reads:
            readers[reg].add(wid)
        for reg in writes:
            readers[reg] = set()
    return pairs


def war_errors(rid, wid, reg, accesses):
    """Escrituras de wid sobre reg que no siguen a la lectura de rid.

    Devuelve (escrituras comprobadas, errores). Una palabra que el lector
    no lee no es una dependencia y no se cuenta.
    """
    last_read = {}
    for tick, word in accesses.get((rid, "R", reg), ()):
        last_read[word] = max(tick, last_read.get(word, tick))
    checked = 0
    errors = []
    for tick, word in accesses.get((wid, "W", reg), ()):
        if word not in last_read:
            continue
        checked += 1
        if tick <= last_read[word]:
            errors.append(
                f"cmd {wid} escribe v{reg} en lane/banco/fila {word} en "
                f"{tick}, no después de la lectura de cmd {rid} en "
                f"{last_read[word]}"
            )
    return checked, errors


def check_dependencies(cmds, insns, accesses):
    """Aplica las reglas RAW y WAR por palabra a toda la traza.

    Devuelve (raw_pairs, war_pairs, incomplete, resumen, errores); el
    resumen cuenta pares y accesos comprobados.
    """
    raw, incomplete = raw_pairs(cmds, insns)
    war = war_pairs(cmds, insns)
    errors = []
    raw_checked = 0
    for pid, cid, regs in raw:
        for reg in regs:
            checked, found = word_errors(pid, cid, reg, accesses)
            raw_checked += checked
            errors.extend(found)
    war_checked = 0
    for rid, wid, regs in war:
        for reg in regs:
            checked, found = war_errors(rid, wid, reg, accesses)
            war_checked += checked
            errors.extend(found)
    summary = {
        "raw_pairs": len(raw),
        "consumer_word_reads_checked": raw_checked,
        "war_pairs": len(war),
        "writer_word_writes_checked": war_checked,
    }
    return raw, war, incomplete, summary, errors
