// Copyright (c) 2026 Félix Garcia Narocki (UCM)
// SPDX-License-Identifier: BSD-3-Clause

#include "cpu/vector_engine/frontend/vector_scoreboard.hh"

#include <variant>

#include "base/logging.hh"
#include "cpu/vector_engine/common/operation_traits.hh"

namespace gem5::vector_engine
{

RegisterFootprint
VectorScoreboard::footprint(const VectorCommand &command)
{
    RegisterFootprint result;

    for (const auto &operand : describeOperands(command)) {
        const auto *reg = std::get_if<VectorRegRef>(&operand.value);
        if (!reg) {
            continue;
        }
        panic_if(!reg->valid(), "Scoreboard received an invalid group");

        // regCount es el contenedor: en LMUL fraccional vale uno y reserva
        // el registro completo, aunque la operación use sólo una parte.
        RegisterFootprint::Mask group;
        for (uint8_t i = 0; i < reg->regCount; ++i) {
            group.set(reg->firstReg + i);
        }

        if (operand.access == OperandAccess::Read ||
            operand.access == OperandAccess::ReadWrite) {
            result.reads |= group;
        }
        if (operand.access == OperandAccess::Write ||
            operand.access == OperandAccess::ReadWrite) {
            result.writes |= group;
        }
    }

    return result;
}

HazardSet
VectorScoreboard::hazards(const RegisterFootprint &footprint,
                          bool relax_raw, bool relax_war, bool relax_waw) const
{
    HazardSet result;

    for (const auto &[command, reservation] : reservations) {
        const auto &active = reservation.footprint;
        // Un RAW frente a un productor encadenable no bloquea el inicio
        // si el consumidor también lo es: la espera pasa a cada palabra.
        if ((footprint.reads & active.writes).any()) {
            if (relax_raw && reservation.chainable) {
                result.chainedRaw = true;
            } else {
                result.raw = true;
            }
        }
        // Lo mismo para un WAR frente a un lector encadenable: el escritor
        // espera, palabra a palabra, a que el lector la haya leído.
        if ((footprint.writes & active.reads).any()) {
            if (relax_war && reservation.chainable) {
                result.rangeWar = true;
            } else {
                result.war = true;
            }
        }
        // WAW no elimina la reserva: el escritor joven espera el WriteAck
        // de cada palabra anterior antes de ofrecer su propio writeback.
        if ((footprint.writes & active.writes).any()) {
            if (relax_waw && reservation.chainable) {
                result.rangeWaw = true;
            } else {
                result.waw = true;
            }
        }
    }

    return result;
}

void
VectorScoreboard::reserve(CommandKey command,
                          const RegisterFootprint &footprint, bool chainable)
{
    panic_if(!command.valid(), "Scoreboard reservation without identity");

    const auto inserted =
        reservations.emplace(command, Reservation{footprint, chainable});
    panic_if(!inserted.second, "Duplicate scoreboard reservation");
}

void
VectorScoreboard::release(CommandKey command)
{
    const auto erased = reservations.erase(command);
    panic_if(erased != 1, "Releasing an unknown scoreboard reservation");
}

} // namespace gem5::vector_engine
