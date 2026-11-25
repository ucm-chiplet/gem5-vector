// Copyright (c) 2026 Félix Garcia Narocki (UCM)
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __CPU_VECTOR_ENGINE_VPU_REGISTER_FILE_VRF_PORT_HH__
#define __CPU_VECTOR_ENGINE_VPU_REGISTER_FILE_VRF_PORT_HH__

#include <cstddef>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <variant>

#include "base/logging.hh"
#include "cpu/vector_engine/common/vrf_types.hh"
#include "sim/clocked_object.hh"
#include "sim/eventq.hh"

namespace gem5::vector_engine
{

// Within one VPU edge, returns precede local progress and VRF arbitration.
// New requests always become eligible on the next edge. These priorities
// therefore do not let callback invocation order change the candidate set.
inline constexpr Event::Priority VpuResponsePriority = -2;
inline constexpr Event::Priority VpuProgressPriority = 1;
inline constexpr Event::Priority VrfArbitrationPriority = 2;

/** Convert a positive VPU-cycle delay without wrapping the tick deadline. */
inline Tick
vpuClockEdge(ClockedObject &owner, Cycles delay)
{
    const Tick edge = owner.clockEdge();
    const auto cycles = static_cast<uint64_t>(delay);
    panic_if(!cycles || cycles > (std::numeric_limits<Tick>::max() - edge) /
                                     owner.clockPeriod(),
             "VPU cycle delay is zero or its tick deadline overflows");
    return edge + cycles * owner.clockPeriod();
}

using VrfRequest = std::variant<VrfReadRequest, VrfWriteRequest>;

inline const VrfAccess &
vrfAccess(const VrfRequest &request)
{
    return std::visit(
        [](const auto &value) -> const VrfAccess & { return value.access; },
        request);
}

inline bool
isVrfWrite(const VrfRequest &request)
{
    return std::holds_alternative<VrfWriteRequest>(request);
}

/**
 * A persistent request owned by a lane context, a word access of the
 * active VLSU block or a word access of the active slide task.
 * The producer reserves response space before exposing this descriptor and
 * keeps its address, identity and contents stable until granted().
 * eligibleAt is fixed when the request is prepared, at the next VPU edge.
 */
struct VrfOffer
{
    const VrfRequest *request = nullptr;
    Tick eligibleAt = 0;
    Tick publishedAt = 0;
};

/**
 * Papel de un puerto de entrada del LRF frente al árbitro (fase 3.3-C).
 * Agrupa entradas con el mismo papel: los tres flujos de operandos de una
 * clase de unidad, los writebacks de los contextos de la lane, los accesos
 * de la VLSU y los de SlideUnit. Distingue lecturas de ALU y FPU para medir
 * qué unidad pierde ciclos; un grupo no es una identidad de comando.
 * Mask son las lecturas de v0 de MaskUnit (fase 3.2) y Collective, los
 * accesos de CollectiveUnit (fase 3.6-C).
 */
enum class VrfRequesterGroup : uint8_t
{
    AluOperand,
    FpuOperand,
    LaneWriteback,
    Vlsu,
    Slide,
    Mask,
    Collective,
};

inline constexpr std::size_t NumVrfRequesterGroups = 7;

/** Nombre corto para estadísticas y trazas. */
inline const char *
vrfRequesterGroupName(VrfRequesterGroup group)
{
    switch (group) {
        case VrfRequesterGroup::AluOperand:
            return "aluOperand";
        case VrfRequesterGroup::FpuOperand:
            return "fpuOperand";
        case VrfRequesterGroup::LaneWriteback:
            return "laneWriteback";
        case VrfRequesterGroup::Vlsu:
            return "vlsu";
        case VrfRequesterGroup::Slide:
            return "slide";
        case VrfRequesterGroup::Mask:
            return "mask";
        case VrfRequesterGroup::Collective:
            return "collective";
    }
    return "unknown";
}

/**
 * One statically bound input to a local VRF arbiter, with at most one offer.
 * peek() has no side effects and allocates no request storage in the LRF.
 * An ungranted request remains in its producer; there is no denied FIFO.
 *
 * granted() transfers the operation to the bank and obliges the LRF to
 * return exactly one ReadResponse or WriteAck. It is not a response itself.
 * The LRF copies the granted request and installs return state before this
 * callback. Producers mark their access as waiting before any response.
 * A granted request disappears from peek(), but its producer retains the
 * association and reserved reception until the terminal response arrives.
 *
 * Ports are bound only during construction. Producers, LRF and callbacks
 * survive until all offers, granted operations and responses have drained.
 * This protocol is internal to the VPU and does not use CPU grant tokens.
 */
struct VrfRequestPort
{
    using Peek = std::function<std::optional<VrfOffer>()>;
    using Grant = std::function<void(const VrfAccessKey &)>;

    Peek peek;
    Grant granted;
    // Nombre del peticionario para trazas (AluA, Dst0, Vlsu0...); no
    // interviene en el arbitraje.
    std::string name;
    // Grupo del peticionario (fase 3.3-C). Lo fija quien crea el puerto y
    // es obligatorio al enlazarlo: decide el nivel de prioridad y agrupa
    // las estadísticas. El árbitro no lo deduce del nombre ni del índice.
    std::optional<VrfRequesterGroup> group;
};

} // namespace gem5::vector_engine

#endif // __CPU_VECTOR_ENGINE_VPU_REGISTER_FILE_VRF_PORT_HH__
