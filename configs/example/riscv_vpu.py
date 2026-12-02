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

"""Run a supplied RV64 SE executable on MinorCPU with optional VPU offload.

This example uses explicit SimObjects to connect the custom VectorEngine port.
It models functional ordering; its timing is not calibrated to Ara hardware.

Since phase 3.8 the defaults follow Ara's default configuration (4 lanes,
VLEN 4096, Ara queue depths and every hito 3 mechanism enabled) and CVA6
retirement in MinorCPU. Since phase 4.0-E they also enable the timing of
phase 4.0: Ara's memory path, the write-through L1D and the L1I, bursts,
beat delivery, the SLDU pace and stores by beats. --profile h3 restores the
defaults before phase 4.0 and --profile hito2 those of hito 2.
"""

import argparse
import dataclasses
import sys
from pathlib import Path

import m5
from m5.objects import (
    AddrRange,
    AraWriteThroughDCache,
    Cache,
    L2XBar,
    Process,
    RiscvISA,
    RiscvMinorCPU,
    Root,
    SEWorkload,
    SimpleMemory,
    SrcClockDomain,
    System,
    SystemXBar,
    VectorEngine,
    VoltageDomain,
)
from m5.objects.configuration import (
    AluConfiguration,
    FpuConfiguration,
    InterconnectConfiguration,
    LaneConfiguration,
    SlideConfiguration,
    VpuConfiguration,
    VrfConfiguration,
)

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--no-offload", action="store_true")
# Fase 4.0-E: las cachés y la ruta de memoria de Ara las decide el perfil
# (None) salvo que se indiquen; --no-<opción> las quita.
parser.add_argument(
    "--cpu-l1i",
    action=argparse.BooleanOptionalAction,
    default=None,
    help="Enable a 4 KiB, 4-way read-only scalar instruction cache "
    "(default: on with --profile ara)",
)
parser.add_argument(
    "--coherent-l1d",
    action="store_true",
    help="Enable classic coherent data caches for Minor and the VPU; "
    "replaces the write-through L1D and Ara's memory path",
)
parser.add_argument(
    "--ara-wt-l1d",
    action=argparse.BooleanOptionalAction,
    default=None,
    help="Use the Ara-style write-through L1D with vector invalidations "
    "(default: on with --profile ara and VPU offload, unless "
    "--coherent-l1d)",
)
parser.add_argument(
    "--ara-wt-timing",
    choices=("baseline", "relaxed-issue", "early-invalidation", "both"),
    help="Select timing experiments for --ara-wt-l1d (default: both with "
    "--profile ara, baseline otherwise)",
)
# Ruta de memoria de Ara (fase 4.0-C): la CPU sale por un enlace estrecho
# propio (el AXI de 64 bits de CVA6) y la VPU por el bus ancho de 4·N B,
# que ambas comparten hasta la memoria, como el axi_mux de ara_system.
parser.add_argument(
    "--ara-memory-path",
    action=argparse.BooleanOptionalAction,
    default=None,
    help="Give Minor its own narrow link (--cpu-port-bytes) into a shared "
    "wide bus of --vpu-port-bytes, where the VPU connects directly; "
    "memory bandwidth defaults to the wide port at the system clock "
    "(default: on with --profile ara and VPU offload, unless "
    "--coherent-l1d)",
)
parser.add_argument(
    "--vpu-port-bytes",
    type=int,
    help="Width of the shared bus with --ara-memory-path (default: "
    "4 bytes per lane, Ara's 32·NrLanes-bit AXI)",
)
parser.add_argument(
    "--vpu-bus-header-cycles",
    type=int,
    help="Header cycles of each packet on the shared bus with "
    "--ara-memory-path (default: 0 with --profile ara, SystemXBar's 1 "
    "otherwise). AXI carries addresses on its own AR/AW channels, so "
    "Ara's data beats pay none (phase 4.0-D2)",
)


def latency_triple(text):
    """Convierte F,W,R en tres ciclos enteros no negativos."""
    try:
        values = tuple(int(item, 0) for item in text.split(","))
    except ValueError:
        values = ()
    if len(values) != 3 or min(values) < 0:
        raise argparse.ArgumentTypeError(
            f"expected FRONTEND,FORWARD,RESPONSE cycles, got '{text}'"
        )
    return values


