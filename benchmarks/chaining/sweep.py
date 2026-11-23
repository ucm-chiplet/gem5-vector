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

"""Barre configuraciones de la VPU con la cadena productor-consumidor.

Cada configuración se ejecuta sin y con chaining por rangos
(``--vpu-range-chaining``), con las mismas opciones de compilación. La
lista por defecto cubre la ficha de campaña de la entrega al hito 3:

- ``base``: configuración por defecto de riscv_vpu.py.
- ``q1``: una entrada por cola de operandos (ALU y FPU).
- ``ports2``: dos puertos y dos accesos en curso por banco del VRF.
- ``ara``: geometría de Ara (VLEN 4096, 4 lanes, 8 bancos por lane).
- ``perclass``: contextos de la lane por clase de unidad (fase 3.3-A2),
  4 para la ALU y 4 para la FPU.
- ``perclass2``: por clase con 2 + 2 contextos, el mismo total que
  ``base``.
- ``ara-perclass``: geometría de Ara con contextos por clase.

Con ``--variant war`` la lista es otra: cada geometría (``base``,
``perclass``, ``ara``, ``ara-perclass``) sin WAR por rangos y con él,
con las políticas
``read`` y ``result`` (fase 3.3-B). ``chaining.md`` muestra entonces las
métricas del escritor y la variación del trío productor, consumidor y
escritor frente a la misma configuración sin WAR por rangos.

Además del resumen común de ``vpu_bench`` (``summary.md``), escribe
``chaining.md`` con las métricas de analyze.py de cada ejecución y la
variación con chaining respecto a la misma configuración sin él.
``--configs`` acepta un JSON con una lista de ``{"label", "args"}``; a
cada una se le añade la versión ``-on``.

Uso:
  python3 benchmarks/chaining/sweep.py --variant mixed --lmul 8
  python3 benchmarks/chaining/sweep.py --only ara -v
"""

import argparse
import json
import sys
from pathlib import Path

# run.py añade benchmarks/common al camino de importación y define el
# benchmark.
import run

vpu_bench = run.vpu_bench

CHAINING = "--vpu-range-chaining"
BASE_CONFIGS = (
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
    {
        "label": "ara",
        "args": [
            "--vlen=4096",
            "--vpu-set=vrf.num_lanes=4",
            "--vpu-set=vrf.banks_per_lane=8",
        ],
    },
    {"label": "perclass", "args": ["--vpu-lane-admission=per_class"]},
    {
        "label": "perclass2",
        "args": [
            "--vpu-lane-admission=per_class",
            "--vpu-set=lane.alu.task_entries=2",
            "--vpu-set=lane.fpu.task_entries=2",
        ],
    },
    {
        "label": "ara-perclass",
        "args": [
            "--vlen=4096",
            "--vpu-set=vrf.num_lanes=4",
            "--vpu-set=vrf.banks_per_lane=8",
            "--vpu-lane-admission=per_class",
        ],
    },
)
ARA_GEOMETRY = [
    "--vlen=4096",
    "--vpu-set=vrf.num_lanes=4",
    "--vpu-set=vrf.banks_per_lane=8",
]
WAR_READ = ["--vpu-range-war"]
WAR_RESULT = ["--vpu-range-war", "--vpu-range-war-release=result"]
PER_CLASS = ["--vpu-lane-admission=per_class"]
WAR_CONFIGS = (
    {"label": "base", "args": []},
    {"label": "war-read", "args": WAR_READ},
    {"label": "war-result", "args": WAR_RESULT},
    {"label": "perclass", "args": PER_CLASS},
    {"label": "perclass-war-read", "args": PER_CLASS + WAR_READ},
    {"label": "perclass-war-result", "args": PER_CLASS + WAR_RESULT},
    {"label": "ara", "args": ARA_GEOMETRY},
    {"label": "ara-war-read", "args": ARA_GEOMETRY + WAR_READ},
    {"label": "ara-war-result", "args": ARA_GEOMETRY + WAR_RESULT},
    {"label": "ara-perclass", "args": ARA_GEOMETRY + PER_CLASS},
    {
        "label": "ara-perclass-war-read",
        "args": ARA_GEOMETRY + PER_CLASS + WAR_READ,
    },
    {
        "label": "ara-perclass-war-result",
        "args": ARA_GEOMETRY + PER_CLASS + WAR_RESULT,
    },
)
# Configuración sin WAR por rangos con la que se compara cada una.
WAR_REFERENCE = {
    "war-read": "base",
    "war-result": "base",
    "perclass-war-read": "perclass",
    "perclass-war-result": "perclass",
    "ara-war-read": "ara",
    "ara-war-result": "ara",
    "ara-perclass-war-read": "ara-perclass",
    "ara-perclass-war-result": "ara-perclass",
}
WAR_COLUMNS = (
    ("trio_span_mean", "Productor+consumidor+escritor (ticks)"),
    ("writer_start_gap_mean", "Inicio del escritor tras el consumidor"),
    ("writer_first_write_mean", "Primera escritura del escritor"),
    ("pair_span_mean", "Productor+consumidor"),
)
COLUMNS = (
    ("pair_span_mean", "Productor+consumidor (ticks)"),
    ("start_gap_mean", "Separación de inicios"),
    ("overlap_mean", "Solapamiento"),
    ("first_result_mean", "Primer resultado del consumidor"),
)


