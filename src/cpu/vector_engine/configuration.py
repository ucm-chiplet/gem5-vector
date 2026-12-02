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

"""Valores agrupados por módulo para describir cómo se construirá la VPU.

Estas clases guardan las elecciones de configuración. VectorEngine crea
los recursos y comprueba que los valores se pueden usar juntos en C++.
"""

from dataclasses import (
    dataclass,
    field,
    fields,
)
from typing import Tuple


@dataclass(frozen=True)
class VrfConfiguration:
    """Tamaño del VRF, reparto de sus palabras y arbitraje de sus bancos.

    arbitration (fase 3.3-C del hito 3) elige el árbitro de cada banco:
    "round_robin" rota entre todas las entradas (valor del hito 2);
    "priority" (por defecto desde la fase 3.8) atiende antes los operandos
    y writebacks de la lane que la VLSU y las slides, como Ara. Con
    "priority", una petición de nivel bajo que lleva arbitration_max_wait
    ciclos VPU esperando compite como alta; cero es prioridad estricta,
    como Ara. El valor por defecto conserva el ascenso para que ninguna
    clase espere indefinidamente (decisión del 13 de noviembre de 2026).

    num_clusters (fase 3.7-A del hito 3) agrupa las lanes en bloques
    contiguos del mismo tamaño, como AraXL; debe dividir num_lanes. Uno es
    la VPU sin clusterizar. Con más, la agrupación sólo es descriptiva: los
    recursos siguen siendo comunes y la red separa en sus métricas el
    tráfico dentro y fuera de cada grupo.
    """

    vlen_bytes: int
    lane_word_bytes: int = 8
    num_lanes: int = 4
    num_clusters: int = 1
    banks_per_lane: int = 8
    mapping_policy: str = "word_striped"
    arbitration: str = "priority"
    arbitration_max_wait: int = 64


@dataclass(frozen=True)
class ExecutionConfiguration:
    """Recursos comunes de una clase de unidad de cálculo en cada lane.

    width_bytes limita los bytes de cada bundle y se mantiene igual a la
    palabra del VRF. capacity cuenta bundles aceptados sin resultado
    entregado, por instancia. operand_entries_per_source son las entradas
    de la cola de cada operando de esta clase en cada lane: cada operando
    se lee con su propio flujo, como AluA/AluB en Ara, y una clase ocupada
    no retiene las colas de la otra. Hay tres colas por clase: LHS, RHS y
    el acumulador (vd previo de vmacc/vfmacc), todas con este tamaño. El
    escalar ocupa una entrada RHS replicada sin leer VRF. La cola del
    acumulador sólo la ocupan las operaciones que leen el destino.
    result_entries son los resultados reservados
    hasta WriteAck. task_entries son los contextos de fragmento de la clase
    cuando LaneConfiguration.admission es per_class; cero usa
    LaneConfiguration.task_entries.
    """

    width_bytes: int = 0  # Cero usa el tamaño de palabra del VRF.
    capacity: int = 1
    operand_entries_per_source: int = 2
    result_entries: int = 1
    task_entries: int = 0


@dataclass(frozen=True)
class AluConfiguration(ExecutionConfiguration):
    """ALU entera: perfil temporal por operación, en ciclos de la VPU.

    Suma, multiplicación y mínimo son segmentados. División y resto usan un
    divisor no segmentado: su intervalo de iniciación es su latencia, que
    se da por SEW en el orden 8/16/32/64. Son parámetros del modelo, no
    latencias de hardware verificadas.
    """

    operand_entries_per_source: int = 5
    result_entries: int = 2
    add_latency: int = 1
    add_initiation_interval: int = 1
    multiply_latency: int = 3
    multiply_initiation_interval: int = 1
    minimum_latency: int = 1
    minimum_initiation_interval: int = 1
    divide_latencies: Tuple[int, ...] = (10, 18, 34, 66)