# Fase 4.0-E: latencias fijas de la ruta de Ara, por separado para el bus
# compartido (VPU y CPU hasta la L2) y para el enlace propio de la CPU.
parser.add_argument(
    "--vpu-bus-latency",
    type=latency_triple,
    metavar="F,W,R",
    help="Frontend, forward and response cycles of the shared bus with "
    "--ara-memory-path (default: 1,1,1 with --profile ara, calibrated "
    "against Ara in phase 4.0-E; SystemXBar's 3,4,2 otherwise)",
)
parser.add_argument(
    "--cpu-link-latency",
    type=latency_triple,
    metavar="F,W,R",
    help="Frontend, forward and response cycles of Minor's own link with "
    "--ara-memory-path (default: L2XBar's 1,0,1)",
)
parser.add_argument(
    "--cpu-port-bytes",
    type=int,
    default=8,
    help="Width of Minor's own link with --ara-memory-path (default: 8, "
    "CVA6's 64-bit AXI)",
)
# Perfil de valores por defecto (fase 3.8 del hito 3, ampliado en la
# 4.0-E). "ara" usa los de VpuConfiguration y BaseMinorCPU, que siguen a
# Ara y CVA6, más la temporización de la fase 4.0 (ARA_PHASE40_*); "h3"
# los de VpuConfiguration y BaseMinorCPU sin la fase 4.0; "hito2"
# reproduce los anteriores al hito 3, registrados en
# documentacion/hito3/Valores por defecto - de hito 2 a Ara.md. Las
# opciones explícitas prevalecen siempre.
parser.add_argument(
    "--profile",
    choices=("ara", "h3", "hito2"),
    default="ara",
    help="Default values: ara (current, as Ara and CVA6, with the phase "
    "4.0 timing), h3 (before phase 4.0) or hito2 (before hito 3); "
    "explicit options always win",
)
# Concurrencia de la VPU (fase 5 del hito 2). Los valores por defecto
# coinciden con VpuConfiguration; max_active_commands no puede superar
# command_queue_entries.
parser.add_argument(
    "--vpu-command-queue-entries",
    type=int,
    default=VpuConfiguration.command_queue_entries,
    help="VPU command capacity: reservations, pending and active commands",
)
parser.add_argument(
    "--vpu-max-active-commands",
    type=int,
    default=VpuConfiguration.max_active_commands,
    help="Independent VPU commands that may execute at the same time",
)
# Chaining por rangos (fase 3.3-A del hito 3); activado por defecto desde
# la 3.8, como Ara. --no-vpu-range-* lo desactiva.
parser.add_argument(
    "--vpu-range-chaining",
    action=argparse.BooleanOptionalAction,
    default=VpuConfiguration.range_chaining,
    help="Let arithmetic RAW consumers start and wait per VRF word",
)
# WAR por rangos (fase 3.3-B del hito 3).
parser.add_argument(
    "--vpu-range-war",
    action=argparse.BooleanOptionalAction,
    default=VpuConfiguration.range_war,
    help="Let arithmetic WAR writers start and wait per VRF word",
)
# WAW por rangos (fase 3.3-B2); independiente de RAW y WAR.
parser.add_argument(
    "--vpu-range-waw",
    action=argparse.BooleanOptionalAction,
    default=VpuConfiguration.range_waw,
    help="Let arithmetic WAW writers start and wait per VRF word",
)
# Slides en la disponibilidad por palabras (fase 3.6-A); requiere alguna de
# las tres opciones anteriores.
parser.add_argument(
    "--vpu-range-slides",
    action=argparse.BooleanOptionalAction,
    default=VpuConfiguration.range_slides,
    help="Resolve the enabled range hazards with slides per VRF word",
)
parser.add_argument(
    "--vpu-range-war-release",
    choices=("read", "result"),
    default=VpuConfiguration.range_war_release,
    help="WAR word release: read (RVV limit) or result (Ara timing)",
)
# Árbitro de los bancos del VRF (fase 3.3-C del hito 3); round_robin por
# defecto conserva los tiempos del hito 2.
parser.add_argument(
    "--vpu-vrf-arbitration",
    choices=("round_robin", "priority"),
    default=VrfConfiguration.arbitration,
    help="VRF bank arbiter: round_robin or priority (lane over VLSU/slide)",
)
parser.add_argument(
    "--vpu-vrf-arbitration-max-wait",
    type=int,
    default=VrfConfiguration.arbitration_max_wait,
    help="With priority, cycles before a low-priority request competes as "
    "high; 0 is strict priority",
)
# Admisión de la lane (fase 3.3-A2 del hito 3); shared por defecto.
parser.add_argument(
    "--vpu-lane-admission",
    choices=("shared", "per_class"),
    default=LaneConfiguration.admission,
    help="Lane fragment contexts shared by ALU and FPU, or per class",
)
parser.add_argument(
    "--vpu-lane-task-entries",
    type=int,
    default=LaneConfiguration.task_entries,
    help="Fragment contexts per lane, shared by active commands",
)
# Unidades de cálculo (fase 6 del hito 2). Los valores por defecto coinciden
# con AluConfiguration y FpuConfiguration; los tiempos están en ciclos de
# la VPU y son parámetros del modelo, no latencias de Ara.
parser.add_argument(
    "--vpu-alus-per-lane",
    type=int,
    default=LaneConfiguration.alus_per_lane,
    help="Independent ALU instances per lane",
)
# Unidad de vmul y vmacc (fase 3.1-C del hito 3); alu por defecto.
parser.add_argument(
    "--vpu-integer-multiply-unit",
    choices=("alu", "fpu"),
    default=LaneConfiguration.integer_multiply_unit,
    help="Lane unit for integer vmul/vmacc; fpu follows Ara's VMFPU",
)
parser.add_argument(
    "--vpu-alu-multiply-latency",
    type=int,
    default=AluConfiguration.multiply_latency,
    help="Pipelined integer multiply latency",
)
parser.add_argument(
    "--vpu-alu-divide-latencies",
    type=int,
    nargs=4,
    default=list(AluConfiguration.divide_latencies),
    metavar=("SEW8", "SEW16", "SEW32", "SEW64"),
    help="Unpipelined integer divide/remainder latency per SEW",
)
parser.add_argument(
    "--vpu-fpu-add-multiply-latency",
    type=int,
    default=FpuConfiguration.add_multiply_latency,
    help="Pipelined FP add/multiply latency",
)
parser.add_argument(
    "--vpu-fpu-integer-multiply-latency",
    type=int,
    default=FpuConfiguration.integer_multiply_latency,
    help="Integer multiply latency when placed in the FPU",
)
parser.add_argument(
    "--vpu-fpu-integer-multiply-initiation-interval",
    type=int,
    default=FpuConfiguration.integer_multiply_initiation_interval,
    help="Cycles before the next FPU admission after an integer multiply",
)
parser.add_argument(
    "--vpu-fpu-divide-latency",
    type=int,
    default=FpuConfiguration.divide_latency,
    help="Unpipelined FP32 divide latency",
)
parser.add_argument(
    "--vpu-alu-operand-entries",
    type=int,
    default=AluConfiguration.operand_entries_per_source,
    help="ALU-class entries per operand queue and lane",
)
parser.add_argument(
    "--vpu-alu-result-entries",
    type=int,
    default=AluConfiguration.result_entries,
    help="ALU-class result buffers per lane",
)
parser.add_argument(
    "--vpu-fpu-operand-entries",
    type=int,
    default=FpuConfiguration.operand_entries_per_source,
    help="FPU-class entries per operand queue and lane",
)
parser.add_argument(
    "--vpu-fpu-result-entries",
    type=int,
    default=FpuConfiguration.result_entries,
    help="FPU-class result buffers per lane",
)
# Red entre lanes y slides (fase 7 del hito 2). Los valores por defecto
# coinciden con InterconnectConfiguration y SlideConfiguration; cero en
# tamaños y anchos de banda usa el tamaño de palabra del VRF.
parser.add_argument(
    "--vpu-interconnect-transit-latency",
    type=int,
    default=InterconnectConfiguration.transit_latency,
    help="Crossbar transit cycles after destination service",
)
parser.add_argument(
    "--vpu-interconnect-packets-per-destination",
    type=int,
    default=InterconnectConfiguration.packets_per_destination,
    help="Accepted and undelivered packets per destination lane "
    "(--profile ara: 4)",
)
parser.add_argument(
    "--vpu-interconnect-bytes-per-cycle",
    type=int,
    default=InterconnectConfiguration.source_bytes_per_cycle,
    help="Crossbar source and destination bytes per cycle",
)
parser.add_argument(
    "--vpu-slide-source-buffers",
    type=int,
    default=SlideConfiguration.source_buffers_per_lane,
    help="Slide source word buffers per lane (--profile ara: 4)",
)
parser.add_argument(
    "--vpu-slide-assembly-buffers",
    type=int,
    default=SlideConfiguration.assembly_buffers_per_lane,
    help="Slide destination word buffers per lane; at least two "
    "(--profile ara: 7)",
)
# Estudios de recursos: cualquier campo de VpuConfiguration por su ruta y
# la ventana vectorial de Minor. Se aplican después de las opciones --vpu-*
# anteriores, así que prevalecen sobre ellas.
parser.add_argument(
    "--vpu-set",
    action="append",
    default=[],
    metavar="PATH=VALUE",
    help="Override a VpuConfiguration field by its dotted path, e.g. "
    "vrf.banks_per_lane=4 or lane.alu.minimum_latency=2; tuples take "
    "comma-separated values (repeatable)",
)
parser.add_argument(
    "--minor-vector-window",
    type=int,
    help="MinorCPU maxActiveVectorOffloads (default: CPU parameter)",
)
parser.add_argument(
    "--minor-vector-dispatch-width",
    type=int,
    help="MinorCPU vectorDispatchWidth (default: CPU parameter)",
)
# Fases 3.4--3.6: ventana joven con memoria, aritmética y slides.
parser.add_argument(
    "--minor-vector-mixed-window",
    action=argparse.BooleanOptionalAction,
    default=None,
    help="MinorCPU vectorMixedWindow: young vector commands may dispatch "
    "behind any consecutive vector offload, not only arithmetic",
)
# Fase 3.5: retirada como CVA6 con Ara; 0 conserva la del hito 2.
parser.add_argument(
    "--minor-vector-retired",
    type=int,
    help="MinorCPU maxRetiredVectorOffloads: commands tracked after early "
    "retirement; 0 retires on completion (default: CPU parameter)",
)
# Contraste con Ara RTL: latencia de SimpleMemory, compartida por CPU y VPU.
parser.add_argument(
    "--mem-latency",
    default="0ns",
    help="SimpleMemory request-to-response latency, e.g. 5ns (default: "
    "0ns, the memAra calibration against Ara; the hito2 profile uses the "
    "SimpleMemory parameter)",
)
# Ancho de banda de SimpleMemory. Con un valor bajo la memoria rechaza
# peticiones mientras está ocupada y fuerza retries en los puertos.
parser.add_argument(
    "--mem-bandwidth",
    help="SimpleMemory bandwidth, e.g. 200MiB/s; a low value makes memory "
    "reject requests while busy (default: SimpleMemory parameter)",
)
# VLEN en bits, igual para la ISA de Minor y el VRF de la VPU.
parser.add_argument(
    "--vlen",
    type=int,
    default=4096,
    help="VLEN in bits for the ISA and the VPU VRF (default: 4096, as Ara)",
)
# Drain en un tick (fase 3.8): el mismo m5.drain() que precede a un
# checkpoint o a un cambio de CPU, con comandos vectoriales en vuelo. La
# simulación se reanuda después. No escribe checkpoint: VectorEngine no
# serializa su estado.
parser.add_argument(
    "--drain-at",
    type=int,
    metavar="TICK",
    help="Drain the whole system at this tick and resume simulating",
)
parser.add_argument("binary", type=Path, help="RV64 SE executable")
parser.add_argument("arguments", nargs=argparse.REMAINDER)
# Valores del perfil hito2 para las opciones con nombre propio. Se fijan
# como valores por defecto antes de leer la línea de órdenes, de modo que
# una opción explícita los sustituye.
HITO2_OPTION_DEFAULTS = {
    "vpu_command_queue_entries": 4,
    "vpu_max_active_commands": 4,
    "vpu_range_chaining": False,
    "vpu_range_war": False,
    "vpu_range_waw": False,
    "vpu_range_slides": False,
    "vpu_range_war_release": "read",
    "vpu_vrf_arbitration": "round_robin",
    "vpu_lane_admission": "shared",
    "vpu_integer_multiply_unit": "alu",
    "vpu_fpu_integer_multiply_latency": 3,
    "vpu_alu_operand_entries": 2,
    "vpu_alu_result_entries": 1,
    "vpu_fpu_operand_entries": 2,
    "vpu_fpu_result_entries": 1,
    "minor_vector_window": 2,
    "minor_vector_mixed_window": False,
    "minor_vector_retired": 0,
    "vlen": 256,
    "mem_latency": None,
}
# Campos sin opción propia: se aplican como --vpu-set antes de los del
# usuario, que se aplican después y prevalecen.
HITO2_VPU_SETS = [
    "vrf.num_lanes=2",
    "vrf.banks_per_lane=2",
    "lane.fpu.capacity=1",
    "vlsu.task_entries=1",
    "vlsu.active_blocks=1",
    "memory.max_outstanding_packets=1",
    "mask.task_entries=2",
    "supported_sews=16,32",
    "supported_lmuls=0",
    "memory_compute_overlap=false",
]
# Fase 4.0-E: valores del perfil ara para la temporización de la fase 4.0,
# validados en el contraste pareado con Ara (documentacion/hito4/Fase
# 4.0-E - Latencias y cierre.md). Las opciones con nombre propio se fijan
# como valores por defecto; los campos sin opción, como --vpu-set antes de
# los del usuario, porque dos dependen del número de lanes.
ARA_PHASE40_OPTION_DEFAULTS = {
    "vpu_slide_source_buffers": 4,
    "vpu_slide_assembly_buffers": 7,
    "vpu_interconnect_packets_per_destination": 4,
}