def with_chaining(configs):
    """Cada configuración sin chaining seguida de su versión -on."""
    result = []
    for config in configs:
        result.append(
            {"label": f"{config['label']}-off", "args": config["args"]}
        )
        result.append(
            {
                "label": f"{config['label']}-on",
                "args": [*config["args"], CHAINING],
            }
        )
    return result


def analysis(sweep_dir, label):
    """chaining-analysis.json de una ejecución, o {}."""
    path = sweep_dir / label / "offload" / "chaining-analysis.json"
    return json.loads(path.read_text()) if path.is_file() else {}


def reference_label(args, label):
    """Etiqueta con la que se compara label, o None."""
    if args.variant == "war":
        # Misma configuración y mismo chaining, sin WAR por rangos.
        base, _, chaining = label.rpartition("-")
        if base in WAR_REFERENCE:
            return f"{WAR_REFERENCE[base]}-{chaining}"
        return None
    if label.endswith("-on"):
        return label[: -len("-on")] + "-off"
    return None


def write_chaining_summary(args, results, sweep_dir):
    """Tabla de métricas de la cadena y variación frente a su referencia."""
    war = args.variant == "war"
    columns = WAR_COLUMNS if war else COLUMNS
    key = "trio_span_mean" if war else "pair_span_mean"
    if war:
        comparison = [
            "Medias por tira en ticks, de offload/chaining-analysis.json. La",
            "variación compara el trío con la misma configuración y el",
            "mismo chaining sin WAR por rangos.",
        ]
        change_title = "Variación del trío"
    else:
        comparison = [
            "Medias por par en ticks, de offload/chaining-analysis.json. La",
            "variación compara cada `-on` con su `-off`.",
        ]
        change_title = "Variación del par"
    lines = [
        "# Cadena productor-consumidor: riesgos por rangos",
        "",
        f"Variante `{args.variant}`, LMUL {args.lmul}, "
        f"dependiente={args.dependent}, {args.elements} elementos. "
        f"Commit `{vpu_bench.git_commit()}`.",
        "",
        *comparison,
        "",
        "| Configuración | Ticks del kernel | "
        + " | ".join(title for _, title in columns)
        + f" | {change_title} |",
        "| --- | --- | " + " | ".join("---" for _ in columns) + " | --- |",
    ]
    for result in results:
        label = result["label"]
        data = analysis(sweep_dir, label)
        ticks = result["metrics"].get("Ticks")
        change = "-"
        reference = reference_label(args, label)
        if reference:
            change = vpu_bench.relative(
                data.get(key), analysis(sweep_dir, reference).get(key)
            )
        values = " | ".join(str(data.get(name, "-")) for name, _ in columns)
        status = "" if result["passed"] else " (FAIL)"
        lines.append(f"| `{label}`{status} | {ticks} | {values} | {change} |")
    lines.append("")
    (sweep_dir / "chaining.md").write_text("\n".join(lines))


def main():
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    vpu_bench.add_build_options(parser, run.BENCHMARK)
    vpu_bench.add_common_arguments(parser)
    parser.add_argument(
        "--configs",
        type=Path,
        help='JSON list of {"label": ..., "args": [riscv_vpu.py options]}; '
        "each one also runs with --vpu-range-chaining",
    )
    parser.add_argument(
        "--only",
        action="append",
        default=[],
        help="Run only these base labels (e.g. ara); base is always kept",
    )
    args = parser.parse_args()
    vpu_bench.check_build_options(parser, run.BENCHMARK, args)
    args.gem5 = args.gem5.expanduser().resolve()

    configs = list(WAR_CONFIGS if args.variant == "war" else BASE_CONFIGS)
    if args.configs:
        configs = json.loads(args.configs.read_text())
    labels = [config["label"] for config in configs]
    if not configs or len(set(labels)) != len(labels):
        parser.error("la lista necesita etiquetas únicas y no vacía")
    if args.only:
        configs = [configs[0]] + [
            config for config in configs[1:] if config["label"] in args.only
        ]
    configs = with_chaining(configs)

    sweep_dir = (
        run.BENCHMARK.directory / "results" / f"sweep-{vpu_bench.timestamp()}"
    )
    sweep_dir.mkdir(parents=True)
    print(f"Resultados locales: {sweep_dir}", flush=True)

    results = []
    for config in configs:
        result = vpu_bench.run_sweep_config(
            run.BENCHMARK, args, config, sweep_dir
        )
        results.append(result)
        print(
            f"{config['label']}: {'PASS' if result['passed'] else 'FAIL'}",
            flush=True,
        )

    base_checksum = results[0]["checksum"]
    sweep = {
        "build": vpu_bench.build_values(run.BENCHMARK, args),
        "commit": vpu_bench.git_commit(),
        "results": results,
        "passed": all(
            result["passed"] and result["checksum"] == base_checksum
            for result in results
        ),
    }
    (sweep_dir / "sweep.json").write_text(
        json.dumps(sweep, indent=2, ensure_ascii=False) + "\n"
    )
    vpu_bench.write_sweep_summary(run.BENCHMARK, sweep, sweep_dir)
    write_chaining_summary(args, results, sweep_dir)
    print(f"Resumen: {sweep_dir / 'summary.md'}")
    print(f"Cadena: {sweep_dir / 'chaining.md'}")
    return 0 if sweep["passed"] else 1


if __name__ == "__main__":
    sys.exit(main())
