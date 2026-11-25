// SPDX-License-Identifier: BSD-3-Clause

#include "cpu/vector_engine/vpu/register_file/lane_register_file.hh"

#include <algorithm>
#include <limits>
#include <string>
#include <utility>

#include "base/logging.hh"
#include "base/trace.hh"
#include "debug/VrfArbitration.hh"

namespace gem5::vector_engine
{

LaneRegisterFile::LaneRegisterFile(ClockedObject &owner,
                                   const AddressMapper &mapper,
                                   const BankParameters &parameters,
                                   const VrfArbitrationParameters &arbitration,
                                   LaneId lane_id, ResponsePort lane_responses,
                                   ResponsePort vlsu_responses,
                                   ResponsePort slide_responses,
                                   ResponsePort mask_responses,
                                   ResponsePort collective_responses)
    : stats(&owner, "lrf" + std::to_string(lane_id), "VRF accesses"),
      reads(&stats, "reads", statistics::units::Count::get(),
            "Granted operand and VLSU reads"),
      writes(&stats, "writes", statistics::units::Count::get(),
             "Granted lane and VLSU writes"),
      readBytes(&stats, "readBytes", statistics::units::Byte::get(),
                "Enabled bytes in granted reads"),
      writeBytes(&stats, "writeBytes", statistics::units::Byte::get(),
                 "Enabled bytes in granted writes"),
      grantWaitTicks(&stats, "grantWaitTicks", statistics::units::Tick::get(),
                     "Sum of publication-to-grant ticks; excludes responses"),
      waitCycles(&stats, "waitCycles", statistics::units::Cycle::get(),
                 "Ungranted eligible request-cycles per bank"),
      capacityWaitCycles(&stats, "capacityWaitCycles",
                         statistics::units::Cycle::get(),
                         "Request-cycles without bank entry; may overlap"),
      portWaitCycles(&stats, "portWaitCycles", statistics::units::Cycle::get(),
                     "Request-cycles without ready compatible port; overlap"),
      conflictWaitCycles(&stats, "conflictWaitCycles",
                         statistics::units::Cycle::get(),
                         "Request-cycles with row/order conflict; overlap"),
      groupGrants(&stats, "groupGrants", statistics::units::Count::get(),
                  "Granted accesses per requester group"),
      groupGrantWaitCycles(&stats, "groupGrantWaitCycles",
                           statistics::units::Cycle::get(),
                           "Sum of eligible-to-grant VPU cycles per group"),
      groupMaxGrantWaitCycles(&stats, "groupMaxGrantWaitCycles",
                              statistics::units::Cycle::get(),
                              "Longest eligible-to-grant wait per group"),
      promotedGrants(&stats, "promotedGrants", statistics::units::Count::get(),
                     "Low-priority grants obtained after the wait limit"),
      arbitrationLossIntraCycles(
          &stats, "arbitrationLossIntraCycles",
          statistics::units::Cycle::get(),
          "Serviceable request-cycles lost only to the same command"),
      arbitrationLossInterCycles(
          &stats, "arbitrationLossInterCycles",
          statistics::units::Cycle::get(),
          "Serviceable request-cycles lost to another command"),
      arbitrationLossPairs(
          &stats, "arbitrationLossPairs", statistics::units::Count::get(),
          "Inter-command losses per winner group x loser group"),
      owner(owner),
      mapper(mapper),
      parameters(parameters),
      laneId(lane_id),
      laneResponses(std::move(lane_responses)),
      vlsuResponses(std::move(vlsu_responses)),
      slideResponses(std::move(slide_responses)),
      maskResponses(std::move(mask_responses)),
      collectiveResponses(std::move(collective_responses)),
      policy(arbitration),
      arbitrationEvent([this] { arbitrate(); },
                       owner.name() + ".lrf" + std::to_string(lane_id) +
                           ".arbitrate",
                       false, VrfArbitrationPriority)
{
    fatal_if(!parameters.currentProfile(), "Invalid timed VRF bank profile");
    const auto &geometry = mapper.geometry();
    fatal_if(laneId >= geometry.numLanes, "LRF identity outside VRF geometry");
    fatal_if(!laneResponses.sendRead || !laneResponses.sendWriteAck ||
                 !vlsuResponses.sendRead || !vlsuResponses.sendWriteAck ||
                 !slideResponses.sendRead || !slideResponses.sendWriteAck ||
                 !maskResponses.sendRead || !maskResponses.sendWriteAck ||
                 !collectiveResponses.sendRead ||
                 !collectiveResponses.sendWriteAck,
             "LRF requires read and write acknowledgement endpoints");
    fatal_if(geometry.banksPerLane > std::numeric_limits<int>::max(),
             "LRF bank statistics exceed representable size");
    pending.resize(geometry.banksPerLane);
    for (BankId bank = 0; bank < geometry.banksPerLane; ++bank) {
        fatal_if(parameters.accessEntries > pending[bank].max_size(),
                 "LRF return entries exceed host container capacity");
        banks.push_back(std::make_unique<VectorRegBank>(
            owner, mapper, parameters, laneId, bank,
            [this, bank](const BankReadResponse &reply) {
                recvBankReadResponse(bank, reply);
            },
            [this, bank](const BankWriteAck &ack) {
                recvBankWriteAck(bank, ack);
            },
            stats));
        pending[bank].resize(parameters.accessEntries);
        policy.addBank(banks[bank]->portCount());
    }
    waitCycles.init(geometry.banksPerLane);
    capacityWaitCycles.init(geometry.banksPerLane);
    portWaitCycles.init(geometry.banksPerLane);
    conflictWaitCycles.init(geometry.banksPerLane);
    // Estadísticas por grupo de peticionario, con el nombre de cada grupo.
    for (auto *group_stat :
         {&groupGrants, &groupGrantWaitCycles, &groupMaxGrantWaitCycles,
          &promotedGrants, &arbitrationLossIntraCycles,
          &arbitrationLossInterCycles}) {
        group_stat->init(NumVrfRequesterGroups);
    }
    arbitrationLossPairs.init(NumVrfRequesterGroups, NumVrfRequesterGroups);
    for (std::size_t g = 0; g < NumVrfRequesterGroups; ++g) {
        const auto *name =
            vrfRequesterGroupName(static_cast<VrfRequesterGroup>(g));
        for (auto *group_stat :
             {&groupGrants, &groupGrantWaitCycles, &groupMaxGrantWaitCycles,
              &promotedGrants, &arbitrationLossIntraCycles,
              &arbitrationLossInterCycles}) {
            group_stat->subname(g, name);
        }
        // Filas: grupo ganador; columnas: grupo que pierde el banco.
        arbitrationLossPairs.subname(g, name);
        arbitrationLossPairs.ysubname(g, name);
    }
}

LaneRegisterFile::~LaneRegisterFile()
{
    panic_if(!isIdle(), "Destroying LRF before its work has drained");
}

void
LaneRegisterFile::bindRequestPort(VrfRequestPort port)
{
    fatal_if(started || !port.peek || !port.granted,
             "LRF ports must be bound before execution with valid callbacks");
    fatal_if(!port.group, "LRF port '%s' has no requester group", port.name);
    inputs.push_back(std::move(port));
}

void
LaneRegisterFile::attachAvailability(WordAvailability &slice)
{
    fatal_if(started || availability,
             "LRF availability must be attached once, before execution");
    availability = &slice;
}

bool
LaneRegisterFile::hasOffers() const
{
    return std::any_of(inputs.begin(), inputs.end(), [](const auto &port) {
        return port.peek().has_value();
    });
}

bool
LaneRegisterFile::isIdle() const
{
    return !arbitrationEvent.scheduled() && !hasOffers() &&
           std::all_of(banks.begin(), banks.end(),
                       [](const auto &bank) { return bank->isIdle(); }) &&
           std::all_of(pending.begin(), pending.end(), [](const auto &b) {
               return std::none_of(b.begin(), b.end(), [](const auto &entry) {
                   return entry.has_value();
               });
           });
}

void
LaneRegisterFile::wakeup()
{
    started = true;
    if (!arbitrationEvent.scheduled()) {
        owner.schedule(arbitrationEvent, vpuClockEdge(owner, Cycles(1)));
    }
}

MappedVrfFragment
LaneRegisterFile::validateAccess(const VrfAccess &access) const
{
    panic_if(!access.key.valid() ||
                 (access.key.requester.kind == VrfRequesterKind::Lane &&
                  *access.key.requester.laneId != laneId),
             "Invalid requester or identity in an LRF access");
    panic_if(!access.range.valid() ||
                 access.range.size > mapper.geometry().laneWordBytes,
             "LRF access must fit in one word");
    auto mapping = mapper.map(access.reg, access.range, access.byteEnable);
    panic_if(mapping.size() != 1 || mapping.front().laneId != laneId ||
                 mapping.front().originalRange != access.range,
             "LRF access does not belong to one local VRF word");
    for (const auto &bank : pending) {
        for (const auto &entry : bank) {
            panic_if(entry && entry->access.key == access.key,
                     "Duplicate granted LRF access");
        }
    }
    return std::move(mapping.front());
}

bool
LaneRegisterFile::conflicts(const Candidate &a, const Candidate &b)
{
    if (a.mapping.bankId != b.mapping.bankId ||
        a.mapping.row != b.mapping.row || (!a.write && !b.write)) {
        return false;
    }
    if (a.write != b.write) {
        return true;
    }
    for (std::size_t i = 0; i < a.mapping.wordByteEnable.size(); ++i) {
        if (a.mapping.wordByteEnable[i] && b.mapping.wordByteEnable[i]) {
            return true;
        }
    }
    return false;
}

bool
LaneRegisterFile::blockedByOlder(
    std::size_t input,
    const std::vector<std::optional<Candidate>> &candidates) const
{
    const auto &current = *candidates[input];
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        if (!candidates[i] || candidates[i]->granted || i == input) {
            continue;
        }
        const auto &older = *candidates[i];
        const bool precedes =
            older.offer.eligibleAt < current.offer.eligibleAt ||
            (older.offer.eligibleAt == current.offer.eligibleAt && i < input);
        if (precedes && conflicts(older, current)) {
            return true;
        }
    }
    return false;
}