def ara_phase40_vpu_sets(lanes):
    """Campos de la fase 4.0 en el perfil ara para lanes lanes.

    Ráfagas de 256 beats del puerto de 4·N B (4.0-B), paquetes y bloques
    de 256 B con 64 en vuelo, entrega por beats (4.0-C), ritmo de la SLDU
    (4.0-D) y stores por beats de 4·N B (4.0-D2).
    """
    return [
        "vlsu.early_address_check=true",
        f"vlsu.burst_max_bytes={256 * 4 * lanes}",
        "vlsu.max_block_bytes=256",
        "vlsu.active_blocks=64",
        f"vlsu.store_beat_bytes={4 * lanes}",
        "memory.packet_bytes=256",
        "memory.max_outstanding_packets=64",
        "memory.beat_timing=true",
        "slide.row_steps=true",
        "slide.release_on_grant=true",
    ]


profile_args, _ = parser.parse_known_args()
if profile_args.profile == "hito2":
    parser.set_defaults(**HITO2_OPTION_DEFAULTS)
elif profile_args.profile == "ara":
    parser.set_defaults(**ARA_PHASE40_OPTION_DEFAULTS)
args = parser.parse_args()
# Fase 4.0-E: el perfil ara activa la ruta de memoria y las cachés de Ara.
# La ruta y la L1D write-through necesitan la VPU; --coherent-l1d las
# sustituye, porque dos crossbars coherentes encadenados sin una caché
# entre ellos no propagan los snoops de las cachés clásicas
# (CoherentXBar exige snoops exprés en su lado de memoria).
ara_profile = args.profile == "ara"
if args.coherent_l1d and args.ara_wt_l1d:
    parser.error("--coherent-l1d and --ara-wt-l1d are exclusive")