@dataclass(frozen=True)
class FpuConfiguration(ExecutionConfiguration):
    """FPU: pipeline de suma/multiplicación y divisor FP32 no segmentado.

    capacity se aplica al pipeline; el divisor admite un bundle cada vez.
    integer_multiply_* es el perfil de vmul/vmacc cuando
    LaneConfiguration.integer_multiply_unit es "fpu" (fase 3.1-C del hito
    3): comparten entradas y emisión con el pipeline, con latencia propia.
    Desde la fase 3.8, los valores por defecto siguen los registros de
    pipeline de Ara (ara_pkg.sv): LatFCompEW32 = 4, LatFCompEW64 = 5 y
    LatMultiplierEW64/32/16 = 1. capacity = 5 deja el pipeline lleno con
    la latencia más larga, como fpnew segmentado. Son parámetros del modelo,
    no latencias de hardware verificadas ciclo a ciclo.
    add_multiply_64_* es el perfil de la FMA binary64 (fase 3.8, AXPY),
    en el mismo pipeline.
    """

    capacity: int = 5
    operand_entries_per_source: int = 5
    result_entries: int = 2
    add_multiply_latency: int = 4
    add_multiply_initiation_interval: int = 1
    add_multiply_64_latency: int = 5
    add_multiply_64_initiation_interval: int = 1
    integer_multiply_latency: int = 1
    integer_multiply_initiation_interval: int = 1
    divide_latency: int = 12


@dataclass(frozen=True)
class LaneConfiguration:
    """Recursos por lane para fragmentos de las instrucciones activas.

    task_entries limita contextos hasta confirmar writeback. Con admission
    "shared" (comportamiento del hito 2) los comparten ALUs y FPU y se
    llenan en orden de tarea; con "per_class" (fase 3.3-A2 del hito 3, por
    defecto desde la 3.8, como las colas por unidad de Ara) cada clase
    tiene alu.task_entries y fpu.task_entries contextos y el orden de
    tarea se respeta dentro de cada clase. alus_per_lane
    crea instancias de ALU independientes con la misma configuración; no
    cambia el ancho de cada bundle. integer_multiply_unit elige la clase
    que ejecuta vmul y vmacc (fase 3.1-C): "alu" (hito 2) o "fpu" (por
    defecto desde la 3.8), la organización de Ara, que usa sus contextos,
    colas y créditos.
    predicate_entries es la cola de predicados de la lane (fase 3.2): bits
    de v0 recibidos o reservados para fragmentos enmascarados, comunes a
    ALU y FPU.
    """

    task_entries: int = 4
    admission: str = "per_class"
    max_bundle_bytes: int = 0
    alus_per_lane: int = 1
    integer_multiply_unit: str = "fpu"
    predicate_entries: int = 4
    alu: AluConfiguration = field(default_factory=AluConfiguration)
    fpu: FpuConfiguration = field(default_factory=FpuConfiguration)


@dataclass(frozen=True)
class BankConfiguration:
    """Accesos que puede atender un banco y sus tiempos en ciclos.

    Cada R/W sirve su dirección y cada RW sirve una sola dirección por
    oportunidad. initiation_interval se aplica por puerto; latency fija el
    retorno de cada acceso concedido. access_entries acota accesos en curso
    por banco, compartidos entre todos sus puertos. Se necesitan caminos de
    lectura y escritura. Los candidatos denegados permanecen en el emisor.
    """

    read_ports: int = 0
    write_ports: int = 0
    read_write_ports: int = 1
    access_entries: int = 1
    latency: int = 1
    initiation_interval: int = 1