void
LaneRegisterFile::arbitrate()
{
    // Snapshot all eligible inputs before granting any. Producers expose
    // stable descriptors and stamp new offers for the following edge.
    std::vector<std::optional<Candidate>> candidates(inputs.size());
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        auto offer = inputs[i].peek();
        if (!offer) {
            continue;
        }
        panic_if(!offer->request, "Null request in a persistent VRF offer");
        panic_if(offer->publishedAt >= offer->eligibleAt,
                 "VRF offer must become eligible after publication");
        if (offer->eligibleAt > curTick()) {
            continue;
        }
        const auto &access = vrfAccess(*offer->request);
        auto mapping = validateAccess(access);
        for (std::size_t j = 0; j < i; ++j) {
            panic_if(candidates[j] &&
                         vrfAccess(*candidates[j]->offer.request).key ==
                             access.key,
                     "Duplicate offered LRF access");
        }
        if (const auto *write = std::get_if<VrfWriteRequest>(offer->request)) {
            panic_if(write->data.size() != access.range.size,
                     "LRF write data does not match its byte range");
        }
        // eligibleAt es un flanco VPU fijo desde que se preparó la oferta:
        // la diferencia mide cuántos ciclos lleva compitiendo sin concesión.
        const Cycles waited((curTick() - offer->eligibleAt) /
                            owner.clockPeriod());
        const auto group = *inputs[i].group;
        candidates[i] = Candidate{*offer,
                                  std::move(mapping),
                                  isVrfWrite(*offer->request),
                                  false,
                                  access.key,
                                  static_cast<uint16_t>(access.reg.firstReg),
                                  group,
                                  policy.standing(group, waited),
                                  waited,
                                  false};
    }
    // Antes de conceder: qué candidatos podría atender su banco este ciclo.
    // Sólo sirve para atribuir pérdidas; no cambia la decisión.
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        if (candidates[i]) {
            candidates[i]->serviceable = canBeServed(i, candidates);
        }
    }
    // Cada puerto físico concede como mucho una petición por ciclo. Los
    // niveles se prueban en orden y, dentro de cada uno, desde su turno;
    // con round-robin hay un solo nivel y el recorrido es el del hito 2.
    for (BankId bank = 0; bank < banks.size(); ++bank) {
        auto &resource = *banks[bank];
        for (std::size_t port = 0; port < resource.portCount(); ++port) {
            bool port_granted = false;
            for (std::size_t level = 0;
                 level < policy.levels() && !port_granted; ++level) {
                const auto start =
                    policy.start(bank, port, level, candidates.size());
                for (std::size_t n = 0; n < candidates.size(); ++n) {
                    const auto i = (start + n) % candidates.size();
                    if (!candidates[i] || candidates[i]->granted ||
                        candidates[i]->standing.level != level) {
                        continue;
                    }
                    auto &candidate = *candidates[i];
                    if (candidate.mapping.bankId != bank ||
                        !resource.hasCapacity() ||
                        !resource.portReady(port, candidate.write) ||
                        resource.conflicts(candidate.mapping.row,
                                           candidate.mapping.wordByteEnable,
                                           candidate.write) ||
                        blockedByOlder(i, candidates)) {
                        continue;
                    }
                    grant(i, port, candidate);
                    policy.granted(bank, port, level, i, candidates.size());
                    port_granted = true;
                    break;
                }
            }
        }
    }
    if (debug::VrfArbitration) {
        traceCandidates(candidates);
    }
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        if (!candidates[i] || candidates[i]->granted) {
            continue;
        }
        const auto &candidate = *candidates[i];
        const auto bank = candidate.mapping.bankId;
        const auto &resource = *banks[bank];
        ++waitCycles[bank];
        ++stats.retries;
        if (!resource.hasCapacity()) {
            ++capacityWaitCycles[bank];
        }
        bool ready_port = false;
        for (std::size_t port = 0; port < resource.portCount(); ++port) {
            ready_port |= resource.portReady(port, candidate.write);
        }
        if (!ready_port) {
            ++portWaitCycles[bank];
        }
        if (resource.conflicts(candidate.mapping.row,
                               candidate.mapping.wordByteEnable,
                               candidate.write) ||
            blockedByOlder(i, candidates)) {
            ++conflictWaitCycles[bank];
        }
    }
    recordArbitrationLosses(candidates);
    if (hasOffers()) {
        wakeup();
    }
}

