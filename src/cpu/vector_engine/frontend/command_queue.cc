/* SPDX-License-Identifier: BSD-3-Clause */

#include "cpu/vector_engine/frontend/command_queue.hh"

#include <algorithm>

#include "base/logging.hh"
#include "cpu/vector_engine/common/vector_support.hh"

namespace gem5::vector_engine
{

CommandQueue::CommandQueue(statistics::Group &stats_parent,
                           std::size_t queue_depth, uint32_t vlen_bytes,
                           const std::vector<VectorLmul> &supported_lmuls,
                           CpuCompletionEndpoint &completion_endpoint,
                           uint16_t elen_bits)
    : stats(&stats_parent, "queue", "command reservations"),
      capacityStalls(&stats, "capacityStalls", statistics::units::Count::get(),
                     "Grant attempts stalled by full queue"),
      drainStalls(&stats, "drainStalls", statistics::units::Count::get(),
                  "Grant attempts stalled while draining"),
      dispatched(&stats, "dispatched", statistics::units::Count::get(),
                 "Reserved commands inserted into the FIFO"),
      queueDepth(queue_depth),
      vlenBytes(vlen_bytes),
      elenBits(elen_bits),
      supportedLmuls(supported_lmuls),
      completionEndpoint(completion_endpoint)
{
    // Errores estáticos de configuración: no son backpressure ni rechazos
    // de instrucciones. VectorEngine validará además la geometría global
    // y la coincidencia de VLEN con Minor cuando se integre el coprocesador.
    fatal_if(queueDepth == 0, "CommandQueue requires at least one entry");
    fatal_if(vlenBytes == 0, "CommandQueue requires a nonzero VLEN");
    fatal_if(elenBits != 32 && elenBits != 64,
             "CommandQueue requires ELEN of 32 or 64 bits");
    fatal_if(supportedLmuls.empty(),
             "CommandQueue requires at least one supported LMUL");

    for (auto it = supportedLmuls.begin(); it != supportedLmuls.end(); ++it) {
        fatal_if(!isValid(*it), "Invalid supported LMUL");
        fatal_if(std::find(supportedLmuls.begin(), it, *it) != it,
                 "Duplicate supported LMUL");
        const bool usable = std::any_of(
            VectorSupport::elementWidths.begin(),
            VectorSupport::elementWidths.end(), [&](uint16_t sew) {
                return VectorSupport::inTargetProfile(sew, *it, elenBits) &&
                       VectorSupport::maxElements(vlenBytes, *it, sew) != 0;
            });
        fatal_if(!usable, "Configured LMUL cannot hold a supported element");
    }
}

bool
CommandQueue::contains(CommandKey command) const
{
    // La clave completa incluye el contexto. Se recorre el estado vivo
    // para no mantener una segunda tabla que deba sincronizarse con él.
    for (const auto &entry : state.reservations) {
        if (entry.second.descriptor.command == command) {
            return true;
        }
    }

    for (const auto &queued : state.commands) {
        if (queued.command == command) {
            return true;
        }
    }

    return state.started.count(command) != 0;
}

GrantResult
CommandQueue::requestGrant(const VectorCommand &command)
{
    // Los rechazos permanentes preceden al examen de capacidad: una cola
    // llena no debe convertir un descriptor no soportado en un Stall.
    if (const auto reason = VectorSupport::checkCommand(
            command, vlenBytes, supportedLmuls, elenBits)) {
        ++stats.rejected;
        return GrantResult::rejected(*reason);
    }

    if (contains(command.command)) {
        ++stats.rejected;
        return GrantResult::rejected(RejectionReason::DuplicateCommand);
    }

    panic_if(occupancy() > queueDepth,
             "CommandQueue capacity invariant violated");

    // Stall no crea estado ni consume un ID. El emisor conserva el mismo
    // descriptor para reintentarlo cuando pueda iniciar un offload.
    if (state.draining || full()) {
        ++stats.retries;
        if (state.draining) {
            ++drainStalls;
        } else {
            ++capacityStalls;
        }
        return GrantResult::stall();
    }

    // El último valor queda reservado como inválido. No se permite que
    // el contador desborde y vuelva a hacer válido un token antiguo.
    panic_if(state.nextReservationId == GrantToken::InvalidReservationId,
             "CommandQueue reservation IDs exhausted");

    const GrantToken token{state.nextReservationId, command.command};

    const auto result = state.reservations.emplace(
        token.reservationId, detail::CommandReservation{token, command});

    panic_if(!result.second, "Duplicate reservation ID");

    ++state.nextReservationId;
    uint64_t count = 0;
    if (command.config.vl > command.config.vstart) {
        count = command.config.vl - command.config.vstart;
    }
    stats.accept(count, uint64_t{count} * VectorSupport::elementBytes(
                                              command.config.sewBits));

    // Sólo se reserva capacidad: aún no hay entrada FIFO ni accepted.
    return GrantResult::granted(token);
}

void
CommandQueue::dispatch(const GrantToken &token, const VectorCommand &command)
{
    panic_if(!token.valid(), "Invalid grant token");

    const auto reservation = state.reservations.find(token.reservationId);

    panic_if(reservation == state.reservations.end(),
             "Unknown or already consumed grant token");

    panic_if(reservation->second.token != token,
             "Grant token does not match its reservation");

    panic_if(reservation->second.descriptor != command,
             "Dispatched command differs from reserved command");

    const CommandKey accepted_key = reservation->second.descriptor.command;

    // La plaza ya está reservada: no se consulta full() ni draining.
    // Primero se copia el descriptor y después se consume la reserva.
    // No hay callbacks entre ambas operaciones; la ocupación observable
    // se conserva y nunca se pierde una reserva antes de guardar el comando.
    state.commands.push_back(reservation->second.descriptor);
    state.reservations.erase(reservation);

    // El receptor puede ejecutar código síncrono. Todo el estado debe
    // estar preparado antes del callback y no se modifica después de él.
    ++dispatched;
    completionEndpoint.accepted(accepted_key);
}

std::optional<VectorCommand>
CommandQueue::front() const
{
    if (empty()) {
        return std::nullopt;
    }

    return state.commands.front();
}

std::vector<CommandKey>
CommandQueue::pendingKeys() const
{
    std::vector<CommandKey> keys;
    keys.reserve(state.commands.size());
    for (const auto &command : state.commands) {
        keys.push_back(command.command);
    }
    return keys;
}

void
CommandQueue::markStarted(CommandKey command)
{
    panic_if(empty(), "Cannot start a command from an empty CommandQueue");

    panic_if(state.commands.front().command != command,
             "Only the CommandQueue head can start");

    // Pasar de pendiente a iniciado no cambia la ocupación: el comando
    // sigue contando hasta release(). Así la capacidad cubre también el
    // trabajo que ya ejecuta en las unidades.
    const auto inserted = state.started.insert(command);
    panic_if(!inserted.second, "Command started twice");
    state.commands.pop_front();
}

void
CommandQueue::release(CommandKey command)
{
    const auto found = state.started.find(command);

    panic_if(found == state.started.end(),
             "Completion does not match a started command");

    // Sólo el cierre del comando libera su crédito. Retirarlo al iniciar
    // ejecución permitiría admitir más trabajo del que cuenta la capacidad.
    // La notificación completed corresponde al sequencer y a la interfaz.
    stats.complete();
    state.started.erase(found);
}

void
CommandQueue::endDrain()
{
    panic_if(!isIdle(), "Cannot finish CommandQueue drain with pending work");

    state.draining = false;
}

} // namespace gem5::vector_engine