@dataclass(frozen=True)
class VlsuConfiguration:
    """Bloques unit-stride y entradas de la VLSU en cada LRF.

    max_block_bytes limita cada bloque y su buffer, en bytes; debe contener
    elementos enteros de cada SEW habilitado. Los bloques se recortan
    además por línea, página y final del rango. vrf_inputs_per_lane fija
    cuántos accesos por palabra puede ofrecer la VLSU a la vez a cada LRF.
    predicate_entries son los predicados de palabras del VRF que guarda
    para la memoria enmascarada (fase 3.2-C); cero usa el mínimo que
    garantiza progreso, las palabras que puede abarcar un bloque.
    active_blocks son los bloques de una tarea en vuelo a la vez, desde su
    planificación hasta su cierre (fase 3.4-A); cada uno reserva su buffer
    de max_block_bytes. Con 1 se conserva el recorrido del hito 2.
    task_entries son instrucciones de memoria, cargas o stores, aceptadas
    a la vez (fases 3.4-B y 3.4-C); sus bloques se planifican en orden de
    programa y comparten active_blocks. El backend ordena los accesos que
    se solapan en direcciones físicas cuando uno de ellos es un store.
    load_block_bytes y store_block_bytes recortan, si no son cero, los
    bloques de cada sentido por debajo de max_block_bytes (experimentos de
    temporización). early_address_check (fase 4.0-A) comprueba las páginas
    de un acceso unit-stride al aceptarlo y, si ninguna falla, da sus
    direcciones por comprobadas sin esperar a traducir cada bloque.
    burst_max_bytes (fase 4.0-B) agrupa los bloques consecutivos de una
    tarea en ráfagas de hasta ese tamaño dentro de una página, como el
    addrgen de Ara (256 beats del ancho del puerto, cortadas en 4 KiB):
    sólo el primer bloque se traduce con la MMU. Cero, sin ráfagas; si no
    es cero, debe ser al menos max_block_bytes. store_beat_bytes (fase
    4.0-D2) es el beat del puerto (4·N B en Ara): un bloque de store sale
    a memoria con su primer beat y su dato le sigue, como los beats W de
    AXI. Cero, el bloque espera a tener todo su dato.
    """

    max_block_bytes: int = 64
    active_blocks: int = 4
    vrf_inputs_per_lane: int = 1
    predicate_entries: int = 0
    task_entries: int = 4
    load_block_bytes: int = 0
    store_block_bytes: int = 0
    early_address_check: bool = False
    burst_max_bytes: int = 0
    store_beat_bytes: int = 0


@dataclass(frozen=True)
class MemoryBackendConfiguration:
    """Tamaño de las direcciones y paquetes físicos pendientes.

    max_outstanding_packets son paquetes enviados a memoria sin respuesta,
    entre todos los bloques en vuelo (fase 3.4-A). El backend acepta tantos
    bloques lógicos como vlsu.active_blocks. packet_bytes (fase 4.0-B) es
    el corte de los paquetes: cero usa la línea; un múltiplo de la línea
    hasta la página sólo vale si el camino de memoria de la VPU acepta
    paquetes de varias líneas (no con una caché clásica).
    max_outstanding_bursts limita las ráfagas (vlsu.burst_max_bytes) con
    paquetes en vuelo; cero, sin límite. Por defecto 4, como MaxMstTrans
    en ara_soc. beat_timing (fase 4.0-C) reparte la llegada del dato de
    cada respuesta de carga a lo largo de su payloadDelay, como los beats
    de AXI: cada palabra se escribe en el VRF cuando han llegado sus bytes.
    """

    address_bits: int = 64
    max_outstanding_packets: int = 4
    packet_bytes: int = 0
    max_outstanding_bursts: int = 4
    beat_timing: bool = False


@dataclass(frozen=True)
class InterconnectConfiguration:
    """Modelo de red entre lanes, espacio, velocidad y tiempo de viaje.

    model elige la implementación al construir la VPU; sólo existe
    "crossbar". Los tamaños son bytes y las velocidades, bytes por ciclo;
    un cero usa lane_word_bytes. packets_per_destination y
    bytes_per_destination acotan los paquetes aceptados y no entregados
    hacia cada destino. transit_latency son ciclos tras el servicio.
    """

    model: str = "crossbar"
    max_packet_bytes: int = 0  # Cero usa lane_word_bytes.
    packets_per_destination: int = 1
    bytes_per_destination: int = 0
    source_bytes_per_cycle: int = 0
    destination_bytes_per_cycle: int = 0
    transit_latency: int = 1