if args.cpu_l1i is None:
    args.cpu_l1i = ara_profile
for name in ("ara_wt_l1d", "ara_memory_path"):
    if getattr(args, name) is None:
        enabled = ara_profile and not args.no_offload
        if enabled and args.coherent_l1d:
            enabled = False
            print(
                f"riscv_vpu: --coherent-l1d replaces "
                f"--{name.replace('_', '-')} of --profile ara"
            )
        setattr(args, name, enabled)
if args.ara_wt_timing is None:
    args.ara_wt_timing = (
        "both" if ara_profile and args.ara_wt_l1d else "baseline"
    )
if args.vpu_bus_header_cycles is None and ara_profile and args.ara_memory_path:
    args.vpu_bus_header_cycles = 0
# Fase 4.0-E: latencias del bus compartido calibradas por componentes
# frente a Ara (duración de una carga, cola del store y copia escalar);
# el enlace de la CPU conserva los 1,0,1 de L2XBar, que ya cumplen.
if args.vpu_bus_latency is None and ara_profile and args.ara_memory_path:
    args.vpu_bus_latency = (1, 1, 1)
if args.ara_wt_timing != "baseline" and not args.ara_wt_l1d:
    parser.error("--ara-wt-timing requires --ara-wt-l1d")
if args.ara_memory_path and args.no_offload:
    parser.error("--ara-memory-path requires VPU offload")
