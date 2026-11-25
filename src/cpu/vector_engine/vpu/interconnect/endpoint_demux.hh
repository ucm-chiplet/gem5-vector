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

#ifndef __CPU_VECTOR_ENGINE_VPU_INTERCONNECT_ENDPOINT_DEMUX_HH__
#define __CPU_VECTOR_ENGINE_VPU_INTERCONNECT_ENDPOINT_DEMUX_HH__

#include "base/logging.hh"
#include "cpu/vector_engine/vpu/interconnect/vector_interconnect.hh"

namespace gem5::vector_engine
{

/**
 * Receptor único de una lane en la red, que reparte cada paquete según su
 * clase de tráfico (TransferKind): los movimientos de registro van al
 * agente de SlideUnit, los predicados a la cola de máscaras de la lane
 * (fase 3.2) y las contribuciones al agente de CollectiveUnit (3.6-C). La red
 * sigue viendo un receptor por destino y no conoce las clases; cada receptor
 * final reserva su propio recurso, así que una clase llena no retiene a la
 * otra más allá de la capacidad común de la red.
 *
 * No guarda estado: una reserva y su entrega posterior van al mismo
 * receptor porque ambas se eligen por el kind del mismo paquete. Los
 * receptores finales deben sobrevivir a este objeto.
 */
class EndpointDemux : public InterconnectReceiver
{
  public:
    EndpointDemux(InterconnectReceiver &register_moves,
                  InterconnectReceiver &predicates,
                  InterconnectReceiver &contributions)
        : registerMoves(register_moves),
          predicates(predicates),
          contributions(contributions)
    {}

    bool
    reserveReception(TransferKey key, TransferKind kind,
                     uint32_t bytes) override
    {
        return target(kind).reserveReception(key, kind, bytes);
    }

    void
    receive(const InterconnectPacket &packet) override
    {
        target(packet.kind).receive(packet);
    }

  private:
    InterconnectReceiver &registerMoves;
    InterconnectReceiver &predicates;
    InterconnectReceiver &contributions;

    InterconnectReceiver &
    target(TransferKind kind)
    {
        switch (kind) {
            case TransferKind::RegisterMove:
                return registerMoves;
            case TransferKind::Predicate:
                return predicates;
            case TransferKind::Contribution:
                return contributions;
        }
        panic("Interconnect packet of an unknown transfer kind");
    }
};

} // namespace gem5::vector_engine

#endif // __CPU_VECTOR_ENGINE_VPU_INTERCONNECT_ENDPOINT_DEMUX_HH__
