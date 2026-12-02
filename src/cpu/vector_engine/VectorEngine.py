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

from m5.objects.ClockedObject import ClockedObject
from m5.params import (
    Param,
    RequestPort,
    VectorParam,
)


class VectorEngine(ClockedObject):
    type = "VectorEngine"
    cxx_class = "gem5::vector_engine::VectorEngine"
    cxx_header = "cpu/vector_engine/vector_engine.hh"

    # La configuración de ejecución fija geometría y soporte explícitamente.
    vlen_bytes = Param.UInt32("Vector register length in bytes")
    lane_word_bytes = Param.UInt32("Bytes per lane word; multiple of four")
    num_lanes = Param.UInt32("Number of physical lanes")
    num_clusters = Param.UInt32(
        1,
        "Lane groups as contiguous equal blocks (as AraXL); must divide "
        "num_lanes. 1 is the unclustered VPU; more only describe the "
        "grouping and split network metrics, with shared resources",
    )
    banks_per_lane = Param.UInt32("Number of VRF banks per lane")
    supported_lmuls = VectorParam.Int(
        "Supported LMUL exponents: -3 (mf8) through 3 (m8)"
    )
    supported_sews = VectorParam.UInt32(
        [8, 16, 32, 64], "Enabled backend SEWs; implemented widths: 8/16/32/64"
    )
    elen_bits = Param.UInt32(64, "Must match the connected CPU ELEN")
    max_active_commands = Param.UInt32(
        8, "Commands started and not yet completed; <= command_queue_entries"
    )
    range_chaining = Param.Bool(
        True, "Arithmetic RAW waits per VRF word instead of per command"
    )
    range_war = Param.Bool(
        True, "Arithmetic WAR waits per VRF word instead of per command"
    )
    range_waw = Param.Bool(
        True, "Arithmetic WAW waits per VRF word instead of per command"
    )
    range_slides = Param.Bool(
        True,
        "Slides join word availability: the enabled range hazards (RAW, "
        "WAR, WAW) are resolved per VRF word also with slides",
    )
    memory_compute_overlap = Param.Bool(
        True,
        "Vector memory overlaps arithmetic and slides; younger non-memory "
        "commands wait only for older memory address checks",
    )
    range_war_release = Param.String(
        "result", "WAR word release: read (RVV limit) or result (Ara timing)"
    )
    mapping_policy = Param.String("word_striped", "VRF placement policy")
    vrf_arbitration = Param.String(
        "priority",
        "VRF bank arbiter: round_robin (hito 2) or priority (lane over "
        "VLSU and slides, as Ara)",
    )
    vrf_arbitration_max_wait = Param.Cycles(
        64,
        "With priority, VPU cycles a low-priority request waits before "
        "competing as high; 0 is strict priority, as Ara",
    )
    command_queue_entries = Param.UInt32(
        8, "Command capacity: reservations, pending and active commands"
    )
    lane_task_entries = Param.UInt32(
        4, "Fragment contexts per lane until writeback, shared by tasks"
    )
    lane_admission = Param.String(
        "per_class", "Lane fragment contexts: shared or per_class (ALU/FPU)"
    )
    alu_task_entries = Param.UInt32(
        0, "ALU fragment contexts with per_class; 0 uses lane_task_entries"
    )
    fpu_task_entries = Param.UInt32(
        0, "FPU fragment contexts with per_class; 0 uses lane_task_entries"
    )
    max_bundle_bytes = Param.UInt32(0, "Zero resolves to lane_word_bytes")
    alus_per_lane = Param.UInt32(1, "Independent ALU instances per lane")
    lane_predicate_entries = Param.UInt32(
        4, "Predicate queue entries per lane for masked fragments"
    )
    # Fase 3.1-C: unidad que ejecuta vmul y vmacc. alu conserva el hito 2;
    # fpu es la organización de Ara (simd_mul dentro de la VMFPU).
    integer_multiply_unit = Param.String(
        "fpu", "Lane unit for integer vmul/vmacc: alu or fpu"
    )
    # Grupo de ALUs: buffers propios de la clase y perfil por operación.
    alu_width_bytes = Param.UInt32(0, "Zero resolves to lane_word_bytes")
    alu_capacity = Param.UInt32(1, "Pending bundles per ALU instance")
    alu_operand_entries_per_source = Param.UInt32(
        5,
        "ALU-class entries in each operand queue per lane, including "
        "scalars; each operand is read by its own stream",
    )
    alu_result_entries = Param.UInt32(
        2, "ALU-class result credits per lane, until WriteAck"
    )
    alu_add_latency = Param.Cycles(1, "Integer add latency in VPU cycles")
    alu_add_initiation_interval = Param.Cycles(
        1, "Minimum VPU cycles between integer add admissions"
    )
    alu_multiply_latency = Param.Cycles(
        3, "Integer multiply latency in VPU cycles"
    )
    alu_multiply_initiation_interval = Param.Cycles(
        1, "Minimum VPU cycles between integer multiply admissions"
    )
    # vmin/vminu: comparador segmentado. El valor por defecto replica la
    # suma; es un parámetro del modelo, no una latencia calibrada.
    alu_minimum_latency = Param.Cycles(
        1, "Integer minimum latency in VPU cycles"
    )
    alu_minimum_initiation_interval = Param.Cycles(
        1, "Minimum VPU cycles between integer minimum admissions"
    )
    alu_divide_latencies = VectorParam.UInt32(
        [10, 18, 34, 66],
        "Unpipelined divide/remainder latency for SEW 8/16/32/64",
    )
    # FPU: pipeline de suma/multiplicación y divisor no segmentado.
    fpu_width_bytes = Param.UInt32(0, "Zero resolves to lane_word_bytes")
    fpu_capacity = Param.UInt32(
        5, "Pending bundles in the FPU add/multiply pipeline"
    )
    fpu_operand_entries_per_source = Param.UInt32(
        5,
        "FPU-class entries in each operand queue per lane; each operand "
        "is read by its own stream",
    )
    fpu_result_entries = Param.UInt32(
        2, "FPU-class result credits per lane, until WriteAck"
    )
    fpu_add_multiply_latency = Param.Cycles(
        4, "FP add/multiply latency in VPU cycles"
    )
    fpu_add_multiply_initiation_interval = Param.Cycles(
        1, "Minimum VPU cycles between FP add/multiply admissions"
    )
    # FMA binary64 (fase 3.8, AXPY): mismo pipeline, perfil propio.
    fpu_add_multiply_64_latency = Param.Cycles(
        5, "FP64 fused multiply-add latency in VPU cycles"
    )
    fpu_add_multiply_64_initiation_interval = Param.Cycles(
        1, "Minimum VPU cycles between FP64 fused multiply-add admissions"
    )
    # Multiplicación entera en la FPU: comparte entradas y emisión con el
    # pipeline de suma/multiplicación, con perfil propio. Los valores por
    # defecto replican alu_multiply_* para comparar sólo la ubicación.
    fpu_integer_multiply_latency = Param.Cycles(
        1, "Integer multiply latency in the FPU, in VPU cycles"
    )
    fpu_integer_multiply_initiation_interval = Param.Cycles(
        1,
        "Minimum VPU cycles before the next FPU admission after an "
        "integer multiply",
    )
    fpu_divide_latency = Param.Cycles(
        12, "Unpipelined FP32 divide latency in VPU cycles"
    )
    bank_read_ports = Param.UInt32(0, "Dedicated read ports per bank")
    bank_write_ports = Param.UInt32(0, "Dedicated write ports per bank")
    bank_read_write_ports = Param.UInt32(1, "Shared RW ports per bank")
    bank_access_entries = Param.UInt32(1, "Pending accesses per bank")
    bank_latency = Param.Cycles(1, "Bank response latency in VPU cycles")
    bank_initiation_interval = Param.Cycles(
        1, "Minimum VPU cycles between accesses on each bank port"
    )
    memory_max_block_bytes = Param.UInt32(
        64, "Maximum bytes per unit-stride block and block buffer"
    )
    memory_load_block_bytes = Param.UInt32(
        0, "Optional smaller unit-stride load block (zero uses common limit)"
    )
    memory_store_block_bytes = Param.UInt32(
        0, "Optional smaller unit-stride store block (zero uses common limit)"
    )
    memory_burst_max_bytes = Param.UInt32(
        0,
        "Bytes of a unit-stride burst sharing one translation within a page "
        "(phase 4.0-B); zero disables bursts",
    )
    memory_store_beat_bytes = Param.UInt32(
        0,
        "Port beat bytes (phase 4.0-D2): a store block is sent with its "
        "first beat and its data follows; zero waits for the whole block",
    )
    memory_packet_bytes = Param.UInt32(
        0,
        "Physical packet boundary, a power-of-two multiple of the cache line "
        "up to the page (phase 4.0-B); zero uses the cache line",
    )
    memory_max_outstanding_bursts = Param.UInt32(
        4,
        "Bursts with packets in flight at once (phase 4.0-B); zero means "
        "no limit",
    )
    memory_beat_timing = Param.Bool(
        False,
        "Make load bytes available beat by beat over the response "
        "payloadDelay instead of all at the header (phase 4.0-C)",
    )
    memory_early_address_check = Param.Bool(
        False,
        "Check the pages of a unit-stride access when the VLSU accepts it "
        "and report its addresses as checked if none faults (phase 4.0-A)",
    )
    memory_active_blocks = Param.UInt32(
        4, "VLSU blocks in flight per task, from planning to close"
    )
    memory_task_entries = Param.UInt32(
        4, "Vector memory instructions accepted by the VLSU at once"
    )
    memory_predicate_entries = Param.UInt32(
        0,
        "VLSU predicate entries for masked memory; zero resolves to the "
        "VRF words one block can span",
    )
    memory_vrf_inputs_per_lane = Param.UInt32(
        1, "Persistent VLSU word-access inputs per lane register file"
    )
    memory_max_outstanding_packets = Param.UInt32(
        4, "Physical packets sent to memory without response"
    )
    interconnect_model = Param.String(
        "crossbar", "Inter-lane transport model; only crossbar exists"
    )
    interconnect_max_packet_bytes = Param.UInt32(0, "Zero resolves to a word")
    interconnect_packets_per_destination = Param.UInt32(1, "Packet entries")
    interconnect_bytes_per_destination = Param.UInt32(
        0, "Receive buffer bytes"
    )
    interconnect_source_bytes_per_cycle = Param.UInt32(
        0, "Injection bytes/cycle"
    )
    interconnect_destination_bytes_per_cycle = Param.UInt32(
        0, "Delivery bytes/cycle"
    )
    interconnect_transit_latency = Param.Cycles(1, "Transit excluding service")
    # SlideUnit: entradas al LRF y buffers por lane (vslide1up/down).
    slide_vrf_inputs_per_lane = Param.UInt32(
        1, "Persistent slide word-access inputs per lane register file"
    )
    slide_source_buffers_per_lane = Param.UInt32(
        1, "Read source words per lane until copied or accepted by network"
    )
    slide_assembly_buffers_per_lane = Param.UInt32(
        2, "Destination words per lane until WriteAck; at least two"
    )
    slide_row_steps = Param.Bool(
        False,
        "Pace destination rows like Ara's SLDU: one step per cycle and as "
        "many steps per row as source rows feed it (phase 4.0-D)",
    )
    slide_release_on_grant = Param.Bool(
        False,
        "Free an assembly buffer when the LRF grants its write, as Ara's "
        "result queue, instead of at its WriteAck (phase 4.0-D)",
    )
    # MaskUnit (fase 3.2): lectura de v0 y reparto de sus bits a las lanes.
    mask_vrf_inputs_per_lane = Param.UInt32(
        1, "Persistent mask v0-read inputs per lane register file"
    )
    mask_task_entries = Param.UInt32(
        1, "Accepted mask tasks; only the oldest reads and sends"
    )
    mask_v0_buffer_words = Param.UInt32(
        2, "v0 words read or in flight until all their predicates leave"
    )
    # CollectiveUnit (fase 3.6-C): trabajos que reúnen varias lanes. Ningún
    # comando los activa todavía.
    collective_vrf_inputs_per_lane = Param.UInt32(
        1, "Persistent collective word-access inputs per lane register file"
    )
    collective_source_buffers_per_lane = Param.UInt32(
        2, "Source words per lane read or in flight until combined"
    )
    collective_combine_latency = Param.UInt32(
        1, "VPU cycles a lane combiner takes per source word or contribution"
    )
    address_bits = Param.Unsigned("Target address width: 32 or 64")
    target_byte_order = Param.ByteOrder("Target CPU byte order")

    mem_side = RequestPort("Vector memory timing requests and responses")

    @classmethod
    def from_configuration(cls, configuration, **kwargs):
        """Crea la VPU a partir de una VpuConfiguration.

        kwargs permite añadir argumentos gem5, como el dominio de reloj.
        Un parámetro no puede aparecer también en configuration: sería
        ambiguo qué valor usar. El constructor C++ comprueba los tamaños y
        recursos; los puertos se conectan después en el script de simulación.
        """
        from m5.objects.configuration import VpuConfiguration

        if not isinstance(configuration, VpuConfiguration):
            raise TypeError("Expected a VpuConfiguration")
        values = configuration.parameters()
        # Cada ajuste debe venir de una sola fuente, sin sobrescribir valores.
        duplicates = values.keys() & kwargs.keys()
        if duplicates:
            raise ValueError(f"Duplicate VPU settings: {sorted(duplicates)}")
        return cls(**values, **kwargs)