if args.ara_memory_path and args.coherent_l1d:
    parser.error("--ara-memory-path does not support --coherent-l1d")
if args.ara_wt_l1d and args.no_offload:
    parser.error("--ara-wt-l1d requires VPU offload")
for name in ("vpu_bus_latency", "cpu_link_latency"):
    if getattr(args, name) is not None and not args.ara_memory_path:
        parser.error(f"--{name.replace('_', '-')} requires --ara-memory-path")
if args.profile == "hito2":
    args.vpu_set = HITO2_VPU_SETS + args.vpu_set
binary = args.binary.expanduser().resolve()
if not binary.is_file():
    parser.error(f"Executable does not exist: {binary}")
for name in ("minor_vector_window", "minor_vector_dispatch_width"):
    value = getattr(args, name)
    if value is not None and value < 1:
        parser.error(f"--{name.replace('_', '-')} must be at least 1")
if args.minor_vector_retired is not None and args.minor_vector_retired < 0:
    parser.error("--minor-vector-retired must be at least 0")


def convert_override(current, text, path):
    """Convierte text al tipo del valor actual del campo.

    Sólo se admiten los tipos que usan las configuraciones: int, str, bool y
    tuplas de int. Un error de formato se informa con la ruta completa.
    """
    try:
        if isinstance(current, bool):
            if text.lower() not in ("true", "false", "1", "0"):
                raise ValueError(text)
            return text.lower() in ("true", "1")
        if isinstance(current, int):
            return int(text, 0)
        if isinstance(current, str):
            return text
        if isinstance(current, tuple):
            return tuple(int(item, 0) for item in text.split(",") if item)
    except ValueError:
        parser.error(f"--vpu-set {path}: invalid value '{text}'")
    parser.error(f"--vpu-set {path}: unsupported field type")


