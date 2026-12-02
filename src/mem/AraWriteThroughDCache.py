# Copyright (c) 2026 Félix Garcia Narocki (UCM)
# SPDX-License-Identifier: BSD-3-Clause

from m5.objects.ClockedObject import ClockedObject
from m5.params import *


class AraWriteThroughDCache(ClockedObject):
    """Experimental CVA6-style data path for one MinorCPU and one VPU."""

    type = "AraWriteThroughDCache"
    cxx_class = "gem5::AraWriteThroughDCache"
    cxx_header = "mem/ara_write_through_dcache.hh"

    cpu_side = ResponsePort("Scalar data requests")
    vector_side = ResponsePort("Translated vector data requests")
    mem_side = RequestPort("Shared memory")
    vector_mem_side = RequestPort(
        "Optional own memory path for vector accesses (phase 4.0-C); "
        "unconnected, they share mem_side"
    )

    entries = Param.Unsigned(16, "Total outstanding accesses")
    write_buffer_entries = Param.Unsigned(8, "Outstanding scalar writes")
    lookup_latency = Param.Cycles(1, "Scalar lookup or vector ingress latency")
    invalidate_latency = Param.Cycles(1, "Service cycles per vector line")
    relaxed_issue = Param.Bool(
        False, "Overlap reads and bypass blocked accesses"
    )
    early_invalidation = Param.Bool(False, "Invalidate once a store is sent")
    vector_cut_through = Param.Bool(
        False,
        "Forward vector data without waiting for the whole packet: the "
        "remaining payloadDelay travels with it (phase 4.0-C)",
    )