@dataclass(frozen=True)
class SlideConfiguration:
    """Recursos de SlideUnit en cada lane para vslide1up y vslide1down.

    vrf_inputs_per_lane son las entradas que ofrece a cada LRF.
    source_buffers_per_lane son palabras fuente leídas hasta copiar o
    entregar a la red sus bytes. assembly_buffers_per_lane son palabras
    destino en construcción hasta su WriteAck; hacen falta al menos dos.
    row_steps (fase 4.0-D) da a las filas destino el ritmo de la SLDU de
    Ara: un paso por ciclo y tantos pasos por fila como filas fuente la
    alimentan (2 en una slide de un elemento). release_on_grant libera el
    ensamblado al conceder el LRF la escritura, como la cola de resultados
    de Ara; la tarea sigue cerrándose con el último WriteAck.
    """

    vrf_inputs_per_lane: int = 1
    source_buffers_per_lane: int = 1
    assembly_buffers_per_lane: int = 2
    row_steps: bool = False
    release_on_grant: bool = False


@dataclass(frozen=True)
class MaskConfiguration:
    """Recursos de MaskUnit (fase 3.2 del hito 3), como la MASKU de Ara.

    vrf_inputs_per_lane son las entradas que ofrece a cada LRF para leer
    v0. task_entries son tareas aceptadas; sólo la más antigua avanza.
    v0_buffer_words son palabras de v0 leídas o en lectura cuyos bits aún
    no se han enviado a todas sus lanes destino.
    """

    vrf_inputs_per_lane: int = 1
    task_entries: int = 1
    v0_buffer_words: int = 2


@dataclass(frozen=True)
class CollectiveConfiguration:
    """Recursos de CollectiveUnit (fase 3.6-C del hito 3).

    Es la estructura de los trabajos colectivos (reducciones y retornos
    escalares de los hitos 4 y 5); ningún comando la activa todavía.
    vrf_inputs_per_lane son las entradas que ofrece a cada LRF.
    source_buffers_per_lane son palabras fuente leídas o en lectura hasta
    combinarlas. combine_latency son los ciclos que ocupa el combinador de
    una lane por palabra o contribución recibida.
    """

    vrf_inputs_per_lane: int = 1
    source_buffers_per_lane: int = 2
    combine_latency: int = 1


