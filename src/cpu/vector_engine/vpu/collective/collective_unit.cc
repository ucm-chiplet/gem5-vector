// Copyright (c) 2026 Félix Garcia Narocki (UCM)
// SPDX-License-Identifier: BSD-3-Clause

#include "cpu/vector_engine/vpu/collective/collective_unit.hh"

#include <algorithm>
#include <limits>
#include <string>
#include <utility>

#include "base/logging.hh"
#include "cpu/vector_engine/common/element_codec.hh"
#include "cpu/vector_engine/common/vector_support.hh"

namespace gem5::vector_engine
{

namespace
{

// accessId de la escritura del resultado; las lecturas usan pares.
constexpr VrfAccessId ResultAccessId = 1;

/** Valor de bits bits como entero con signo de 64 bits. */
int64_t
signExtend(uint64_t value, uint16_t bits)
{
    if (bits >= 64) {
        return static_cast<int64_t>(value);
    }
    const uint64_t sign = uint64_t{1} << (bits - 1);
    const uint64_t masked = value & ElementCodec::mask(bits);
    return static_cast<int64_t>((masked ^ sign) - sign);
}

/*
 * Árbol binario de Ara sobre posiciones relativas a su raíz, que es la 0.
 * En el paso s envía la posición con rel múltiplo impar de 2^s; el bit
 * menos significativo de rel es, por tanto, su paso de envío.
 */

/** Padre de la posición rel > 0: rel sin su bit menos significativo. */
uint32_t
treeParent(uint32_t rel)
{
    const uint32_t step = rel & (~rel + 1);
    return rel - step;
}

/**
 * Hijos de rel en un árbol de size posiciones: recibe de rel + 2^s en
 * cada paso s anterior a aquel en que envía (la raíz, en todos), si esa
 * posición existe.
 */
uint32_t
treeChildren(uint32_t rel, uint32_t size)
{
    uint32_t count = 0;
    for (uint64_t step = 1; step < size; step <<= 1) {
        if (rel != 0 && step >= (rel & (~rel + 1))) {
            break;
        }
        if (rel + step < size) {
            ++count;
        }
    }
    return count;
}

/** Pasos del árbol de size posiciones: ceil(log2(size)). */
uint32_t
treeDepth(uint32_t size)
{
    uint32_t steps = 0;
    for (uint64_t span = 1; span < size; span <<= 1) {
        ++steps;
    }
    return steps;
}

} // anonymous namespace

CollectiveCombinePlan::CollectiveCombinePlan(const LanePlacement &placement,
                                             LaneId root)
    // clusterOf e indexInCluster detienen la simulación si root no existe.
    : placement(placement),
      rootLane(root),
      rootCluster(placement.clusterOf(root)),
      rootIndex(placement.indexInCluster(root))
{}

LaneId
CollectiveCombinePlan::clusterRoot(ClusterId cluster) const
{
    // Con grupos del mismo tamaño, la posición existe en todos; el módulo
    // sólo protege una asignación futura con tamaños distintos.
    const auto &members = placement.lanesOf(cluster);
    return members[rootIndex % members.size()];
}

uint32_t
CollectiveCombinePlan::localRelative(LaneId lane) const
{
    const auto size = static_cast<uint32_t>(
        placement.lanesOf(placement.clusterOf(lane)).size());
    const uint32_t root_index = rootIndex % size;
    return (placement.indexInCluster(lane) + size - root_index) % size;
}

uint32_t
CollectiveCombinePlan::clusterRelative(ClusterId cluster) const
{
    const uint32_t clusters = placement.numClusters();
    return (cluster + clusters - rootCluster) % clusters;
}

std::optional<LaneId>
CollectiveCombinePlan::parent(LaneId lane) const
{
    const ClusterId cluster = placement.clusterOf(lane);
    const auto &members = placement.lanesOf(cluster);
    const auto size = static_cast<uint32_t>(members.size());

    // Primer nivel: una lane que no es raíz de su grupo envía dentro de él.
    const uint32_t rel = localRelative(lane);
    if (rel != 0) {
        const uint32_t root_index = rootIndex % size;
        return members[(treeParent(rel) + root_index) % size];
    }

    // Segundo nivel: la raíz del grupo envía a la raíz del grupo padre,
    // salvo en el grupo de la raíz global, donde termina la combinación.
    const uint32_t cluster_rel = clusterRelative(cluster);
    if (cluster_rel == 0) {
        return std::nullopt;
    }
    const uint32_t clusters = placement.numClusters();
    const ClusterId parent_cluster =
        (treeParent(cluster_rel) + rootCluster) % clusters;
    return clusterRoot(parent_cluster);
}

uint32_t
CollectiveCombinePlan::children(LaneId lane) const
{
    const ClusterId cluster = placement.clusterOf(lane);
    const auto size = static_cast<uint32_t>(placement.lanesOf(cluster).size());
    const uint32_t rel = localRelative(lane);
    uint32_t count = treeChildren(rel, size);
    // La raíz de cada grupo recibe además las raíces de sus grupos hijos.
    if (rel == 0) {
        count +=
            treeChildren(clusterRelative(cluster), placement.numClusters());
    }
    return count;
}

uint32_t
CollectiveCombinePlan::depth() const
{
    uint32_t largest = 0;
    for (ClusterId cluster = 0; cluster < placement.numClusters(); ++cluster) {
        largest = std::max(
            largest, static_cast<uint32_t>(placement.lanesOf(cluster).size()));
    }
    return treeDepth(largest) + treeDepth(placement.numClusters());
}

bool
CollectiveUnit::LaneReceiver::reserveReception(TransferKey key,
                                               TransferKind kind,
                                               uint32_t bytes)
{
    return unit.reserveReception(lane, key, kind, bytes);
}

void
CollectiveUnit::LaneReceiver::receive(const InterconnectPacket &packet)
{
    unit.receiveContribution(lane, packet);
}

CollectiveUnit::CollectiveUnit(ClockedObject &owner,
                               const AddressMapper &mapper,
                               const LanePlacement &placement,
                               const CollectiveParameters &parameters,
                               VectorInterconnect &network,
                               AvailabilityDirectory &availability,
                               ByteOrder target_byte_order, VrfWakeup wake_vrf,
                               CompletionSender send_completion)
    : stats(&owner, "collective", "collective tasks"),
      sourceReads(&stats, "sourceReads", statistics::units::Count::get(),
                  "Source and seed words read from the VRF"),
      elementsCombined(&stats, "elementsCombined",
                       statistics::units::Count::get(),
                       "Elements combined into lane partials"),
      contributionsSent(&stats, "contributionsSent",
                        statistics::units::Count::get(),
                        "Lane partials accepted by the interconnect"),
      contributionsReceived(&stats, "contributionsReceived",
                            statistics::units::Count::get(),
                            "Lane partials received from child lanes"),
      contributionRetries(&stats, "contributionRetries",
                          statistics::units::Count::get(),
                          "Partial sends rejected by the interconnect"),
      combineBusyStalls(&stats, "combineBusyStalls",
                        statistics::units::Count::get(),
                        "Lane evaluations with ready input and a busy "
                        "combiner"),
      rangeReadStalls(&stats, "rangeReadStalls",
                      statistics::units::Count::get(),
                      "Evaluations that held a source read until older "
                      "writes of its VRF word completed (RAW)"),
      rangeWriteStalls(&stats, "rangeWriteStalls",
                       statistics::units::Count::get(),
                       "Evaluations that held the result write until older "
                       "accesses of its VRF word completed (WAR/WAW)"),
      vectorResults(&stats, "vectorResults", statistics::units::Count::get(),
                    "Tasks that wrote element 0 of a vector destination"),
      scalarResults(&stats, "scalarResults", statistics::units::Count::get(),
                    "Tasks that returned a scalar result"),
      owner(owner),
      mapper(mapper),
      placement(placement),
      parameters(parameters),
      network(network),
      availability(availability),
      targetByteOrder(target_byte_order),
      wakeVrf(std::move(wake_vrf)),
      sendCompletion(std::move(send_completion)),
      progressEvent([this] { evaluate(); }, owner.name() + ".collective",
                    false, VpuProgressPriority)
{
    fatal_if(!parameters.currentProfile(),
             "Collective unit requires positive VRF inputs, source buffers "
             "and combine latency");
    fatal_if(!wakeVrf || !sendCompletion,
             "Collective unit requires VRF and completion endpoints");
    const auto lanes = mapper.geometry().numLanes;
    fatal_if(network.capabilities().endpoints != lanes,
             "Collective unit requires one interconnect endpoint per lane");
    receivers.reserve(lanes);
    for (LaneId lane = 0; lane < lanes; ++lane) {
        receivers.push_back(std::make_unique<LaneReceiver>(*this, lane));
    }
}

CollectiveUnit::~CollectiveUnit()
{
    // Destruir la unidad no sustituye drain: no puede quedar una respuesta
    // del VRF ni una contribución en la red que la referencie.
    panic_if(!isIdle(), "Destroying collective unit before its work drained");
}

InterconnectReceiver &
CollectiveUnit::receiver(LaneId lane_id)
{
    panic_if(lane_id >= receivers.size(), "Invalid collective receiver lane");
    return *receivers[lane_id];
}

VrfRequestPort
CollectiveUnit::vrfPort(LaneId lane_id, uint32_t input)
{
    panic_if(lane_id >= mapper.geometry().numLanes ||
                 input >= parameters.vrfInputsPerLane,
             "Invalid collective VRF port lane or input");
    return {[this, lane_id, input] { return peekOffer(lane_id, input); },
            [this](const VrfAccessKey &key) { recvVrfGrant(key); }};
}

void
CollectiveUnit::validateTask(const CollectiveTask &task) const
{
    // El sequencer entregará una tarea ya admitida. Una incoherencia aquí es
    // un error interno del protocolo, no una excepción del programa RVV.
    const auto &unit = task.task;
    const auto &config = task.config;
    panic_if(!unit.valid() || unit.unit != VectorUnitClass::Collective,
             "Invalid collective task identity or unit");
    panic_if(!VectorSupport::supportsConfiguration(config),
             "Unsupported configuration in a collective task");
    // RVV 1.0, Vector Reduction Operations: vstart distinto de cero es
    // ilegal, así que la tarea cubre [0, vl). vl == 0 no crea tarea.
    panic_if(config.vstart != 0 || unit.elements.firstElement != 0 ||
                 unit.elements.end() != config.vl,
             "Collective task must cover [0, vl) with vstart == 0");
    panic_if(task.checkAvailability && !availability.enabled(),
             "Collective task checks availability without a directory");

    // Sólo las combinaciones enteras están implementadas; el resto llega
    // con la fase que active su familia.
    switch (task.operation) {
        case CollectiveOperation::IntegerSum:
        case CollectiveOperation::IntegerMin:
        case CollectiveOperation::IntegerMinUnsigned:
        case CollectiveOperation::IntegerMax:
        case CollectiveOperation::IntegerMaxUnsigned:
            break;
        default:
            panic("Collective operation not implemented yet");
    }
    panic_if(task.order != CollectiveOrder::Unordered,
             "Sequential collective order not implemented yet");
    panic_if(config.masked, "Masked collective tasks not implemented yet");

    const auto registers = VectorSupport::groupRegisterCount(config.lmul);
    panic_if(!task.source.naturallyAligned() ||
                 task.source.regCount != registers,
             "Collective source group does not match LMUL");
    // La semilla y el destino vectorial sólo usan el elemento 0: basta un
    // registro (RVV: vs1 y vd de una reducción tienen EMUL = 1).
    if (task.seed) {
        panic_if(!task.seed->naturallyAligned() || !task.seed->regCount,
                 "Invalid collective seed register");
    }
    if (const auto *reg = std::get_if<VectorRegRef>(&task.destination)) {
        panic_if(!reg->naturallyAligned() || !reg->regCount,
                 "Invalid collective vector destination");
    } else {
        const auto &scalar = std::get<ScalarDestination>(task.destination);
        panic_if(scalar.registerClass != ScalarRegisterClass::Integer,
                 "Floating-point collective results not implemented yet");
    }
    const auto element_bytes = VectorSupport::elementBytes(config.sewBits);
    panic_if(element_bytes > network.capabilities().maxPacketBytes,
             "Collective partial does not fit an interconnect packet");
}

LaneId
CollectiveUnit::rootLane(const CollectiveTask &task) const
{
    // La raíz es la lane que posee el elemento 0 del destino, para escribir
    // sin red; con destino escalar, la del elemento 0 de la fuente. El
    // mapper es la única autoridad de ubicación.
    const auto eb = VectorSupport::elementBytes(task.config.sewBits);
    VectorRegRef reg = task.source;
    if (const auto *vector = std::get_if<VectorRegRef>(&task.destination)) {
        reg = *vector;
    }
    const auto words = mapper.map(reg, ByteRange{0, eb}, ByteEnable(eb, 1));
    panic_if(words.size() != 1, "Element 0 spans several VRF words");
    return words.front().laneId;
}

void
CollectiveUnit::addSourceWords(TaskState &state, const VectorRegRef &reg,
                               uint32_t first, uint32_t count) const
{
    const auto eb = state.elementBytes;
    const ByteRange range{first * eb, count * eb};
    for (auto &fragment : mapper.map(reg, range, ByteEnable(range.size, 1))) {
        panic_if(fragment.originalRange.offset % eb ||
                     fragment.originalRange.size % eb,
                 "Collective source word splits an element");
        SourceWord word;
        word.firstElement = fragment.originalRange.offset / eb;
        word.elementCount = fragment.originalRange.size / eb;
        word.access.reg = reg;
        const auto lane = fragment.laneId;
        word.access.word = std::move(fragment);
        state.lanes[lane].words.push_back(state.sources.size());
        state.sources.push_back(std::move(word));
    }
}

void
CollectiveUnit::buildPlan(TaskState &state) const
{
    const auto &task = state.task;
    const auto lanes = mapper.geometry().numLanes;
    state.lanes.resize(lanes);
    addSourceWords(state, task.source, task.task.elements.firstElement,
                   task.task.elements.elementCount);
    // La semilla es una palabra más de la lane que posee su elemento 0.
    if (task.seed) {
        addSourceWords(state, *task.seed, 0, 1);
    }
    panic_if(state.sources.size() >
                 (std::numeric_limits<VrfAccessId>::max() - 2) / 2,
             "Collective task exhausted VRF access identifiers");
    for (LaneId lane = 0; lane < lanes; ++lane) {
        state.lanes[lane].childrenExpected = state.plan.children(lane);
    }
    if (const auto *reg = std::get_if<VectorRegRef>(&task.destination)) {
        const auto eb = state.elementBytes;
        auto words = mapper.map(*reg, ByteRange{0, eb}, ByteEnable(eb, 1));
        WordAccess result;
        result.reg = *reg;
        result.word = std::move(words.front());
        panic_if(result.word.laneId != state.plan.root(),
                 "Collective root does not own the result element");
        state.result = std::move(result);
    }
}

TransferResult
CollectiveUnit::acceptTask(const CollectiveTask &task)
{
    // Retry no reserva recursos ni conserva referencias a la tarea recibida.
    if (active) {
        ++stats.retries;
        return TransferResult::Retry;
    }
    validateTask(task);
    const auto root = rootLane(task);
    active.emplace(TaskState{task,
                             VectorSupport::elementBytes(task.config.sewBits),
                             CollectiveCombinePlan(placement, root),
                             {},
                             {},
                             std::nullopt,
                             false});
    buildPlan(*active);
    stats.accept(task.task.elements.elementCount,
                 uint64_t{task.task.elements.elementCount} *
                     active->elementBytes);
    wakeup();
    return TransferResult::Accepted;
}

VrfAccessKey
CollectiveUnit::accessKey(VrfAccessId access_id) const
{
    return VrfAccessKey{
        active->task.task.key,
        VrfRequester{VrfRequesterKind::Collective, std::nullopt}, access_id};
}

std::optional<VrfOffer>
CollectiveUnit::peekOffer(LaneId lane_id, uint32_t input) const
{
    if (!active || input >= active->lanes[lane_id].offers.size()) {
        return std::nullopt;
    }
    // La entrada input muestra el input-ésimo acceso ofrecido y aún no
    // concedido de esta lane: lecturas en orden y, en la raíz, la
    // escritura del resultado.
    const auto index = active->lanes[lane_id].offers[input];
    const WordAccess *access = nullptr;
    if (index == std::numeric_limits<std::size_t>::max()) {
        access = &*active->result;
    } else {
        access = &active->sources[index].access;
    }
    panic_if(access->phase != AccessPhase::Offered || !access->request,
             "Collective offer has no stable request");
    return VrfOffer{&*access->request, access->eligibleAt,
                    access->publishedAt};
}

void
CollectiveUnit::recvVrfGrant(const VrfAccessKey &key)
{
    panic_if(!active || key.task != active->task.task.key ||
                 key.requester.kind != VrfRequesterKind::Collective,
             "Collective VRF grant with a foreign identity");
    std::size_t index = std::numeric_limits<std::size_t>::max();
    WordAccess *access = nullptr;
    if (key.accessId == ResultAccessId) {
        panic_if(!active->result, "Collective grant of a missing result");
        access = &*active->result;
    } else {
        index = key.accessId / 2;
        panic_if(key.accessId % 2 || index >= active->sources.size(),
                 "Collective grant of an unknown source word");
        access = &active->sources[index].access;
    }
    panic_if(access->phase != AccessPhase::Offered ||
                 access->eligibleAt > curTick(),
             "Collective VRF grant in a wrong phase or before eligibility");
    // El LRF ya copió la petición; la oferta deja de ser visible.
    access->phase = AccessPhase::Granted;
    auto &offers = active->lanes[access->word.laneId].offers;
    const auto found = std::find(offers.begin(), offers.end(), index);
    panic_if(found == offers.end(), "Granted collective access not offered");
    offers.erase(found);
    if (index != std::numeric_limits<std::size_t>::max()) {
        ++sourceReads;
    }
}

bool
CollectiveUnit::readAllowed(const SourceWord &word) const
{
    if (!active->task.checkAvailability) {
        return true;
    }
    // RAW: ningún comando anterior tiene pendiente la escritura.
    const auto &access = word.access;
    return availability.readable(active->task.task.key.command, access.word);
}

bool
CollectiveUnit::publishReads(LaneId lane, std::vector<bool> &woken, bool &held)
{
    // Leer en orden, con un buffer por palabra hasta combinarla.
    auto &state = *active;
    auto &agent = state.lanes[lane];
    bool progress = false;
    while (agent.nextRead < agent.words.size() &&
           agent.buffersInUse < parameters.sourceBuffersPerLane) {
        const auto index = agent.words[agent.nextRead];
        auto &word = state.sources[index];
        if (!readAllowed(word)) {
            ++rangeReadStalls;
            held = true;
            break;
        }
        auto &access = word.access;
        const auto &range = access.word.originalRange;
        access.request = VrfReadRequest{
            VrfAccess{accessKey(static_cast<VrfAccessId>(2 * index)),
                      access.reg, range, ByteEnable(range.size, 1)}};
        // Elegible desde el siguiente flanco, como el resto de productores.
        access.eligibleAt = vpuClockEdge(owner, Cycles(1));
        access.publishedAt = curTick();
        access.phase = AccessPhase::Offered;
        agent.offers.push_back(index);
        ++agent.buffersInUse;
        ++agent.nextRead;
        woken[lane] = true;
        progress = true;
    }
    return progress;
}

uint64_t
CollectiveUnit::combine(std::optional<uint64_t> partial, uint64_t value) const
{
    // Un parcial vacío (lane sin elementos) no altera la combinación.
    const auto bits = active->task.config.sewBits;
    const auto mask = ElementCodec::mask(bits);
    value &= mask;
    if (!partial) {
        return value;
    }
    const uint64_t current = *partial & mask;
    switch (active->task.operation) {
        case CollectiveOperation::IntegerSum:
            // Suma módulo 2^SEW (RVV: vredsum descarta el desbordamiento).
            return (current + value) & mask;
        case CollectiveOperation::IntegerMin:
            return signExtend(value, bits) < signExtend(current, bits)
                       ? value
                       : current;
        case CollectiveOperation::IntegerMinUnsigned:
            return std::min(current, value);
        case CollectiveOperation::IntegerMax:
            return signExtend(value, bits) > signExtend(current, bits)
                       ? value
                       : current;
        case CollectiveOperation::IntegerMaxUnsigned:
            return std::max(current, value);
        default:
            panic("Collective operation not implemented yet");
    }
}

bool
CollectiveUnit::combineReady(LaneId lane)
{
    // El combinador de la lane toma una entrada cada vez: una palabra
    // leída (todos sus elementos) o una contribución recibida. Sin orden
    // exigido, cualquiera vale; primero las palabras, en orden de lectura.
    auto &state = *active;
    auto &agent = state.lanes[lane];
    if (agent.readyWords.empty() && agent.readyChildren.empty()) {
        return false;
    }
    if (agent.busyUntil > curTick()) {
        ++combineBusyStalls;
        return false;
    }
    if (!agent.readyWords.empty()) {
        auto &word = state.sources[agent.readyWords.front()];
        agent.readyWords.pop_front();
        const auto bits = state.task.config.sewBits;
        for (uint32_t i = 0; i < word.elementCount; ++i) {
            agent.partial =
                combine(agent.partial, ElementCodec::read(word.data, i, bits,
                                                          targetByteOrder));
        }
        elementsCombined += word.elementCount;
        word.data.clear();
        word.data.shrink_to_fit();
        --agent.buffersInUse;
        ++agent.wordsCombined;
    } else {
        const auto value = agent.readyChildren.front();
        agent.readyChildren.pop_front();
        if (value) {
            agent.partial = combine(agent.partial, *value);
        }
        ++agent.childrenCombined;
    }
    agent.busyUntil = vpuClockEdge(owner, Cycles(parameters.combineLatency));
    return true;
}

bool
CollectiveUnit::sendPartial(LaneId lane)
{
    // Una lane envía su parcial a su padre cuando ha combinado todas sus
    // palabras y todas las contribuciones de sus hijos.
    auto &state = *active;
    auto &agent = state.lanes[lane];
    const auto parent = state.plan.parent(lane);
    if (!parent || agent.sent || agent.wordsCombined < agent.words.size() ||
        agent.childrenCombined < agent.childrenExpected ||
        agent.busyUntil > curTick()) {
        return false;
    }
    const auto eb = state.elementBytes;
    InterconnectPacket packet;
    packet.key =
        TransferKey{state.task.task.key, static_cast<TransferId>(lane)};
    packet.sourceLane = lane;
    packet.destinationLane = *parent;
    packet.kind = TransferKind::Contribution;
    packet.sourceRange = ByteRange{0, eb};
    packet.destinationReg = state.task.source;
    packet.destinationRange = ByteRange{0, eb};
    packet.data.assign(eb, 0);
    // El valor viaja con SEW/8 bytes; un parcial vacío, con todos los
    // bytes deshabilitados.
    packet.byteEnable.assign(eb, agent.partial ? 1 : 0);
    if (agent.partial) {
        ElementCodec::write(packet.data, 0, state.task.config.sewBits,
                            *agent.partial, targetByteOrder);
    }
    if (network.send(packet) == TransferResult::Retry) {
        ++contributionRetries;
        return false;
    }
    // La red guarda su copia: el parcial de la lane queda libre.
    agent.sent = true;
    agent.partial.reset();
    ++contributionsSent;
    return true;
}

bool
CollectiveUnit::reserveReception(LaneId lane, const TransferKey &key,
                                 TransferKind kind, uint32_t bytes)
{
    panic_if(kind != TransferKind::Contribution,
             "Collective receiver got a transfer of another class");
    panic_if(!active || key.task != active->task.task.key ||
                 bytes != active->elementBytes,
             "Collective reception for an unknown transfer");
    auto &agent = active->lanes[lane];
    const auto source = static_cast<LaneId>(key.transferId);
    panic_if(source >= active->lanes.size() ||
                 active->plan.parent(source) != std::optional<LaneId>(lane) ||
                 agent.childrenReserved >= agent.childrenExpected,
             "Collective reception that the plan does not expect");
    // Cada hijo esperado tiene su hueco en el estado de la tarea.
    ++agent.childrenReserved;
    return true;
}

void
CollectiveUnit::receiveContribution(LaneId lane,
                                    const InterconnectPacket &packet)
{
    panic_if(!active || packet.kind != TransferKind::Contribution ||
                 packet.key.task != active->task.task.key ||
                 packet.destinationLane != lane ||
                 packet.data.size() != active->elementBytes,
             "Collective delivery for an unknown transfer");
    auto &agent = active->lanes[lane];
    panic_if(agent.readyChildren.size() + agent.childrenCombined >=
                 agent.childrenReserved,
             "Collective delivery without its reservation");
    std::optional<uint64_t> value;
    if (packet.byteEnable.front()) {
        value = ElementCodec::read(packet.data, 0, active->task.config.sewBits,
                                   targetByteOrder);
    }
    agent.readyChildren.push_back(value);
    ++contributionsReceived;
    wakeup();
}

uint64_t
CollectiveUnit::scalarValue(uint64_t value) const
{
    // Contrato de la 3.2-D para x[rd]: extensión de signo de SEW a XLEN.
    // El perfil actual es RV64; con SEW > XLEN se truncaría.
    return static_cast<uint64_t>(
        signExtend(value, active->task.config.sewBits));
}

bool
CollectiveUnit::finishRoot(std::vector<bool> &woken, bool &held)
{
    auto &state = *active;
    const auto root = state.plan.root();
    auto &agent = state.lanes[root];
    if (agent.wordsCombined < agent.words.size() ||
        agent.childrenCombined < agent.childrenExpected ||
        agent.busyUntil > curTick()) {
        return false;
    }
    // vl > 0: la raíz tiene siempre algún elemento combinado.
    panic_if(!agent.partial, "Collective root finished without a value");
    if (!state.result) {
        ++scalarResults;
        finish(scalarValue(*agent.partial));
        return true;
    }
    if (state.resultOffered) {
        return false;
    }
    auto &result = *state.result;
    if (state.task.checkAvailability &&
        !availability.writable(state.task.task.key.command, result.word)) {
        ++rangeWriteStalls;
        held = true;
        return false;
    }
    // Sólo los SEW/8 bytes del elemento 0: el resto de vd es tail.
    const auto eb = state.elementBytes;
    ByteBuffer data(eb, 0);
    ElementCodec::write(data, 0, state.task.config.sewBits, *agent.partial,
                        targetByteOrder);
    result.request = VrfWriteRequest{
        VrfAccess{accessKey(ResultAccessId), result.reg,
                  result.word.originalRange, ByteEnable(eb, 1)},
        std::move(data)};
    result.eligibleAt = vpuClockEdge(owner, Cycles(1));
    result.publishedAt = curTick();
    result.phase = AccessPhase::Offered;
    agent.offers.push_back(std::numeric_limits<std::size_t>::max());
    state.resultOffered = true;
    woken[root] = true;
    return true;
}

void
CollectiveUnit::recvVrfReadResponse(const ReadResponse &response)
{
    panic_if(!active || response.key.task != active->task.task.key ||
                 response.key.requester.kind != VrfRequesterKind::Collective ||
                 response.key.accessId % 2 != 0 ||
                 response.key.accessId / 2 >= active->sources.size(),
             "Unexpected collective VRF read response");
    const std::size_t index = response.key.accessId / 2;
    auto &word = active->sources[index];
    panic_if(word.access.phase != AccessPhase::Granted ||
                 response.data.size() != word.access.word.originalRange.size,
             "Collective VRF read response has wrong phase or size");
    word.access.phase = AccessPhase::Done;
    word.access.request.reset();
    word.data = response.data;
    active->lanes[word.access.word.laneId].readyWords.push_back(index);
    wakeup();
}

void
CollectiveUnit::recvVrfWriteAck(const WriteAck &ack)
{
    panic_if(!active || ack.key.task != active->task.task.key ||
                 ack.key.requester.kind != VrfRequesterKind::Collective ||
                 ack.key.accessId != ResultAccessId || !active->result ||
                 active->result->phase != AccessPhase::Granted,
             "Unexpected collective VRF write acknowledgement");
    // El WriteAck del elemento 0 cierra la tarea.
    active->result->phase = AccessPhase::Done;
    ++vectorResults;
    finish(std::nullopt);
}

void
CollectiveUnit::wakeup()
{
    if (active && !progressEvent.scheduled()) {
        owner.schedule(progressEvent, vpuClockEdge(owner, Cycles(1)));
    }
}

void
CollectiveUnit::evaluate()
{
    if (!active) {
        return;
    }
    // Un paso por evento en cada lane: publicar lecturas, combinar una
    // entrada y enviar el parcial; después, cerrar en la raíz.
    const auto lanes = mapper.geometry().numLanes;
    std::vector<bool> woken(lanes, false);
    bool held = false;
    for (LaneId lane = 0; lane < lanes; ++lane) {
        publishReads(lane, woken, held);
        combineReady(lane);
        sendPartial(lane);
    }
    finishRoot(woken, held);
    for (LaneId lane = 0; lane < lanes; ++lane) {
        if (woken[lane]) {
            wakeVrf(lane);
        }
    }
    // Mientras haya tarea se reevalúa cada ciclo: el combinador, la red y
    // la disponibilidad pueden liberarse sin que otro evento la despierte.
    // finish() ya ha liberado la tarea si ha terminado.
    wakeup();
}

void
CollectiveUnit::finish(std::optional<RegVal> scalar)
{
    auto &state = *active;
    for (const auto &agent : state.lanes) {
        panic_if(agent.buffersInUse || !agent.readyWords.empty() ||
                     !agent.readyChildren.empty() || !agent.offers.empty() ||
                     agent.childrenCombined != agent.childrenExpected,
                 "Collective task finished with held resources");
    }
    UnitCompletion completion{state.task.task.key,
                              UnitCompletionStatus::Success, std::nullopt};
    completion.scalarValue = scalar;
    // Liberar la capacidad antes del callback permite admitir otra tarea.
    stats.complete();
    active.reset();
    sendCompletion(completion);
}

} // namespace gem5::vector_engine