bool
LaneRegisterFile::canBeServed(
    std::size_t input,
    const std::vector<std::optional<Candidate>> &candidates) const
{
    // Se evalúa antes de conceder nada, con el estado del banco al empezar
    // el ciclo: entrada libre, algún puerto compatible listo, sin conflicto
    // con accesos en curso ni con un candidato anterior de la misma palabra.
    const auto &candidate = *candidates[input];
    const auto &resource = *banks[candidate.mapping.bankId];
    if (!resource.hasCapacity() ||
        resource.conflicts(candidate.mapping.row,
                           candidate.mapping.wordByteEnable,
                           candidate.write) ||
        blockedByOlder(input, candidates)) {
        return false;
    }
    for (std::size_t port = 0; port < resource.portCount(); ++port) {
        if (resource.portReady(port, candidate.write)) {
            return true;
        }
    }
    return false;
}

void
LaneRegisterFile::recordArbitrationLosses(
    const std::vector<std::optional<Candidate>> &candidates)
{
    // Un candidato atendible que no recibe concesión ha perdido su banco
    // frente a los concedidos en ese banco este ciclo. La pérdida es
    // interna a la instrucción si todos los ganadores son de su mismo
    // comando, y entre instrucciones si alguno es de otro; en ese caso se
    // cuenta una pareja (ganador, perdedor) por cada ganador de otro
    // comando. Con un puerto por banco hay como mucho un ganador.
    for (const auto &loser : candidates) {
        if (!loser || loser->granted || !loser->serviceable) {
            continue;
        }
        const auto loser_group = static_cast<std::size_t>(loser->group);
        bool any_winner = false;
        bool other_command = false;
        for (const auto &winner : candidates) {
            if (!winner || !winner->granted ||
                winner->mapping.bankId != loser->mapping.bankId) {
                continue;
            }
            any_winner = true;
            if (winner->key.task.command != loser->key.task.command) {
                other_command = true;
                const auto winner_group =
                    static_cast<std::size_t>(winner->group);
                arbitrationLossPairs[winner_group][loser_group] += 1;
            }
        }
        if (!any_winner) {
            continue;
        }
        if (other_command) {
            ++arbitrationLossInterCycles[loser_group];
        } else {
            ++arbitrationLossIntraCycles[loser_group];
        }
    }
}

