/*
 * Copyright (c) 2026 Félix Garcia Narocki (UCM)
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met: redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer;
 * redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution;
 * neither the name of the copyright holders nor the names of its
 * contributors may be used to endorse or promote products derived from
 * this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "cpu/vector_engine/vpu/interconnect/vector_interconnect.hh"

#include <algorithm>

#include "base/logging.hh"
#include "cpu/vector_engine/vpu/interconnect/crossbar_interconnect.hh"

namespace gem5::vector_engine
{

bool
InterconnectPacket::valid(const InterconnectCapabilities &caps) const
{
    // Un movimiento de registro conserva el tamaño entre fuente y destino;
    // un predicado lleva bytes de v0 que controlan una palabra destino de
    // otro tamaño (TransferKind). En ambos los datos son los de la fuente.
    bool shape = false;
    if (kind == TransferKind::RegisterMove ||
        kind == TransferKind::Contribution) {
        shape = sourceRange.size == destinationRange.size;
    } else if (kind == TransferKind::Predicate) {
        shape = true;
    }
    return key.valid() && caps.maxPacketBytes && caps.packetsPerDestination &&
           caps.bytesPerDestination >= caps.maxPacketBytes &&
           caps.sourceBytesPerCycle && caps.destinationBytesPerCycle &&
           sourceLane < caps.endpoints && destinationLane < caps.endpoints &&
           shape && sourceRange.valid() && destinationReg.naturallyAligned() &&
           destinationRange.valid() && data.size() == sourceRange.size &&
           data.size() <= caps.maxPacketBytes &&
           byteEnable.size() == data.size() &&
           std::all_of(
               byteEnable.begin(), byteEnable.end(),
               [](uint8_t value) { return value <= 1; });
}

std::unique_ptr<VectorInterconnect>
makeInterconnect(ClockedObject &owner, statistics::Group &stats_parent,
                 const InterconnectParameters &parameters)
{
    switch (parameters.model) {
        case InterconnectModelKind::Crossbar:
            return std::make_unique<CrossbarInterconnect>(owner, stats_parent,
                                                          parameters);
        default:
            fatal("Unknown vector interconnect model");
    }
}

} // namespace gem5::vector_engine
