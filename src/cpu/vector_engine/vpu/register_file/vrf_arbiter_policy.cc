// Copyright (c) 2026 Félix Garcia Narocki (UCM)
// SPDX-License-Identifier: BSD-3-Clause

#include "cpu/vector_engine/vpu/register_file/vrf_arbiter_policy.hh"

#include "base/logging.hh"

namespace gem5::vector_engine
{

namespace
{

constexpr std::size_t HighLevel = 0;
constexpr std::size_t LowLevel = 1;

} // namespace

VrfArbiterPolicy::VrfArbiterPolicy(const VrfArbitrationParameters &parameters)
    : parameters(parameters)
{
    fatal_if(parameters.policy != VrfArbitrationPolicy::RoundRobin &&
                 parameters.policy != VrfArbitrationPolicy::Priority,
             "Unknown VRF arbitration policy");
}

void
VrfArbiterPolicy::addBank(std::size_t port_count)
{
    fatal_if(!port_count, "A VRF bank needs at least one port to arbitrate");
    next.emplace_back(port_count, std::vector<std::size_t>(levels(), 0));
}

std::size_t
VrfArbiterPolicy::levels() const
{
    if (parameters.policy == VrfArbitrationPolicy::Priority) {
        return 2;
    }
    return 1;
}

std::size_t
VrfArbiterPolicy::priorityLevel(VrfRequesterGroup group)
{
    // Reparto de Ara (operand_requester.sv): las colas de operandos de ALU
    // y MFPU y sus resultados van en el árbitro de alta prioridad; máscara,
    // store (StA), slide y carga, en el de baja. Aquí la VLSU reúne las
    // lecturas de store y las escrituras de carga. CollectiveUnit (3.6-C)
    // va en el nivel bajo: en Ara la fase entre lanes usa la SLDU.
    switch (group) {
        case VrfRequesterGroup::AluOperand:
        case VrfRequesterGroup::FpuOperand:
        case VrfRequesterGroup::LaneWriteback:
            return HighLevel;
        case VrfRequesterGroup::Vlsu:
        case VrfRequesterGroup::Slide:
        case VrfRequesterGroup::Mask:
        case VrfRequesterGroup::Collective:
            return LowLevel;
    }
    panic("Unknown VRF requester group");
}

VrfArbiterPolicy::Standing
VrfArbiterPolicy::standing(VrfRequesterGroup group, Cycles waited) const
{
    if (parameters.policy == VrfArbitrationPolicy::RoundRobin) {
        return {};
    }
    const auto level = priorityLevel(group);
    // El ascenso sólo cambia el nivel de este ciclo: la entrada no guarda
    // estado, la espera sale de eligibleAt, que el productor fija al
    // preparar la petición y no cambia hasta la concesión.
    const bool aged =
        parameters.maxWait != Cycles(0) && waited >= parameters.maxWait;
    if (level == LowLevel && aged) {
        return {HighLevel, true};
    }
    return {level, false};
}

std::size_t
VrfArbiterPolicy::start(BankId bank, std::size_t port, std::size_t level,
                        std::size_t inputs) const
{
    panic_if(bank >= next.size() || port >= next[bank].size() ||
                 level >= next[bank][port].size() || !inputs,
             "VRF arbitration turn outside the configured banks");
    return next[bank][port][level] % inputs;
}

void
VrfArbiterPolicy::granted(BankId bank, std::size_t port, std::size_t level,
                          std::size_t input, std::size_t inputs)
{
    panic_if(bank >= next.size() || port >= next[bank].size() ||
                 level >= next[bank][port].size() || input >= inputs,
             "VRF arbitration grant outside the configured banks");
    next[bank][port][level] = (input + 1) % inputs;
}

} // namespace gem5::vector_engine