def apply_override(config, path, text, full_path=None):
    """Devuelve una copia de config con el campo de path sustituido.

    Las configuraciones son dataclasses congeladas: se reconstruye con
    dataclasses.replace cada nivel de la ruta, de dentro hacia fuera.
    full_path conserva la ruta original para los mensajes de error.
    """
    if full_path is None:
        full_path = path
    head, _, rest = path.partition(".")
    if not dataclasses.is_dataclass(config) or head not in {
        item.name for item in dataclasses.fields(config)
    }:
        parser.error(f"--vpu-set {full_path}: unknown field '{head}'")
    current = getattr(config, head)
    if rest:
        value = apply_override(current, rest, text, full_path)
    elif dataclasses.is_dataclass(current):
        parser.error(f"--vpu-set {full_path}: names a group, not a field")
    else:
        value = convert_override(current, text, full_path)
    return dataclasses.replace(config, **{head: value})


def apply_overrides(config, overrides):
    """Aplica las sustituciones PATH=VALUE en el orden recibido."""
    for override in overrides:
        path, separator, text = override.partition("=")
        if not separator or not path:
            parser.error(f"--vpu-set expects PATH=VALUE, got '{override}'")
        config = apply_override(config, path, text)
    return config


system = System()
system.clk_domain = SrcClockDomain(
    clock="1GHz", voltage_domain=VoltageDomain()
)
system.mem_mode = "timing"
system.mem_ranges = [AddrRange("512MiB")]
system.cpu = RiscvMinorCPU(
    isa=[RiscvISA(riscv_type="RV64", vlen=args.vlen, elen=64, enable_rvv=True)]
)
system.cpu.vectorOffloadEnabled = not args.no_offload
if args.minor_vector_window is not None:
    system.cpu.maxActiveVectorOffloads = args.minor_vector_window
if args.minor_vector_dispatch_width is not None:
    system.cpu.vectorDispatchWidth = args.minor_vector_dispatch_width
if args.minor_vector_mixed_window is not None:
    system.cpu.vectorMixedWindow = args.minor_vector_mixed_window
if args.minor_vector_retired is not None:
    system.cpu.maxRetiredVectorOffloads = args.minor_vector_retired
