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

#include "cpu/vector_engine/vpu/mask/mask_unit.hh"

#include <algorithm>
#include <limits>
#include <utility>

#include "base/logging.hh"
#include "cpu/vector_engine/common/vector_support.hh"

namespace gem5::vector_engine
{

MaskUnit::MaskUnit(ClockedObject &owner, const AddressMapper &mapper,
                   const MaskParameters &parameters,
                   VectorInterconnect &network,
                   AvailabilityDirectory &availability,
                   ByteOrder target_byte_order, LocalReceiver local_receiver,
                   UnitReceiver unit_receiver, VrfWakeup wake_vrf,
                   CompletionSender send_completion)
    : stats(&owner, "mask", "mask tasks"),
      v0Reads(&stats, "v0Reads", statistics::units::Count::get(),
              "v0 word reads granted by the VRF"),
      predicatesLocal(&stats, "predicatesLocal",
                      statistics::units::Count::get(),
                      "Predicates delivered within the lane that owns the "
                      "v0 word, without network"),
      predicatesRemote(&stats, "predicatesRemote",
                       statistics::units::Count::get(),
                       "Predicates accepted by the interconnect"),
      predicatesDirect(&stats, "predicatesDirect",
                       statistics::units::Count::get(),
                       "Predicates delivered to a global unit (slides, "
                       "VLSU) by the direct channel"),
      predicateBytes(&stats, "predicateBytes", statistics::units::Byte::get(),
                     "v0 bytes carried by predicates, local and remote"),
      predicateRetries(&stats, "predicateRetries",
                       statistics::units::Count::get(),
                       "Predicate attempts rejected by the network or the "
                       "destination predicate queue"),
      v0RangeWaitCycles(&stats, "v0RangeWaitCycles",
                        statistics::units::Cycle::get(),
                        "Evaluations whose next v0 read waits for an older "
                        "command to write v0 (range chaining)"),
      v0BufferWaitCycles(&stats, "v0BufferWaitCycles",
                         statistics::units::Cycle::get(),
                         "Evaluations whose next v0 read waits for a free "
                         "v0 buffer"),
      owner(owner),
      mapper(mapper),
      parameters(parameters),
      network(network),
      availability(availability),
      localReceiver(std::move(local_receiver)),
      unitReceiver(std::move(unit_receiver)),
      wakeVrf(std::move(wake_vrf)),
      sendCompletion(std::move(send_completion)),
      progressEvent([this] { evaluate(); }, owner.name() + ".mask", false,
                    VpuProgressPriority)
{
    fatal_if(!parameters.currentProfile(),
             "Mask unit requires positive VRF inputs, task entries and v0 "
             "buffers");
    fatal_if(!localReceiver || !unitReceiver || !wakeVrf || !sendCompletion,
             "Mask unit requires local delivery, VRF and completion "
             "endpoints");
    fatal_if(network.capabilities().endpoints != mapper.geometry().numLanes,
             "Mask unit requires one interconnect endpoint per lane");
    // El bit i de v0 es el bit i % 8 del byte i / 8 en el orden de RISC-V.
    fatal_if(target_byte_order != ByteOrder::little,
             "Mask unit interprets v0 bits in little-endian order");
    // Un predicado lleva un bit por elemento de una palabra destino: como
    // mucho laneWordBytes / 8 bytes de v0 (EEW de 8 bits), y al menos uno.
    const uint32_t max_predicate_bytes =
        std::max<uint32_t>(1, mapper.geometry().laneWordBytes / 8);
    fatal_if(network.capabilities().maxPacketBytes < max_predicate_bytes,
             "Interconnect packets cannot carry one predicate");
}

MaskUnit::~MaskUnit()
{
    panic_if(!isIdle(), "Destroying mask unit before its work drained");
}

VrfRequestPort
MaskUnit::vrfPort(LaneId lane_id, uint32_t input)
{
    panic_if(lane_id >= mapper.geometry().numLanes ||
                 input >= parameters.vrfInputsPerLane,
             "Invalid mask VRF port lane or input");
    return {[this, lane_id, input] { return peekOffer(lane_id, input); },
            [this](const VrfAccessKey &key) { recvVrfGrant(key); }};
}

void
MaskUnit::validateTask(const MaskTask &task) const
{
    const auto &unit = task.task;
    const auto &config = task.config;
    panic_if(!unit.valid() || unit.unit != VectorUnitClass::Mask ||
                 unit.key.taskId != MaskTaskId || !config.masked,
             "Invalid mask task identity or unit");
    panic_if(task.consumer != VectorUnitClass::Lanes &&
                 task.consumer != VectorUnitClass::Slide &&
                 task.consumer != VectorUnitClass::Vlsu,
             "Mask task without a supported consumer");
    panic_if(task.checkAvailability && !availability.enabled(),
             "Mask task needs word availability that does not exist");
    panic_if(unit.elements.firstElement != config.vstart ||
                 unit.elements.end() != config.vl,
             "Mask task must cover the whole active range");
    const auto element_bytes =
        VectorSupport::elementBytes(task.destinationEewBits);
    const uint64_t offset =
        uint64_t{unit.elements.firstElement} * element_bytes;
    const uint64_t size = uint64_t{unit.elements.elementCount} * element_bytes;
    panic_if(task.destinationRange.offset != offset ||
                 task.destinationRange.size != size ||
                 !task.destination.naturallyAligned(),
             "Mask task destination does not match its elements");
}

MaskUnit::TaskState
MaskUnit::buildPlan(const MaskTask &task) const
{
    TaskState state;
    state.task = task;
    state.offers.resize(mapper.geometry().numLanes);

    // Palabras de v0 con los bits [vstart, vl), en orden creciente.
    const auto mask_range = maskRange(task.config);
    const VectorRegRef v0{0, 1};
    for (auto &fragment :
         mapper.map(v0, mask_range, ByteEnable(mask_range.size, 1))) {
        MaskWord word;
        word.range = fragment.originalRange;
        word.mapping = std::move(fragment);
        state.words.push_back(std::move(word));
    }

    // Palabras destino y los bytes de v0 de sus elementos.
    const auto element_bytes =
        VectorSupport::elementBytes(task.destinationEewBits);
    const auto destinations =
        mapper.map(task.destination, task.destinationRange,
                   ByteEnable(task.destinationRange.size, 1));
    for (const auto &fragment : destinations) {
        const auto &range = fragment.originalRange;
        panic_if(range.offset % element_bytes || range.size % element_bytes,
                 "Destination word does not contain whole elements");
        const uint32_t first = range.offset / element_bytes;
        const uint32_t last = (range.end() / element_bytes) - 1;
        DestinationWord destination;
        destination.lane = fragment.laneId;
        destination.range = range;
        destination.maskBytes = ByteRange{first / 8, last / 8 - first / 8 + 1};
        // Palabra de v0 que contiene esos bytes: la última que empieza en
        // o antes del primero. Los bytes no pueden partirse entre dos.
        const auto found =
            std::upper_bound(state.words.begin(), state.words.end(),
                             destination.maskBytes.offset,
                             [](uint32_t value, const MaskWord &word) {
                                 return value < word.range.offset;
                             });
        panic_if(found == state.words.begin(),
                 "Destination mask bits before the mask range");
        const auto index =
            static_cast<std::size_t>(found - state.words.begin()) - 1;
        panic_if(destination.maskBytes.end() > state.words[index].range.end(),
                 "Destination mask bits span two v0 words");
        destination.maskWord = index;
        state.destinations.push_back(destination);
    }

    // Las palabras destino crecen con sus bits, así que las de cada palabra
    // de v0 son consecutivas. Toda palabra de v0 alimenta al menos una.
    std::size_t next = 0;
    for (std::size_t w = 0; w < state.words.size(); ++w) {
        auto &word = state.words[w];
        word.firstDestination = next;
        while (next < state.destinations.size() &&
               state.destinations[next].maskWord == w) {
            ++next;
        }
        word.endDestination = next;
        panic_if(word.firstDestination == word.endDestination,
                 "A v0 word controls no destination word");
    }
    panic_if(next != state.destinations.size(),
             "Destination words are not ordered by their mask bits");
    panic_if(state.words.size() >= InvalidVrfAccessId ||
                 state.destinations.size() >= InvalidTransferId,
             "Mask task identifiers are not representable");
    return state;
}

TransferResult
MaskUnit::acceptTask(const MaskTask &task)
{
    if (tasks.size() >= parameters.taskEntries) {
        ++stats.retries;
        return TransferResult::Retry;
    }
    validateTask(task);
    for (const auto &state : tasks) {
        panic_if(state.task.task.key == task.task.key, "Duplicate mask task");
    }
    tasks.push_back(buildPlan(task));
    stats.accept(task.task.elements.elementCount, maskRange(task.config).size);
    wakeup();
    return TransferResult::Accepted;
}

std::optional<VrfOffer>
MaskUnit::peekOffer(LaneId lane_id, uint32_t input) const
{
    if (tasks.empty()) {
        return std::nullopt;
    }
    const auto &offers = tasks.front().offers[lane_id];
    if (input >= offers.size()) {
        return std::nullopt;
    }
    // La entrada input muestra la input-ésima lectura ofrecida y aún no
    // concedida de esta lane; su petición no cambia hasta la concesión.
    const auto &word = tasks.front().words[offers[input]];
    panic_if(word.phase != ReadPhase::Offered || !word.request,
             "Mask offer has no stable request");
    return VrfOffer{&*word.request, word.eligibleAt, word.publishedAt};
}

void
MaskUnit::recvVrfGrant(const VrfAccessKey &key)
{
    panic_if(tasks.empty() || key.task != tasks.front().task.task.key ||
                 key.requester.kind != VrfRequesterKind::Mask ||
                 key.accessId >= tasks.front().words.size(),
             "Mask VRF grant with a foreign identity");
    auto &state = tasks.front();
    auto &word = state.words[key.accessId];
    panic_if(word.phase != ReadPhase::Offered || word.eligibleAt > curTick(),
             "Mask VRF grant in a wrong phase or before eligibility");
    // El LRF ya copió la petición; la oferta deja de ser visible.
    word.phase = ReadPhase::Granted;
    auto &offers = state.offers[word.mapping.laneId];
    const auto found = std::find(offers.begin(), offers.end(),
                                 static_cast<std::size_t>(key.accessId));
    panic_if(found == offers.end(), "Granted mask read was not offered");
    offers.erase(found);
    ++v0Reads;
}

void
MaskUnit::recvVrfReadResponse(const ReadResponse &response)
{
    panic_if(tasks.empty() ||
                 response.key.task != tasks.front().task.task.key ||
                 response.key.requester.kind != VrfRequesterKind::Mask ||
                 response.key.accessId >= tasks.front().words.size(),
             "Unexpected mask VRF read response");
    auto &word = tasks.front().words[response.key.accessId];
    panic_if(word.phase != ReadPhase::Granted ||
                 response.data.size() != word.range.size,
             "Mask VRF read response has wrong phase or size");
    word.phase = ReadPhase::Done;
    word.request.reset();
    word.data = response.data;
    wakeup();
}

void
MaskUnit::recvVrfWriteAck(const WriteAck &ack)
{
    panic("Mask unit received a VRF write acknowledgement");
}

bool
MaskUnit::publishReads(TaskState &state, std::vector<bool> &woken)
{
    // Leer en orden creciente mientras haya buffer. La siguiente palabra
    // retiene a las demás aunque otra lane esté libre: así los predicados
    // salen en orden y el buffer más antiguo siempre puede vaciarse.
    bool progress = false;
    const auto command = state.task.task.key.command;
    while (state.nextRead < state.words.size()) {
        if (state.buffersInUse == parameters.v0BufferWords) {
            ++v0BufferWaitCycles;
            break;
        }
        auto &word = state.words[state.nextRead];
        // RAW sobre v0 por palabra: un productor anterior aún escribe
        // estos bytes. Si el comando no está registrado (sin riesgos por
        // rangos, o una slide), el scoreboard ya esperó al productor.
        if (state.task.checkAvailability &&
            !availability.readable(command, word.mapping)) {
            ++v0RangeWaitCycles;
            break;
        }
        const VrfAccess access{
            VrfAccessKey{state.task.task.key,
                         VrfRequester{VrfRequesterKind::Mask, std::nullopt},
                         static_cast<VrfAccessId>(state.nextRead)},
            VectorRegRef{0, 1}, word.range, ByteEnable(word.range.size, 1)};
        word.request = VrfReadRequest{access};
        word.eligibleAt = vpuClockEdge(owner, Cycles(1));
        word.publishedAt = curTick();
        word.phase = ReadPhase::Offered;
        state.offers[word.mapping.laneId].push_back(state.nextRead);
        woken[word.mapping.laneId] = true;
        ++state.buffersInUse;
        ++state.nextRead;
        progress = true;
    }
    return progress;
}

TransferResult
MaskUnit::deliver(TaskState &state, std::size_t index)
{
    const auto &destination = state.destinations[index];
    const auto &word = state.words[destination.maskWord];
    InterconnectPacket packet;
    packet.key =
        TransferKey{state.task.task.key, static_cast<TransferId>(index)};
    packet.sourceLane = word.mapping.laneId;
    packet.destinationLane = destination.lane;
    packet.kind = TransferKind::Predicate;
    packet.sourceRange = destination.maskBytes;
    packet.destinationReg = state.task.destination;
    packet.destinationRange = destination.range;
    const auto first =
        word.data.begin() + (destination.maskBytes.offset - word.range.offset);
    packet.data.assign(first, first + destination.maskBytes.size);
    packet.byteEnable.assign(destination.maskBytes.size, 1);

    // Slide o VLSU: canal directo hacia la unidad global, sin red. Cada
    // receptor decide con su propio recurso si puede aceptar.
    if (state.task.consumer != VectorUnitClass::Lanes) {
        auto &receiver = unitReceiver(state.task.consumer);
        if (!receiver.reserveReception(
                packet.key, packet.kind,
                static_cast<uint32_t>(packet.data.size()))) {
            return TransferResult::Retry;
        }
        receiver.receive(packet);
        ++predicatesDirect;
        return TransferResult::Accepted;
    }
    if (packet.sourceLane != packet.destinationLane) {
        const auto result = network.send(packet);
        if (result == TransferResult::Accepted) {
            ++predicatesRemote;
        }
        return result;
    }
    // Misma lane: los bits no cruzan la red, pero ocupan igualmente una
    // entrada de la cola de predicados, que se reserva antes de entregar.
    auto &receiver = localReceiver(packet.destinationLane);
    if (!receiver.reserveReception(
            packet.key, packet.kind,
            static_cast<uint32_t>(packet.data.size()))) {
        return TransferResult::Retry;
    }
    receiver.receive(packet);
    ++predicatesLocal;
    return TransferResult::Accepted;
}

bool
MaskUnit::sendPredicates(TaskState &state)
{
    // En orden de palabra destino. Un rechazo detiene el envío hasta el
    // ciclo siguiente, para no adelantar predicados de una misma lane.
    bool progress = false;
    while (state.nextSendWord < state.words.size()) {
        auto &word = state.words[state.nextSendWord];
        if (word.phase != ReadPhase::Done) {
            break;
        }
        if (state.nextDestination < word.firstDestination) {
            state.nextDestination = word.firstDestination;
        }
        while (state.nextDestination < word.endDestination) {
            const auto bytes =
                state.destinations[state.nextDestination].maskBytes.size;
            if (deliver(state, state.nextDestination) ==
                TransferResult::Retry) {
                ++predicateRetries;
                return progress;
            }
            predicateBytes += bytes;
            ++state.nextDestination;
            progress = true;
        }
        // Todos sus predicados han salido: el buffer queda libre.
        word.phase = ReadPhase::Released;
        word.data.clear();
        word.data.shrink_to_fit();
        --state.buffersInUse;
        ++state.nextSendWord;
        progress = true;
    }
    return progress;
}

void
MaskUnit::wakeup()
{
    if (!tasks.empty() && !progressEvent.scheduled()) {
        owner.schedule(progressEvent, vpuClockEdge(owner, Cycles(1)));
    }
}

void
MaskUnit::evaluate()
{
    if (tasks.empty()) {
        return;
    }
    auto &state = tasks.front();
    std::vector<bool> woken(mapper.geometry().numLanes, false);
    // Un paso por evento: enviar lo leído libera buffers para leer más.
    bool progress = sendPredicates(state);
    progress = publishReads(state, woken) || progress;
    for (LaneId lane = 0; lane < woken.size(); ++lane) {
        if (woken[lane]) {
            wakeVrf(lane);
        }
    }
    if (state.nextSendWord == state.words.size()) {
        finish();
        return;
    }
    // Reevaluar tras progreso o si hay una espera que no avisa: un rechazo
    // de la red o de la cola destino, o una palabra de v0 aún no escrita.
    const bool waiting_send =
        state.nextSendWord < state.words.size() &&
        state.words[state.nextSendWord].phase == ReadPhase::Done;
    const bool waiting_read = state.nextRead < state.words.size() &&
                              state.buffersInUse < parameters.v0BufferWords;
    if (progress || waiting_send || waiting_read) {
        wakeup();
    }
}

void
MaskUnit::finish()
{
    auto &state = tasks.front();
    panic_if(state.buffersInUse != 0 ||
                 state.nextDestination != state.destinations.size() ||
                 std::any_of(state.offers.begin(), state.offers.end(),
                             [](const auto &queue) { return !queue.empty(); }),
             "Mask task finished with pending reads or predicates");
    const UnitCompletion completion{
        state.task.task.key, UnitCompletionStatus::Success, std::nullopt};
    // Liberar la entrada antes del callback permite admitir otra tarea; la
    // siguiente empieza a leer en la próxima evaluación.
    stats.complete();
    tasks.pop_front();
    wakeup();
    sendCompletion(completion);
}

} // namespace gem5::vector_engine