void
LaneRegisterFile::traceCandidates(
    const std::vector<std::optional<Candidate>> &candidates) const
{
    // Una línea por candidato elegible: entrada, banco, fila, sentido,
    // peticionario, puerto, comando, si se concedió y, al final (fase
    // 3.3-C), grupo, nivel efectivo (H/L; '-' con round-robin) y si compite
    // ascendido por espera. Las entradas siguen el orden de bindRequestPort
    // (flujos de lectura y escrituras de la lane, VLSU, slide).
    const bool priority = policy.policy() == VrfArbitrationPolicy::Priority;
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        if (!candidates[i]) {
            continue;
        }
        const auto &c = *candidates[i];
        const char *kind = "slide";
        if (c.key.requester.kind == VrfRequesterKind::Lane) {
            kind = "lane";
        } else if (c.key.requester.kind == VrfRequesterKind::Vlsu) {
            kind = "vlsu";
        } else if (c.key.requester.kind == VrfRequesterKind::Mask) {
            kind = "mask";
        } else if (c.key.requester.kind == VrfRequesterKind::Collective) {
            kind = "collective";
        }
        const std::string &port_name =
            inputs[i].name.empty() ? std::string("-") : inputs[i].name;
        char level = '-';
        if (priority) {
            level = c.standing.level == 0 ? 'H' : 'L';
        }
        DPRINTF(
            VrfArbitration,
            "lane=%d cycle=%llu in=%d bank=%d row=%llu %s req=%s "
            "port=%s cmd=%llu reg=%d granted=%d group=%s level=%c "
            "aged=%d\n",
            (int)laneId, (unsigned long long)(curTick() / owner.clockPeriod()),
            (int)i, (int)c.mapping.bankId, (unsigned long long)c.mapping.row,
            c.write ? "W" : "R", kind, port_name,
            (unsigned long long)c.key.task.command.commandId, (int)c.firstReg,
            (int)c.granted, vrfRequesterGroupName(c.group), level,
            (int)c.standing.promoted);
    }
}