system.membus = SystemXBar()
# Con --ara-memory-path, la CPU llega al bus ancho por su propio enlace.
cpu_bus = system.membus
if args.ara_memory_path:
    system.cpu_xbar = L2XBar(width=args.cpu_port_bytes)
    system.cpu_xbar.mem_side_ports = system.membus.cpu_side_ports
    cpu_bus = system.cpu_xbar
if args.cpu_l1i:
    system.cpu.icache = Cache(
        size="4KiB",
        assoc=4,
        tag_latency=1,
        data_latency=1,
        response_latency=1,
        mshrs=4,
        tgts_per_mshr=8,
        is_read_only=True,
    )
    system.cpu.icache_port = system.cpu.icache.cpu_side
    system.cpu.icache.mem_side = cpu_bus.cpu_side_ports
else:
    system.cpu.icache_port = cpu_bus.cpu_side_ports
if args.ara_wt_l1d:
    system.cpu.dcache = AraWriteThroughDCache(
        relaxed_issue=args.ara_wt_timing in ("relaxed-issue", "both"),
        early_invalidation=args.ara_wt_timing
        in ("early-invalidation", "both"),
    )
    system.cpu.dcache_port = system.cpu.dcache.cpu_side
    system.cpu.dcache.mem_side = cpu_bus.cpu_side_ports
elif args.coherent_l1d:
    system.cpu.dcache = Cache(
        size="8KiB",
        assoc=4,
        tag_latency=1,
        data_latency=1,
        response_latency=1,
        mshrs=4,
        tgts_per_mshr=8,
    )
    system.cpu.dcache_port = system.cpu.dcache.cpu_side
    system.cpu.dcache.mem_side = cpu_bus.cpu_side_ports
else:
    system.cpu.dcache_port = cpu_bus.cpu_side_ports
system.system_port = system.membus.cpu_side_ports
system.memory = SimpleMemory(range=system.mem_ranges[0])
if args.mem_latency is not None:
    system.memory.latency = args.mem_latency
if args.mem_bandwidth is not None:
    system.memory.bandwidth = args.mem_bandwidth
system.memory.port = system.membus.mem_side_ports

