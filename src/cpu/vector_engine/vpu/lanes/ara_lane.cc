// SPDX-License-Identifier: BSD-3-Clause

#include "cpu/vector_engine/vpu/lanes/ara_lane.hh"

#include <algorithm>
#include <limits>
#include <string>
#include <utility>

#include "base/logging.hh"
#include "cpu/vector_engine/common/element_codec.hh"
#include "cpu/vector_engine/common/vector_support.hh"

namespace gem5::vector_engine
{

AraLane::UnitClassState::UnitClassState(statistics::Group *parent,
                                        const std::string &name,
                                        const ExecutionParameters &parameters)
    : statistics::Group(parent, name.c_str()),
      parameters(parameters),
      lhsBuffers(this, "lhsBuffers", "held LHS operand queue entries"),
      rhsBuffers(this, "rhsBuffers", "held RHS operand queue entries"),
      accBuffers(this, "accBuffers",
                 "held accumulator (previous vd) operand queue entries"),
      resultBuffers(this, "resultBuffers", "reserved result buffers"),
      operandWaitCycles(this, "operandWaitCycles",
                        statistics::units::Cycle::get(),
                        "Stream-cycles with a fragment to read but a full "
                        "operand queue"),
      rangeWaitCycles(this, "rangeWaitCycles",
                      statistics::units::Cycle::get(),
                      "Stream-cycles whose next read waits for an older "
                      "command to write those bytes (range chaining)"),
      rangeWriteWaitCycles(this, "rangeWriteWaitCycles",
                           statistics::units::Cycle::get(),
                           "Writeback-cycles held because an older command "
                           "still has to read or write the destination "
                           "(range WAR/WAW)"),
      resultWaitCycles(this, "resultWaitCycles",
                       statistics::units::Cycle::get(),
                       "Issue head cycles waiting for result space"),
      maskWaitCycles(this, "maskWaitCycles", statistics::units::Cycle::get(),
                     "Issue head cycles of a masked fragment waiting for "
                     "its v0 predicate"),
      admissionRetries(this, "admissionRetries",
                       statistics::units::Count::get(),
                       "Fragments of this class rejected for lack of a free "
                       "lane context"),
      executionRetries(this, "executionRetries",
                       statistics::units::Count::get(),
                       "Bundle attempts rejected by every unit of the class")
{}

ModuleStats &
AraLane::UnitClassState::buffers(AccessRole role)
{
    switch (role) {
        case AccessRole::Lhs:
            return lhsBuffers;
        case AccessRole::Rhs:
            return rhsBuffers;
        case AccessRole::Acc:
            return accBuffers;
        default:
            panic("Operand queue for a non-source role");
    }
}

AraLane::AraLane(ClockedObject &owner, const AddressMapper &mapper,
                 const LaneParameters &parameters, LaneId lane_id,
                 ByteOrder target_byte_order, VrfWakeup wake_vrf,
                 CompletionSender send_completion)
    : stats(&owner, "lane" + std::to_string(lane_id), "lane fragments"),
      writebacks(&stats, "writebacks", "retained writebacks"),
      vrfReads(&stats, "vrfReads", statistics::units::Count::get(),
               "Operand reads granted by local VRF"),
      vrfWrites(&stats, "vrfWrites", statistics::units::Count::get(),
                "Writebacks granted by local VRF"),
      predicatesReceived(&stats, "predicatesReceived",
                         statistics::units::Count::get(),
                         "v0 predicates received for masked fragments"),
      inactiveElements(&stats, "inactiveElements",
                       statistics::units::Count::get(),
                       "Masked-off elements not computed nor written"),
      emptyWrites(&stats, "emptyWrites", statistics::units::Count::get(),
                  "Writebacks of masked fragments with no active element"),
      predicateRetries(&stats, "predicateRetries",
                       statistics::units::Count::get(),
                       "Predicate deliveries rejected by a full queue"),
      aluClass(&stats, "aluClass", parameters.alu.unit),
      fpuClass(&stats, "fpuClass", parameters.fpu.unit),
      owner(owner),
      mapper(mapper),
      parameters(parameters),
      laneId(lane_id),
      targetByteOrder(target_byte_order),
      wakeVrf(std::move(wake_vrf)),
      sendCompletion(std::move(send_completion)),
      predicateQueue(*this),
      fpu(
          owner, lane_id,
          [this](const ExecutionResult &result) {
              recvExecutionResult(result);
          },
          stats, parameters.fpu),
      progressEvent([this] { evaluate(); },
                    owner.name() + ".lane" + std::to_string(lane_id), false,
                    VpuProgressPriority)
{
    fatal_if(!parameters.currentProfile(mapper.geometry().laneWordBytes),
             "Lane configuration requires unimplemented resources");
    fatal_if(laneId >= mapper.geometry().numLanes,
             "AraLane identity is outside the VRF geometry");
    fatal_if(targetByteOrder != ByteOrder::little &&
                 targetByteOrder != ByteOrder::big,
             "AraLane requires the target byte order");
    fatal_if(!wakeVrf || !sendCompletion,
             "AraLane requires VRF wakeup and completion endpoints");
    fatal_if(parameters.contextCount() > contexts.max_size() ||
                 parameters.contextCount() + ReadStreamPorts >
                     std::vector<VrfRequestPort>().max_size(),
             "Lane context or port count exceeds host container capacity");
    fatal_if(parameters.alusPerLane > alus.max_size(),
             "ALU count exceeds host container capacity");
    contexts.resize(parameters.contextCount());
    // Todas las instancias comparten parámetros, pero no ocupación.
    alus.reserve(parameters.alusPerLane);
    for (std::size_t i = 0; i < parameters.alusPerLane; ++i) {
        alus.push_back(std::make_unique<Alu>(
            owner, lane_id, i,
            [this](const ExecutionResult &result) {
                recvExecutionResult(result);
            },
            stats, parameters.alu));
    }
}

AraLane::~AraLane()
{
    panic_if(!isIdle(), "Destroying AraLane before its work has drained");
}

bool
AraLane::isIdle() const
{
    const auto streams_idle = [](const UnitClassState &pool) {
        return std::all_of(pool.streams.begin(), pool.streams.end(),
                           [](const OperandStream &stream) {
                               return !stream.held && !stream.offer;
                           });
    };
    return std::none_of(contexts.begin(), contexts.end(),
                        [](const auto &state) { return state.has_value(); }) &&
           streams_idle(aluClass) && !aluClass.resultBundles &&
           streams_idle(fpuClass) && !fpuClass.resultBundles &&
           std::all_of(alus.begin(), alus.end(),
                       [](const auto &alu) { return alu->isIdle(); }) &&
           fpu.isIdle() && predicates.empty() && !predicateEntriesInUse &&
           !progressEvent.scheduled();
}

InterconnectReceiver &
AraLane::predicateReceiver()
{
    return predicateQueue;
}

bool
AraLane::PredicateQueue::reserveReception(TransferKey key, TransferKind kind,
                                          uint32_t bytes)
{
    panic_if(!key.valid(), "Predicate reception without identity");
    return lane.reservePredicate(kind, bytes);
}

void
AraLane::PredicateQueue::receive(const InterconnectPacket &packet)
{
    lane.receivePredicate(packet);
}

bool
AraLane::reservePredicate(TransferKind kind, uint32_t bytes)
{
    panic_if(kind != TransferKind::Predicate || !bytes,
             "Lane predicate queue got a transfer of another class");
    // Una entrada por predicado, reservada hasta que su fragmento lo toma.
    // Sin entrada no queda reserva y el emisor reintenta.
    if (predicateEntriesInUse >= parameters.predicateEntries) {
        ++predicateRetries;
        return false;
    }
    ++predicateEntriesInUse;
    return true;
}

void
AraLane::receivePredicate(const InterconnectPacket &packet)
{
    panic_if(packet.kind != TransferKind::Predicate ||
                 packet.destinationLane != laneId ||
                 packet.data.size() != packet.sourceRange.size ||
                 !predicateEntriesInUse,
             "Lane predicate delivery without its reservation");
    const PredicateKey key{packet.key.task.command,
                           packet.destinationRange.offset};
    const auto inserted = predicates.emplace(
        key, StoredPredicate{packet.sourceRange, packet.data});
    panic_if(!inserted.second, "Duplicate predicate for a lane fragment");
    ++predicatesReceived;
    // El fragmento puede estar esperando en la cabeza de su clase.
    wakeup();
}

bool
AraLane::takePredicate(LaneFragmentState &state)
{
    const auto &task = state.task;
    const auto found = predicates.find(
        PredicateKey{task.key.task.command, task.destinationRange.offset});
    if (found == predicates.end()) {
        return false;
    }
    // Expandir un bit por elemento a la actividad del bundle y a los bytes
    // que escribirá el writeback (EEW = SEW en las operaciones admitidas).
    const auto &stored = found->second;
    const auto element_bytes = VectorSupport::elementBytes(task.sewBits);
    const uint64_t first_bit = uint64_t{stored.maskBytes.offset} * 8;
    state.bundle.active.assign(task.elements.elementCount, 0);
    state.writeEnable.assign(task.destinationRange.size, 0);
    uint32_t active_count = 0;
    for (uint32_t i = 0; i < task.elements.elementCount; ++i) {
        const uint64_t element = uint64_t{task.elements.firstElement} + i;
        panic_if(element < first_bit,
                 "Predicate does not cover its fragment elements");
        const uint64_t bit = element - first_bit;
        panic_if(bit / 8 >= stored.bits.size(),
                 "Predicate does not cover its fragment elements");
        if (!((stored.bits[bit / 8] >> (bit % 8)) & 1)) {
            continue;
        }
        state.bundle.active[i] = 1;
        std::fill_n(state.writeEnable.begin() + i * element_bytes,
                    element_bytes, uint8_t{1});
        ++active_count;
    }
    inactiveElements += task.elements.elementCount - active_count;
    predicates.erase(found);
    --predicateEntriesInUse;
    state.predicateTaken = true;
    return true;
}

void
AraLane::attachAvailability(const WordAvailability &slice, bool range_war,
                            WarRelease release)
{
    fatal_if(availability || nextAdmission != 0,
             "Lane availability must be attached once, before execution");
    availability = &slice;
    warResultGating = range_war && release == WarRelease::Result;
}

std::vector<VrfRequestPort>
AraLane::vrfPorts()
{
    // Lecturas: un puerto por flujo, con el nombre del peticionario de Ara
    // equivalente. Escrituras: un puerto por contexto.
    std::vector<VrfRequestPort> ports;
    ports.reserve(contexts.size() + ReadStreamPorts);
    // Cada clase lleva además su grupo para el árbitro del VRF (3.3-C).
    struct StreamClass
    {
        ExecutionClass unit;
        const char *prefix;
        VrfRequesterGroup group;
    };
    const std::array<StreamClass, 2> classes{
        {{ExecutionClass::IntegerAlu, "Alu", VrfRequesterGroup::AluOperand},
         {ExecutionClass::FloatingPoint, "Fpu",
          VrfRequesterGroup::FpuOperand}}};
    for (const auto &[unit_class, prefix, group] : classes) {
        const auto unit = unit_class;
        for (const auto role : SourceRoleList) {
            // A, B y C como los operandos de las colas de Ara.
            const char *suffix = "A";
            if (role == AccessRole::Rhs) {
                suffix = "B";
            } else if (role == AccessRole::Acc) {
                suffix = "C";
            }
            VrfRequestPort port;
            port.peek = [this, unit, role] { return peekStream(unit, role); };
            port.granted = [this, unit, role](const VrfAccessKey &key) {
                recvStreamGrant(unit, role, key);
            };
            port.name = std::string(prefix) + suffix;
            port.group = group;
            ports.push_back(std::move(port));
        }
    }
    for (std::size_t i = 0; i < contexts.size(); ++i) {
        ports.push_back({[this, i] { return peekWriteback(i); },
                         [this, i](const VrfAccessKey &key) {
                             recvWritebackGrant(i, key);
                         },
                         "Dst" + std::to_string(i),
                         VrfRequesterGroup::LaneWriteback});
    }
    return ports;
}

std::optional<VrfOffer>
AraLane::peekStream(ExecutionClass unit, AccessRole role) const
{
    const auto &stream =
        unitClass(unit).streams[static_cast<std::size_t>(role)];
    if (!stream.offer) {
        return std::nullopt;
    }
    return VrfOffer{&stream.offer->request, stream.offer->eligibleAt,
                    stream.offer->publishedAt};
}

void
AraLane::recvStreamGrant(ExecutionClass unit, AccessRole role,
                         const VrfAccessKey &key)
{
    const auto index = static_cast<std::size_t>(role);
    auto &stream = unitClass(unit).streams[index];
    panic_if(!stream.offer || stream.offer->eligibleAt > curTick() ||
                 vrfAccess(stream.offer->request).key != key ||
                 !contexts[stream.offerContext],
             "Unknown or duplicate lane operand grant");
    auto &state = *contexts[stream.offerContext];
    panic_if(state.inFlight[index] || state.ready[index],
             "Lane operand granted twice");
    state.inFlight[index] = key;
    stream.offer.reset();
    ++vrfReads;
    // El LRF ya tomó su copia de la petición: el flujo puede publicar la
    // lectura siguiente, que será elegible en el ciclo siguiente.
    advanceStream(unit, role);
}

std::optional<VrfOffer>
AraLane::peekWriteback(std::size_t context) const
{
    if (!contexts[context]) {
        return std::nullopt;
    }
    const auto &slot = contexts[context]->writeback;
    // Un writeback retenido por WAR/WAW no se ofrece hasta que la palabra
    // destino queda libre; evaluate lo publica entonces.
    if (!slot || slot->granted || contexts[context]->writebackHeld) {
        return std::nullopt;
    }
    return VrfOffer{&slot->request, slot->eligibleAt, slot->publishedAt};
}

void
AraLane::recvWritebackGrant(std::size_t context, const VrfAccessKey &key)
{
    panic_if(!contexts[context], "VRF grant without a lane context");
    auto &slot = contexts[context]->writeback;
    panic_if(!slot || slot->granted || slot->eligibleAt > curTick() ||
                 vrfAccess(slot->request).key != key,
             "Unknown or duplicate lane VRF grant");
    slot->granted = true;
    ++vrfWrites;
}

void
AraLane::validateTask(const LaneTask &task) const
{
    const auto &arithmetic = task.arithmetic;
    panic_if(!task.key.valid() || task.laneId != laneId ||
                 !task.elements.valid() || !isValid(task.lmul),
             "Invalid lane fragment identity or elements");
    panic_if(!VectorSupport::supportsExecution(arithmetic, task.sewBits,
                                               task.fpContext),
             "Unsupported operation in an admitted lane fragment");
    const auto *second_source =
        std::get_if<VectorRegRef>(&arithmetic.secondOperand);
    panic_if(task.secondVectorSourceRange.has_value() !=
                 (second_source != nullptr),
             "Lane fragment has inconsistent second operand");
    const bool reads_destination =
        operationTraits(arithmetic.operation)->readsDestination;
    panic_if(task.accumulatorRange.has_value() != reads_destination,
             "Lane fragment has inconsistent accumulator operand");

    const auto element_bytes = VectorSupport::elementBytes(task.sewBits);
    const uint64_t offset =
        uint64_t{task.elements.firstElement} * element_bytes;
    const uint64_t size = uint64_t{task.elements.elementCount} * element_bytes;
    panic_if(offset + size > std::numeric_limits<uint32_t>::max() ||
                 size > parameters.maxBundleBytes,
             "Lane fragment exceeds one word or its byte range overflows");
    const ByteRange expected{static_cast<uint32_t>(offset),
                             static_cast<uint32_t>(size)};
    const bool second_matches =
        !second_source || *task.secondVectorSourceRange == expected;
    const bool accumulator_matches =
        !reads_destination || *task.accumulatorRange == expected;
    panic_if(task.destinationRange != expected ||
                 task.vectorSourceRange != expected || !second_matches ||
                 !accumulator_matches,
             "Lane byte ranges do not match their elements");

    // regCount describe el contenedor, no los bytes utilizables de un LMUL
    // fraccional. Revisar ambos límites antes de solicitar cualquier acceso.
    panic_if(offset + size > VectorSupport::groupBytes(
                                 mapper.geometry().vlenBytes, task.lmul),
             "Lane fragment exceeds effective LMUL capacity");
    const ByteEnable byte_enable(expected.size, 1);
    const auto expected_regs = VectorSupport::groupRegisterCount(task.lmul);
    const auto check_register = [&](const VectorRegRef &reg) {
        panic_if(!reg.naturallyAligned() || reg.regCount != expected_regs,
                 "Invalid architectural group in a lane fragment");
        const auto mapping = mapper.map(reg, expected, byte_enable);
        panic_if(mapping.size() != 1 || mapping.front().laneId != laneId ||
                     mapping.front().originalRange != expected,
                 "Lane operand must occupy one local VRF word");
    };
    check_register(arithmetic.destination);
    check_register(arithmetic.vectorSource);
    if (second_source) {
        check_register(*second_source);
    }
}

VrfAccess
AraLane::makeAccess(const LaneFragmentKey &fragment, AccessRole role,
                    LaneId lane, const VectorRegRef &reg,
                    const ByteRange &range)
{
    // Cuatro papeles por fragmento (LHS, RHS, ACC y destino): el
    // identificador se deriva de la clave del fragmento, sin contadores que
    // reiniciar al cambiar de tarea.
    constexpr VrfAccessId roles = 4;
    panic_if(fragment.fragmentId >= (InvalidVrfAccessId - roles) / roles,
             "Lane VRF access identifier is not representable");
    const auto access_id = static_cast<VrfAccessId>(
        fragment.fragmentId * roles + static_cast<VrfAccessId>(role));
    return VrfAccess{VrfAccessKey{fragment.task,
                                  VrfRequester{VrfRequesterKind::Lane, lane},
                                  access_id},
                     reg, range, ByteEnable(range.size, 1)};
}

std::pair<std::size_t, std::size_t>
AraLane::contextRange(ExecutionClass unit) const
{
    // Shared: toda la lane. PerClass: primero los de la ALU y después los
    // de la FPU; los índices fijan también los puertos Dst<i>.
    if (parameters.admission != LaneAdmission::PerClass) {
        return {0, contexts.size()};
    }
    if (unit == ExecutionClass::FloatingPoint) {
        return {parameters.aluTaskEntries, contexts.size()};
    }
    return {0, parameters.aluTaskEntries};
}

TransferResult
AraLane::acceptTask(const LaneTask &task)
{
    // Validar antes de elegir contexto. La clase sale de la ficha, salvo
    // la multiplicación entera, que va a la unidad configurada (3.1-C).
    validateTask(task);
    const auto unit = laneExecutionUnit(task.arithmetic.operation,
                                        parameters.integerMultiplyUnit);
    const auto [first, last] = contextRange(unit);
    auto free = std::find_if(contexts.begin() + first,
                             contexts.begin() + last,
                             [](const auto &state) { return !state; });
    if (free == contexts.begin() + last) {
        ++stats.retries;
        ++unitClass(unit).admissionRetries;
        return TransferResult::Retry;
    }
    // Los fragmentos de una tarea llegan en orden creciente. Sólo se puede
    // comprobar frente a los contextos vivos: los cerrados ya no ocupan
    // estado y sus accessId no pueden coincidir con los del nuevo.
    for (const auto &state : contexts) {
        panic_if(state && state->task.key.task == task.key.task &&
                     state->task.key.fragmentId >= task.key.fragmentId,
                 "Duplicate or out-of-order lane fragment");
    }
    free->emplace();
    (*free)->task = task;
    (*free)->admission = nextAdmission++;
    // La clase resuelta fija buffers, unidad y conjunto de contextos.
    (*free)->unit = unit;
    // Un operando que el fragmento no usa se da por servido: su flujo lo
    // salta y no ocupa entrada de la cola.
    for (const auto role : SourceRoleList) {
        const auto index = static_cast<std::size_t>(role);
        if (!usesOperand(task, role)) {
            (*free)->requested[index] = true;
            (*free)->ready[index] = true;
            continue;
        }
        // Con riesgos por rangos, mapear una sola vez la palabra que lee
        // el operando; validateTask ya comprobó que es una palabra local.
        const auto read = operandRead(**free, role);
        if (availability && read) {
            (*free)->sourceWords[index] =
                mapper.map(read->reg, read->range, read->byteEnable)
                    .front();
        }
    }
    // Y la del destino, que consultan la escritura (WAR/WAW) y la política
    // result antes de leer.
    if (availability) {
        (*free)->destinationWord =
            mapper
                .map(task.arithmetic.destination, task.destinationRange,
                     ByteEnable(task.destinationRange.size, 1))
                .front();
    }
    stats.accept(task.elements.elementCount, task.destinationRange.size);
    wakeup();
    return TransferResult::Accepted;
}

std::vector<std::size_t>
AraLane::orderedContexts() const
{
    std::vector<std::size_t> order;
    for (std::size_t i = 0; i < contexts.size(); ++i) {
        if (contexts[i]) {
            order.push_back(i);
        }
    }
    // Reused physical slots do not change admission/issue order. Admission
    // follows task start order and, within a task, fragment order.
    std::sort(order.begin(), order.end(), [&](auto a, auto b) {
        return contexts[a]->admission < contexts[b]->admission;
    });
    return order;
}

const AraLane::UnitClassState &
AraLane::unitClass(ExecutionClass unit) const
{
    if (unit == ExecutionClass::FloatingPoint) {
        return fpuClass;
    }
    panic_if(unit != ExecutionClass::IntegerAlu,
             "Lane fragment has no lane execution class");
    return aluClass;
}

AraLane::UnitClassState &
AraLane::unitClass(ExecutionClass unit)
{
    if (unit == ExecutionClass::FloatingPoint) {
        return fpuClass;
    }
    panic_if(unit != ExecutionClass::IntegerAlu,
             "Lane fragment has no lane execution class");
    return aluClass;
}

std::optional<std::size_t>
AraLane::nextStreamTarget(ExecutionClass unit, AccessRole role) const
{
    // El fragmento más antiguo de la clase al que el flujo aún no ha
    // reservado entrada. Los flujos avanzan en orden de admisión.
    const auto index = static_cast<std::size_t>(role);
    for (const auto i : orderedContexts()) {
        const auto &state = *contexts[i];
        if (state.unit == unit && !state.requested[index]) {
            return i;
        }
    }
    return std::nullopt;
}

bool
AraLane::streamCanAdvance(ExecutionClass unit, AccessRole role) const
{
    const auto &pool = unitClass(unit);
    const auto &stream = pool.streams[static_cast<std::size_t>(role)];
    return !stream.offer &&
           stream.held < pool.parameters.operandEntriesPerSource &&
           nextStreamTarget(unit, role).has_value();
}

void
AraLane::advanceStream(ExecutionClass unit, AccessRole role)
{
    auto &pool = unitClass(unit);
    const auto index = static_cast<std::size_t>(role);
    auto &stream = pool.streams[index];
    // Un escalar ocupa su entrada sin leer el VRF, así que el flujo puede
    // reservar varias en el mismo ciclo; una lectura del VRF, sólo una.
    while (!stream.offer) {
        const auto target = nextStreamTarget(unit, role);
        if (!target) {
            return;
        }
        if (stream.held == pool.parameters.operandEntriesPerSource) {
            return;
        }
        auto &state = *contexts[*target];
        const auto &task = state.task;
        // Chaining por rangos: sin entrada ni oferta hasta que los bytes
        // estén escritos. El flujo es en orden, así que espera en cabeza.
        if (!operandAvailable(state, role)) {
            return;
        }
        ++stream.held;
        state.requested[index] = true;
        state.held[index] = true;
        pool.buffers(role).accept(task.elements.elementCount,
                                  task.destinationRange.size);
        if (state.phase == Phase::Prepare) {
            // El bundle se crea al reservar el primer operando. LHS es vs2
            // y RHS es vs1 o rs1, así que vd = lhs op rhs respeta RVV. ACC
            // sólo tiene espacio si la operación lee el destino previo.
            ByteBuffer accumulator;
            if (task.accumulatorRange) {
                accumulator.resize(task.accumulatorRange->size);
            }
            state.bundle = ExecutionBundle{
                task.key,
                task.arithmetic.operation,
                task.arithmetic.signedness,
                task.sewBits,
                task.elements,
                task.arithmetic.destination,
                task.destinationRange,
                ByteBuffer(task.destinationRange.size),
                ByteBuffer(task.destinationRange.size),
                task.fpContext,
                targetByteOrder,
                task.lmul,
                std::move(accumulator)};
            state.phase = Phase::Read;
        }

        auto read = operandRead(state, role);
        if (!read) {
            // Escalar replicado en la entrada RHS, sin lectura.
            const auto scalar =
                std::get<RegVal>(task.arithmetic.secondOperand);
            for (uint32_t i = 0; i < task.elements.elementCount; ++i) {
                ElementCodec::write(state.bundle.rhs, i, task.sewBits,
                                    scalar, targetByteOrder);
            }
            state.ready[index] = true;
            if (operandsReady(state)) {
                state.phase = Phase::Execute;
            }
            continue;
        }
        stream.offer =
            PendingVrfAccess{VrfReadRequest{std::move(*read)},
                             vpuClockEdge(owner, Cycles(1)), curTick()};
        stream.offerContext = *target;
        wakeVrf();
    }
}

std::optional<VrfAccess>
AraLane::operandRead(const LaneFragmentState &state, AccessRole role) const
{
    // LHS es vs2; RHS es vs1 o el escalar, que no se lee del VRF; ACC es el
    // valor previo del propio destino.
    const auto &task = state.task;
    const VectorRegRef *source = &task.arithmetic.vectorSource;
    ByteRange range = task.vectorSourceRange;
    if (role == AccessRole::Rhs) {
        source = std::get_if<VectorRegRef>(&task.arithmetic.secondOperand);
        if (!source) {
            return std::nullopt;
        }
        range = *task.secondVectorSourceRange;
    } else if (role == AccessRole::Acc) {
        source = &task.arithmetic.destination;
        range = *task.accumulatorRange;
    }
    return makeAccess(task.key, role, laneId, *source, range);
}

bool
AraLane::operandAvailable(const LaneFragmentState &state,
                          AccessRole role) const
{
    // Sin riesgos por rangos, o un escalar sin lectura del VRF: listo.
    const auto &word = state.sourceWords[static_cast<std::size_t>(role)];
    if (!availability || !word) {
        return true;
    }
    const auto command = state.task.key.task.command;
    if (!availability->readable(command, *word)) {
        return false;
    }
    // Política result de WAR: como en Ara, el escritor no lee sus
    // operandos hasta que los lectores anteriores de su destino hayan
    // escrito su resultado de estos elementos.
    if (warResultGating && state.destinationWord &&
        !availability->resultsWritten(command, *state.destinationWord)) {
        return false;
    }
    return true;
}

bool
AraLane::destinationWritable(const LaneFragmentState &state) const
{
    if (!availability || !state.destinationWord) {
        return true;
    }
    return availability->writable(state.task.key.task.command,
                                  *state.destinationWord);
}

bool
AraLane::operandsHeld(const LaneFragmentState &state) const
{
    return std::any_of(state.held.begin(), state.held.end(),
                       [](bool held) { return held; });
}

bool
AraLane::usesOperand(const LaneTask &task, AccessRole role)
{
    // LHS y RHS existen siempre (RHS puede ser el escalar replicado); ACC
    // sólo cuando la ficha lee el destino previo.
    if (role == AccessRole::Acc) {
        return task.accumulatorRange.has_value();
    }
    return true;
}

bool
AraLane::operandsReady(const LaneFragmentState &state)
{
    return std::all_of(state.ready.begin(), state.ready.end(),
                       [](bool ready) { return ready; });
}

bool
AraLane::noReadsInFlight(const LaneFragmentState &state)
{
    return std::none_of(state.inFlight.begin(), state.inFlight.end(),
                        [](const auto &key) { return key.has_value(); });
}

void
AraLane::releaseOperands(LaneFragmentState &state)
{
    // La unidad ya copió los operandos: libera una entrada de cada flujo
    // que el fragmento usa. Los operandos no usados no ocupan entrada.
    auto &pool = unitClass(state.unit);
    for (const auto role : SourceRoleList) {
        if (!usesOperand(state.task, role)) {
            continue;
        }
        const auto index = static_cast<std::size_t>(role);
        auto &stream = pool.streams[index];
        panic_if(!state.held[index] || !state.ready[index] || !stream.held,
                 "Missing operand entry at execution admission");
        --stream.held;
        pool.buffers(role).complete();
        state.held[index] = false;
    }
}

TransferResult
AraLane::sendToUnit(const LaneFragmentState &state)
{
    if (state.unit == ExecutionClass::FloatingPoint) {
        return fpu.acceptBundle(state.bundle);
    }
    // Deterministic placement: the lowest-index instance that accepts.
    // Busy instances record their own Retry; the class counts a retry
    // only when no instance accepts.
    for (auto &alu : alus) {
        if (alu->acceptBundle(state.bundle) == TransferResult::Accepted) {
            return TransferResult::Accepted;
        }
    }
    return TransferResult::Retry;
}

void
AraLane::tryExecute(LaneFragmentState &state)
{
    auto &pool = unitClass(state.unit);
    // Predicación: la unidad necesita saber qué elementos están activos.
    // Sin el predicado, el fragmento espera en la cabeza de su clase.
    if (state.task.masked && !state.predicateTaken && !takePredicate(state)) {
        ++pool.maskWaitCycles;
        return;
    }
    if (!state.resultReserved) {
        if (pool.resultBundles == pool.parameters.resultEntries) {
            ++pool.resultWaitCycles;
            return;
        }
        ++pool.resultBundles;
        state.resultReserved = true;
        pool.resultBuffers.accept(state.task.elements.elementCount,
                                  state.task.destinationRange.size);
    }
    // The single reservation covers waiting for FU admission, execution,
    // retained data and writeback. FU capacity is a different resource.
    state.phase = Phase::WaitExecution;
    const auto accepted = sendToUnit(state);
    if (accepted == TransferResult::Retry) {
        panic_if(state.phase != Phase::WaitExecution,
                 "FU responded to a rejected lane bundle");
        ++pool.executionRetries;
        state.phase = Phase::Execute;
        return;
    }
    panic_if(accepted != TransferResult::Accepted,
             "Invalid execution unit transfer result");
    releaseOperands(state);
    // The FU owns its bounded copy until result delivery. Release lane bytes
    // rather than keeping an unaccounted second operand buffer in each slot.
    ByteBuffer().swap(state.bundle.lhs);
    ByteBuffer().swap(state.bundle.rhs);
    ByteBuffer().swap(state.bundle.accumulator);
}

void
AraLane::wakeup()
{
    // Un writeback retenido por WAR/WAW se reevalúa cada ciclo hasta que su
    // palabra destino queda libre.
    bool ready =
        std::any_of(contexts.begin(), contexts.end(), [](const auto &state) {
            return state && (state->phase == Phase::Execute ||
                             state->phase == Phase::Finish ||
                             state->writebackHeld);
        });
    for (const auto unit :
         {ExecutionClass::IntegerAlu, ExecutionClass::FloatingPoint}) {
        for (const auto role : SourceRoleList) {
            ready = ready || streamCanAdvance(unit, role);
        }
    }
    if (ready && !progressEvent.scheduled()) {
        owner.schedule(progressEvent, vpuClockEdge(owner, Cycles(1)));
    }
}

void
AraLane::evaluate()
{
    for (const auto i : orderedContexts()) {
        if (contexts[i]->phase == Phase::Finish) {
            finish(i);
        }
    }
    // WAR/WAW por rangos: ofrecer sólo los writebacks cuyos bytes destino
    // ya no tienen lecturas ni escrituras anteriores pendientes. La
    // retención conserva el buffer y su crédito, sin pedir servicio al LRF.
    for (const auto i : orderedContexts()) {
        auto &state = *contexts[i];
        if (!state.writebackHeld) {
            continue;
        }
        if (destinationWritable(state)) {
            state.writebackHeld = false;
            state.writeback->eligibleAt = vpuClockEdge(owner, Cycles(1));
            wakeVrf();
        } else {
            ++unitClass(state.unit).rangeWriteWaitCycles;
        }
    }
    // Cada flujo publica, como mucho, una lectura por ciclo.
    for (const auto unit :
         {ExecutionClass::IntegerAlu, ExecutionClass::FloatingPoint}) {
        for (const auto role : SourceRoleList) {
            advanceStream(unit, role);
            // Espera de capacidad (cola llena) o de rango (los bytes aún
            // no están escritos): hay fragmento que leer y no hay oferta.
            auto &pool = unitClass(unit);
            const auto &stream = pool.streams[static_cast<std::size_t>(role)];
            const auto target = nextStreamTarget(unit, role);
            if (stream.offer || !target) {
                continue;
            }
            if (stream.held == pool.parameters.operandEntriesPerSource) {
                ++pool.operandWaitCycles;
            } else if (!operandAvailable(*contexts[*target], role)) {
                ++pool.rangeWaitCycles;
            }
        }
    }
    const auto order = orderedContexts();
    // Start at most one bundle per class and edge. ALU work is evaluated
    // first; the order between classes has no effect because they share
    // no buffers or units.
    issue(order, ExecutionClass::IntegerAlu);
    issue(order, ExecutionClass::FloatingPoint);
    wakeup();
}

void
AraLane::issue(const std::vector<std::size_t> &order, ExecutionClass unit)
{
    // In admission order within the class. A younger ready fragment of this
    // class, of this or a later task, cannot bypass an older fragment of
    // the class still collecting operands. Fragments of the other class are
    // skipped: a retained FP division does not stall integer work.
    for (const auto i : order) {
        auto &state = *contexts[i];
        if (state.unit != unit) {
            continue;
        }
        if (state.phase == Phase::Prepare || state.phase == Phase::Read) {
            return;
        }
        if (state.phase == Phase::Execute) {
            tryExecute(state);
            return;
        }
    }
}

void
AraLane::recvVrfReadResponse(const ReadResponse &response)
{
    for (auto &context : contexts) {
        if (!context) {
            continue;
        }
        auto &state = *context;
        for (std::size_t index = 0; index < SourceRoles; ++index) {
            if (state.inFlight[index] != response.key) {
                continue;
            }
            // Sólo hay lectura en vuelo de operandos que el fragmento usa,
            // así que su rango existe.
            const auto role = static_cast<AccessRole>(index);
            uint32_t expected = state.task.vectorSourceRange.size;
            ByteBuffer *target = &state.bundle.lhs;
            if (role == AccessRole::Rhs) {
                expected = state.task.secondVectorSourceRange->size;
                target = &state.bundle.rhs;
            } else if (role == AccessRole::Acc) {
                expected = state.task.accumulatorRange->size;
                target = &state.bundle.accumulator;
            }
            panic_if(state.phase != Phase::Read || !state.requested[index] ||
                         state.ready[index] ||
                         response.data.size() != expected,
                     "Lane operand response has wrong phase or size");
            *target = response.data;
            state.inFlight[index].reset();
            state.ready[index] = true;
            if (operandsReady(state)) {
                state.phase = Phase::Execute;
            }
            wakeup();
            return;
        }
    }
    panic("Unknown or duplicate lane VRF read response");
}

void
AraLane::recvExecutionResult(const ExecutionResult &result)
{
    auto found =
        std::find_if(contexts.begin(), contexts.end(), [&](const auto &state) {
            return state && state->task.key == result.key;
        });
    panic_if(found == contexts.end(), "Unknown lane execution result");
    auto &state = **found;
    const auto &task = state.task;
    panic_if(state.phase != Phase::WaitExecution || !state.resultReserved ||
                 result.sewBits != task.sewBits ||
                 result.elements != task.elements ||
                 result.destination != task.arithmetic.destination ||
                 result.destinationRange != task.destinationRange ||
                 result.values.size() != task.destinationRange.size ||
                 result.byteOrder != targetByteOrder ||
                 result.emul != task.lmul || !validFpFlags(result.fpFlags) ||
                 (!task.fpContext && result.fpFlags != 0) || state.result ||
                 operandsHeld(state) || state.writeback ||
                 !operandsReady(state),
             "Lane result does not match its reserved fragment");
    // Transfer the retained result bytes into the persistent write request.
    // The metadata keeps flags; one output credit covers both until WriteAck.
    state.result = result;
    auto access =
        makeAccess(task.key, AccessRole::Destination, laneId,
                   task.arithmetic.destination, task.destinationRange);
    // Predicación: sólo los bytes de elementos activos. Una palabra sin
    // ninguno se escribe igual, sin bytes, para cerrar su orden por rangos.
    if (task.masked) {
        panic_if(!state.predicateTaken ||
                     state.writeEnable.size() != access.byteEnable.size(),
                 "Masked lane result without its predicate");
        access.byteEnable = state.writeEnable;
        if (std::none_of(access.byteEnable.begin(), access.byteEnable.end(),
                         [](uint8_t enable) { return enable != 0; })) {
            ++emptyWrites;
        }
    }
    state.writeback = PendingVrfAccess{
        VrfWriteRequest{std::move(access), std::move(state.result->values)},
        vpuClockEdge(owner, Cycles(1)), curTick()};
    state.phase = Phase::Write;
    writebacks.accept(task.elements.elementCount, task.destinationRange.size);
    // WAR/WAW: si aún hay accesos anteriores a los bytes destino, retener
    // el resultado con su crédito. evaluate ofrecerá el writeback después.
    if (!destinationWritable(state)) {
        state.writebackHeld = true;
        wakeup();
        return;
    }
    wakeVrf();
}

void
AraLane::recvVrfWriteAck(const WriteAck &ack)
{
    for (auto &context : contexts) {
        if (!context || !context->writeback ||
            vrfAccess(context->writeback->request).key != ack.key) {
            continue;
        }
        auto &state = *context;
        auto &pool = unitClass(state.unit);
        panic_if(state.phase != Phase::Write || !state.writeback->granted ||
                     !state.resultReserved || !pool.resultBundles,
                 "Lane WriteAck without a granted writeback reservation");
        state.writeback.reset();
        state.resultReserved = false;
        --pool.resultBundles;
        pool.resultBuffers.complete();
        writebacks.complete();
        state.phase = Phase::Finish;
        wakeup();
        return;
    }
    panic("Unknown or duplicate lane VRF write acknowledgement");
}

void
AraLane::finish(std::size_t context)
{
    auto &state = contexts[context];
    panic_if(!state || state->phase != Phase::Finish || !state->result ||
                 operandsHeld(*state) || state->resultReserved ||
                 state->writeback || !noReadsInFlight(*state),
             "Cannot finish a lane fragment with pending obligations");
    const LaneCompletion completion{state->task.key,
                                    UnitCompletionStatus::Success,
                                    state->result->fpFlags};
    // Other fragments may still occupy the FUs: only this fragment closes.
    stats.complete();
    state.reset();
    sendCompletion(completion);
}

} // namespace gem5::vector_engine