void
LaneRegisterFile::grant(std::size_t input, std::size_t port,
                        Candidate &candidate)
{
    // Copy before granted() lets the producer change its presentation state.
    const auto request = *candidate.offer.request;
    const auto &access = vrfAccess(request);
    const auto bank = candidate.mapping.bankId;
    auto free = std::find_if(pending[bank].begin(), pending[bank].end(),
                             [](const auto &entry) { return !entry; });
    panic_if(free == pending[bank].end(), "Missing reserved LRF return entry");
    ByteBuffer read_data;
    if (!candidate.write) {
        read_data.resize(access.range.size, 0);
    }
    *free =
        PendingAccess{access, candidate.mapping,
                      candidate.write ? AccessKind::Write : AccessKind::Read,
                      std::move(read_data)};
    const auto bytes =
        std::count(access.byteEnable.begin(), access.byteEnable.end(), 1);
    stats.accept(0, bytes);
    grantWaitTicks += curTick() - candidate.offer.publishedAt;
    // Espera desde que la oferta es elegible, por grupo, para comprobar la
    // cota de la política y qué peticionarios pagan los conflictos.
    const auto group = static_cast<std::size_t>(candidate.group);
    const auto waited = static_cast<Counter>(candidate.waited);
    ++groupGrants[group];
    groupGrantWaitCycles[group] += waited;
    if (waited > groupMaxGrantWaitCycles[group].value()) {
        groupMaxGrantWaitCycles[group] = waited;
    }
    if (candidate.standing.promoted) {
        ++promotedGrants[group];
    }
    candidate.granted = true;
    inputs[input].granted(access.key);
    if (candidate.write) {
        const auto &write = std::get<VrfWriteRequest>(request);
        ByteBuffer word(mapper.geometry().laneWordBytes, 0);
        std::copy(write.data.begin(), write.data.end(),
                  word.begin() + candidate.mapping.byteOffsetInWord);
        ++writes;
        writeBytes += bytes;
        banks[bank]->write(port,
                           BankWriteRequest{access.key, candidate.mapping.row,
                                            candidate.mapping.wordByteEnable,
                                            std::move(word)});
    } else {
        ++reads;
        readBytes += bytes;
        banks[bank]->read(port,
                          BankReadRequest{access.key, candidate.mapping.row,
                                          candidate.mapping.wordByteEnable});
    }
}