if not args.no_offload:
    vpu_config = VpuConfiguration(
        vrf=VrfConfiguration(
            vlen_bytes=args.vlen // 8,
            arbitration=args.vpu_vrf_arbitration,
            arbitration_max_wait=args.vpu_vrf_arbitration_max_wait,
        ),
        lane=LaneConfiguration(
            task_entries=args.vpu_lane_task_entries,
            admission=args.vpu_lane_admission,
            alus_per_lane=args.vpu_alus_per_lane,
            integer_multiply_unit=args.vpu_integer_multiply_unit,
            alu=AluConfiguration(
                operand_entries_per_source=args.vpu_alu_operand_entries,
                result_entries=args.vpu_alu_result_entries,
                multiply_latency=args.vpu_alu_multiply_latency,
                divide_latencies=tuple(args.vpu_alu_divide_latencies),
            ),
            fpu=FpuConfiguration(
                operand_entries_per_source=args.vpu_fpu_operand_entries,
                result_entries=args.vpu_fpu_result_entries,
                add_multiply_latency=args.vpu_fpu_add_multiply_latency,
                integer_multiply_latency=(
                    args.vpu_fpu_integer_multiply_latency
                ),
                integer_multiply_initiation_interval=(
                    args.vpu_fpu_integer_multiply_initiation_interval
                ),
                divide_latency=args.vpu_fpu_divide_latency,
            ),
        ),
        interconnect=InterconnectConfiguration(
            packets_per_destination=(
                args.vpu_interconnect_packets_per_destination
            ),
            source_bytes_per_cycle=args.vpu_interconnect_bytes_per_cycle,
            destination_bytes_per_cycle=(
                args.vpu_interconnect_bytes_per_cycle
            ),
            transit_latency=args.vpu_interconnect_transit_latency,
        ),
        slide=SlideConfiguration(
            source_buffers_per_lane=args.vpu_slide_source_buffers,
            assembly_buffers_per_lane=args.vpu_slide_assembly_buffers,
        ),
        command_queue_entries=args.vpu_command_queue_entries,
        max_active_commands=args.vpu_max_active_commands,
        range_chaining=args.vpu_range_chaining,
        range_war=args.vpu_range_war,
        range_waw=args.vpu_range_waw,
        range_slides=args.vpu_range_slides,
        range_war_release=args.vpu_range_war_release,
    )
    # El perfil ara antepone los campos de la fase 4.0, que dependen del
    # número de lanes final (el del usuario, si lo da).
    if ara_profile:
        lanes = apply_overrides(vpu_config, args.vpu_set).vrf.num_lanes
        args.vpu_set = ara_phase40_vpu_sets(lanes) + args.vpu_set
    vpu_config = apply_overrides(vpu_config, args.vpu_set)
    if args.ara_memory_path:
        # Fase 4.0-C: el bus ancho y, si no se da otro, el ancho de banda
        # de memoria son los del puerto de la VPU.
        port_bytes = args.vpu_port_bytes or 4 * vpu_config.vrf.num_lanes
        system.membus.width = port_bytes
        if args.mem_bandwidth is None:
            system.memory.bandwidth = f"{port_bytes * 10**9}B/s"
        if args.vpu_bus_header_cycles is not None:
            system.membus.header_latency = args.vpu_bus_header_cycles
        for bus, latency in (
            (system.membus, args.vpu_bus_latency),
            (system.cpu_xbar, args.cpu_link_latency),
        ):
            if latency is not None:
                (
                    bus.frontend_latency,
                    bus.forward_latency,
                    bus.response_latency,
                ) = latency
    elif args.vpu_port_bytes is not None:
        parser.error("--vpu-port-bytes requires --ara-memory-path")
    elif args.vpu_bus_header_cycles is not None:
        parser.error("--vpu-bus-header-cycles requires --ara-memory-path")
    # Fase 4.0-B: una caché clásica no acepta paquetes de varias líneas;
    # con ella la VPU vuelve a paquetes de una línea.
    line_bytes = int(system.cache_line_size)
    if args.coherent_l1d and vpu_config.memory.packet_bytes > line_bytes:
        print(
            f"riscv_vpu: memory.packet_bytes="
            f"{vpu_config.memory.packet_bytes} needs multi-line packets; "
            f"--coherent-l1d uses {line_bytes}-byte packets"
        )
        vpu_config = apply_override(vpu_config, "memory.packet_bytes", "0")
    system.cpu.vectorEngine = VectorEngine.from_configuration(vpu_config)
    if args.ara_wt_l1d:
        system.cpu.vectorEngine.mem_side = system.cpu.dcache.vector_side
        # Fase 4.0-C: el dato vectorial pasa sin esperar al paquete entero
        # cuando la VPU paga los beats, y sale por el bus ancho propio.
        system.cpu.dcache.vector_cut_through = vpu_config.memory.beat_timing
        if args.ara_memory_path:
            system.cpu.dcache.vector_mem_side = system.membus.cpu_side_ports
    elif args.coherent_l1d:
        # The vector cache obtains ownership and merges partial stores.
        # Unlike Ara, this control also caches vector data.
        system.vpu_cache = Cache(
            size="8KiB",
            assoc=4,
            tag_latency=1,
            data_latency=1,
            response_latency=1,
            mshrs=4,
            tgts_per_mshr=8,
        )
        system.cpu.vectorEngine.mem_side = system.vpu_cache.cpu_side
        system.vpu_cache.mem_side = system.membus.cpu_side_ports
    else:
        system.cpu.vectorEngine.mem_side = system.membus.cpu_side_ports

system.workload = SEWorkload.init_compatible(str(binary))
process = Process()
process.cmd = [str(binary), *args.arguments]
system.cpu.workload = process
system.cpu.createThreads()
system.cpu.createInterruptController()
root = Root(full_system=False, system=system)
m5.instantiate()
exit_event = None
if args.drain_at is not None:
    exit_event = m5.simulate(args.drain_at)
    if exit_event.getCause() == "simulate() limit reached":
        start = m5.curTick()
        m5.drain()
        print(f"Drained from tick {start} to tick {m5.curTick()}")
        exit_event = None
if exit_event is None:
    # simulate() reanuda los objetos drenados antes de continuar.
    exit_event = m5.simulate()
print(f"Exiting at tick {m5.curTick()}: {exit_event.getCause()}")
sys.exit(exit_event.getCode())