@dataclass(frozen=True)
class VpuConfiguration:
    """Reúne las elecciones para construir una VPU en una sola descripción.

    Cada parte describe un módulo y sus valores no cambian tras crearla.
    VectorEngine comprueba la composición al construir los recursos reales.
    Allí los anchos con valor cero toman el tamaño de palabra del VRF.

    El backend admite suma y memoria de 8/16/32/64 bits en el perfil SEW/LMUL
    de fase 2.2. supported_sews y supported_lmuls habilitan su intersección
    con ese perfil, no todas las parejas del producto cartesiano. La fase 3
    temporiza sus recursos locales y la fase 4 agrupa la memoria unit-stride
    en bloques, sin red. La fase 5 admite hasta max_active_commands
    comandos activos independientes; la memoria sigue siendo una barrera.
    La fase 6 añade Mul/Div/resto enteros, FP32 y varias ALUs por lane.
    La fase 7 añade la red entre lanes (crossbar) y las slides de un
    elemento sin predicación. La fase 3.2 del hito 3 añade la predicación
    de la aritmética con MaskUnit (mask) y la cola de predicados de cada
    lane (lane.predicate_entries).
    LMUL usa exponentes de dos (-3 para mf8, 3 para m8).
    Desde la fase 3.8 del hito 3, los valores por defecto siguen a Ara en
    su configuración por defecto (4 lanes, 8 bancos, colas de Ara y todos
    los mecanismos del hito 3 activados). Los anteriores, del hito 2, se
    recuperan con el perfil hito2 de configs/example/riscv_vpu.py y se
    registran en documentacion/hito3/Valores por defecto - de hito 2 a
    Ara.md. Las rutas CPU se documentan por separado.
    range_chaining (fase 3.3-A del hito 3) deja que un consumidor
    aritmético con RAW sobre un productor aritmético empiece antes y espere
    cada palabra del VRF; desactivado reproduce los tiempos del hito 2.
    range_war (fase 3.3-B) hace lo mismo con WAR entre comandos
    aritméticos: el escritor empieza y espera cada palabra.
    range_war_release elige cuándo queda libre: "read", cuando el lector
    la ha leído (límite de RVV), o "result", cuando el lector ha escrito
    su resultado de esos elementos (momento de Ara).
    range_waw (fase 3.3-B2) permite iniciar escritores aritméticos del
    mismo destino; sus escrituras esperan, por palabra, las escrituras y
    lecturas anteriores. RAW y WAR mantienen sus opciones independientes.
    Desde la fase 3.5-B, con cualquiera de las tres opciones activa, las
    cargas y los stores también se registran: la VLSU espera cada palabra
    y los riesgos habilitados se relajan también con la memoria.
    range_slides (fase 3.6-A) registra también las slides: los riesgos
    habilitados se resuelven por palabra con ellas, como productoras y
    como consumidoras. Requiere alguna de las tres opciones anteriores.
    memory_compute_overlap (fase 3.5-A) deja que la memoria conviva con
    aritmética y slides: lo que no es memoria sólo espera a que toda
    memoria anterior tenga sus direcciones traducidas sin fault.
    Desactivado conserva la barrera de memoria del hito 2.
    """

    vrf: VrfConfiguration
    lane: LaneConfiguration = field(default_factory=LaneConfiguration)
    bank: BankConfiguration = field(default_factory=BankConfiguration)
    vlsu: VlsuConfiguration = field(default_factory=VlsuConfiguration)
    memory: MemoryBackendConfiguration = field(
        default_factory=MemoryBackendConfiguration
    )
    interconnect: InterconnectConfiguration = field(
        default_factory=InterconnectConfiguration
    )
    slide: SlideConfiguration = field(default_factory=SlideConfiguration)
    mask: MaskConfiguration = field(default_factory=MaskConfiguration)
    collective: CollectiveConfiguration = field(
        default_factory=CollectiveConfiguration
    )
    supported_sews: Tuple[int, ...] = (8, 16, 32, 64)
    supported_lmuls: Tuple[int, ...] = (-3, -2, -1, 0, 1, 2, 3)
    elen_bits: int = 64
    command_queue_entries: int = 8
    max_active_commands: int = 8
    range_chaining: bool = True
    range_war: bool = True
    range_waw: bool = True
    range_slides: bool = True
    memory_compute_overlap: bool = True
    range_war_release: str = "result"
    target_byte_order: str = "little"

    def parameters(self):
        """Convierte la descripción en los argumentos que espera VectorEngine.

        Por ejemplo, lane.alu.width_bytes se convierte en alu_width_bytes.
        Sólo cambia la organización de los valores: las comprobaciones se
        hacen al construir la VPU. Devuelve listas nuevas para que usarlas
        como parámetros no permita modificar esta descripción.
        """
        # Traducir los nombres que difieren entre módulos y parámetros gem5.
        result = {
            "vlen_bytes": self.vrf.vlen_bytes,
            "lane_word_bytes": self.vrf.lane_word_bytes,
            "num_lanes": self.vrf.num_lanes,
            "num_clusters": self.vrf.num_clusters,
            "banks_per_lane": self.vrf.banks_per_lane,
            "mapping_policy": self.vrf.mapping_policy,
            "vrf_arbitration": self.vrf.arbitration,
            "vrf_arbitration_max_wait": self.vrf.arbitration_max_wait,
            "supported_sews": list(self.supported_sews),
            "supported_lmuls": list(self.supported_lmuls),
            "elen_bits": self.elen_bits,
            "command_queue_entries": self.command_queue_entries,
            "max_active_commands": self.max_active_commands,
            "range_chaining": self.range_chaining,
            "range_war": self.range_war,
            "range_waw": self.range_waw,
            "range_slides": self.range_slides,
            "memory_compute_overlap": self.memory_compute_overlap,
            "range_war_release": self.range_war_release,
            "target_byte_order": self.target_byte_order,
            "lane_task_entries": self.lane.task_entries,
            "lane_admission": self.lane.admission,
            "max_bundle_bytes": self.lane.max_bundle_bytes,
            "alus_per_lane": self.lane.alus_per_lane,
            "integer_multiply_unit": self.lane.integer_multiply_unit,
            "lane_predicate_entries": self.lane.predicate_entries,
            "memory_max_block_bytes": self.vlsu.max_block_bytes,
            "memory_load_block_bytes": self.vlsu.load_block_bytes,
            "memory_store_block_bytes": self.vlsu.store_block_bytes,
            "memory_early_address_check": self.vlsu.early_address_check,
            "memory_burst_max_bytes": self.vlsu.burst_max_bytes,
            "memory_store_beat_bytes": self.vlsu.store_beat_bytes,
            "memory_packet_bytes": self.memory.packet_bytes,
            "memory_max_outstanding_bursts": self.memory.max_outstanding_bursts,
            "memory_beat_timing": self.memory.beat_timing,
            "memory_active_blocks": self.vlsu.active_blocks,
            "memory_vrf_inputs_per_lane": self.vlsu.vrf_inputs_per_lane,
            "memory_predicate_entries": self.vlsu.predicate_entries,
            "memory_task_entries": self.vlsu.task_entries,
            "address_bits": self.memory.address_bits,
            "memory_max_outstanding_packets": (
                self.memory.max_outstanding_packets
            ),
            "interconnect_model": self.interconnect.model,
            "interconnect_max_packet_bytes": self.interconnect.max_packet_bytes,
            "interconnect_packets_per_destination": (
                self.interconnect.packets_per_destination
            ),
            "interconnect_bytes_per_destination": (
                self.interconnect.bytes_per_destination
            ),
            "interconnect_source_bytes_per_cycle": (
                self.interconnect.source_bytes_per_cycle
            ),
            "interconnect_destination_bytes_per_cycle": (
                self.interconnect.destination_bytes_per_cycle
            ),
            "interconnect_transit_latency": self.interconnect.transit_latency,
        }
        # Los campos de SlideUnit toman el prefijo slide_, los de MaskUnit,
        # mask_, y los de CollectiveUnit, collective_.
        for member in fields(self.slide):
            result[f"slide_{member.name}"] = getattr(self.slide, member.name)
        for member in fields(self.mask):
            result[f"mask_{member.name}"] = getattr(self.mask, member.name)
        for member in fields(self.collective):
            result[f"collective_{member.name}"] = getattr(
                self.collective, member.name
            )
        # Cada campo de la ALU o la FPU se convierte en el parámetro con el
        # prefijo de su unidad; las tuplas se copian como listas.
        for name in ("alu", "fpu"):
            unit = getattr(self.lane, name)
            for member in fields(unit):
                value = getattr(unit, member.name)
                if isinstance(value, tuple):
                    value = list(value)
                result[f"{name}_{member.name}"] = value
        # Los campos del banco siguen la misma regla, con el prefijo bank_.
        for member in (
            "read_ports",
            "write_ports",
            "read_write_ports",
            "access_entries",
            "latency",
            "initiation_interval",
        ):
            result[f"bank_{member}"] = getattr(self.bank, member)
        return result