std::optional<LaneRegisterFile::PendingAccess> &
LaneRegisterFile::findPending(BankId bank, const VrfAccessKey &key)
{
    panic_if(bank >= pending.size(), "Response from unknown VRF bank");
    auto match = std::find_if(
        pending[bank].begin(), pending[bank].end(),
        [&](const auto &entry) { return entry && entry->access.key == key; });
    panic_if(match == pending[bank].end(), "Unknown/duplicate LRF response");
    return *match;
}

const LaneRegisterFile::ResponsePort &
LaneRegisterFile::responsePort(const VrfRequester &requester) const
{
    panic_if(!requester.valid() || (requester.kind == VrfRequesterKind::Lane &&
                                    *requester.laneId != laneId),
             "Invalid requester in an LRF response");
    switch (requester.kind) {
        case VrfRequesterKind::Lane:
            return laneResponses;
        case VrfRequesterKind::Vlsu:
            return vlsuResponses;
        case VrfRequesterKind::Slide:
            return slideResponses;
        case VrfRequesterKind::Mask:
            return maskResponses;
        case VrfRequesterKind::Collective:
            return collectiveResponses;
        default:
            panic("Invalid requester kind in an LRF response");
    }
}

void
LaneRegisterFile::recvBankReadResponse(BankId bank,
                                       const BankReadResponse &response)
{
    auto &slot = findPending(bank, response.key);
    panic_if(slot->kind != AccessKind::Read || slot->mapping.bankId != bank ||
                 response.wordData.size() != mapper.geometry().laneWordBytes,
             "VRF read response has wrong direction or size");
    ReadResponse reply{response.key, std::move(slot->readData)};
    std::copy_n(response.wordData.begin() + slot->mapping.byteOffsetInWord,
                reply.data.size(), reply.data.begin());
    // Publicar antes de responder: el solicitante y quien espere esta
    // palabra ven el mismo estado desde este momento.
    if (availability) {
        availability->publishRead(reply.key, slot->mapping);
    }
    stats.complete();
    slot.reset();
    responsePort(reply.key.requester).sendRead(reply);
}

void
LaneRegisterFile::recvBankWriteAck(BankId bank, const BankWriteAck &ack)
{
    auto &slot = findPending(bank, ack.key);
    panic_if(slot->kind != AccessKind::Write || slot->mapping.bankId != bank,
             "VRF write acknowledgement has wrong direction or bank");
    const WriteAck reply{ack.key};
    // La escritura ya está aplicada: sus bytes quedan disponibles para los
    // lectores posteriores antes de que el escritor reciba el WriteAck.
    if (availability) {
        availability->publishWrite(reply.key, slot->mapping);
    }
    stats.complete();
    slot.reset();
    responsePort(reply.key.requester).sendWriteAck(reply);
}

} // namespace gem5::vector_engine
