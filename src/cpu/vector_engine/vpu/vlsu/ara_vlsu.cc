// SPDX-License-Identifier: BSD-3-Clause

#include "cpu/vector_engine/vpu/vlsu/ara_vlsu.hh"

#include <algorithm>
#include <limits>
#include <string>
#include <utility>
#include <variant>

#include "base/intmath.hh"
#include "base/logging.hh"
#include "cpu/vector_engine/common/vector_support.hh"

namespace gem5::vector_engine
{

AraVLSU::AraVLSU(ClockedObject &owner, const AddressMapper &mapper,
                 const VlsuParameters &parameters, unsigned address_bits,
                 MemorySender send_memory, BoundaryQuery query_boundaries,
                 VrfWakeup wake_vrf, CompletionSender send_completion,
                 AddressCheckSender send_address_check,
                 ProbeSender send_probe, StoreDataSender send_store_data,
                 StoreReservationSender send_store_reservation,
                 StoreReleaseSender send_store_release,
                 AvailabilityDirectory &availability,
                 const LanePlacement &placement)
    : stats(&owner, "vlsu", "memory tasks"),
      loadTasks(&stats, "loadTasks", statistics::units::Count::get(),
                "Accepted vector load tasks"),
      storeTasks(&stats, "storeTasks", statistics::units::Count::get(),
                 "Accepted vector store tasks"),
      loadElements(&stats, "loadElements", statistics::units::Count::get(),
                   "Loaded elements after VRF write acknowledgement"),
      storeElements(&stats, "storeElements", statistics::units::Count::get(),
                    "Stored elements after memory acknowledgement"),
      loadBytes(&stats, "loadBytes", statistics::units::Byte::get(),
                "Bytes loaded and written back to VRF"),
      storeBytes(&stats, "storeBytes", statistics::units::Byte::get(),
                 "Bytes stored and acknowledged by memory"),
      blocks(&stats, "blocks", statistics::units::Count::get(),
             "Unit-stride blocks prepared, including faulting blocks"),
      splitElementBlocks(&stats, "splitElementBlocks",
                         statistics::units::Count::get(),
                         "One-element blocks crossing a line, page or "
                         "address-space boundary"),
      blockBytes(&stats, "blockBytes", statistics::units::Byte::get(),
                 "Bytes per prepared unit-stride block"),
      blockVrfAccesses(&stats, "blockVrfAccesses",
                       statistics::units::Count::get(),
                       "Local VRF word accesses per prepared block"),
      memoryRequests(&stats, "memoryRequests", statistics::units::Count::get(),
                     "Logical block requests accepted by memory backend"),
      memoryRetries(&stats, "memoryRetries", statistics::units::Count::get(),
                    "Logical block attempts rejected by backend"),
      earlyStoreRequests(&stats, "earlyStoreRequests",
                         statistics::units::Count::get(),
                         "Store blocks sent with their first beat, before "
                         "their whole data (phase 4.0-D2)"),
      memoryTicks(&stats, "memoryTicks", statistics::units::Tick::get(),
                  "Ticks from ready block to terminal memory response"),
      vrfReadsGranted(&stats, "vrfReadsGranted",
                      statistics::units::Count::get(),
                      "Store word reads granted by local VRF"),
      vrfWritesGranted(&stats, "vrfWritesGranted",
                       statistics::units::Count::get(),
                       "Load word writebacks granted by local VRF"),
      vrfReadBytes(&stats, "vrfReadBytes", statistics::units::Byte::get(),
                   "Store bytes read from VRF words, by owning cluster"),
      vrfWriteBytes(&stats, "vrfWriteBytes", statistics::units::Byte::get(),
                    "Load bytes written to VRF words, by owning cluster"),
      vrfGatherTicks(&stats, "vrfGatherTicks", statistics::units::Tick::get(),
                     "Ticks from store read publication to last response"),
      vrfScatterTicks(&stats, "vrfScatterTicks",
                      statistics::units::Tick::get(),
                      "Ticks from load write publication to last WriteAck"),
      maskedOffBlocks(&stats, "maskedOffBlocks",
                      statistics::units::Count::get(),
                      "Planned blocks without active elements, skipped "
                      "without memory nor VRF accesses"),
      inactiveElements(&stats, "inactiveElements",
                       statistics::units::Count::get(),
                       "Masked-off elements that did not access memory"),
      predicateWaitCycles(&stats, "predicateWaitCycles",
                          statistics::units::Cycle::get(),
                          "Evaluations whose next block waits for the "
                          "predicates of its VRF words"),
      predicateRetries(&stats, "predicateRetries",
                       statistics::units::Count::get(),
                       "Predicate deliveries rejected by a full queue or "
                       "before the task arrived"),
      discardedPredicates(&stats, "discardedPredicates",
                          statistics::units::Count::get(),
                          "Predicates received after a memory fault and "
                          "discarded"),
      cancelledTasks(&stats, "cancelledTasks", statistics::units::Count::get(),
                     "Memory tasks closed without effects after an older "
                     "fault"),
      peakTasks(&stats, "peakTasks", statistics::units::Count::get(),
                "Most memory tasks accepted at once"),
      rangeWaitCycles(&stats, "rangeWaitCycles",
                      statistics::units::Cycle::get(),
                      "Evaluations with a VRF word access held by word "
                      "availability (phase 3.5-B)"),
      bursts(&stats, "bursts", statistics::units::Count::get(),
             "Unit-stride bursts started (phase 4.0-B)"),
      burstBlocks(&stats, "burstBlocks", statistics::units::Count::get(),
                  "Blocks that belong to a burst"),
      beatWaitCycles(&stats, "beatWaitCycles", statistics::units::Cycle::get(),
                     "Evaluations with a load word write held until its "
                     "bytes arrive (phase 4.0-C)"),
      earlyAddressChecks(&stats, "earlyAddressChecks",
                         statistics::units::Count::get(),
                         "Tasks whose pages passed the early address check "
                         "(phase 4.0-A)"),
      earlyAddressCheckFallbacks(&stats, "earlyAddressCheckFallbacks",
                                 statistics::units::Count::get(),
                                 "Tasks whose early address check found a "
                                 "fault and fell back to per-block checks"),
      earlyAddressCheckTicks(&stats, "earlyAddressCheckTicks",
                             statistics::units::Tick::get(),
                             "Ticks from task acceptance to a clean early "
                             "address check, summed over earlyAddressChecks"),
      owner(owner),
      mapper(mapper),
      parameters(parameters),
      sendMemory(std::move(send_memory)),
      queryBoundaries(std::move(query_boundaries)),
      wakeVrf(std::move(wake_vrf)),
      sendCompletion(std::move(send_completion)),
      sendAddressCheck(std::move(send_address_check)),
      sendProbe(std::move(send_probe)),
      sendStoreData(std::move(send_store_data)),
      sendStoreReservation(std::move(send_store_reservation)),
      sendStoreRelease(std::move(send_store_release)),
      availability(availability),
      placement(placement),
      predicateInput(*this),
      progressEvent([this] { evaluate(); }, owner.name() + ".vlsu", false,
                    VpuProgressPriority)
{
    fatal_if(!parameters.activeBlocks || !parameters.maxBlockBytes ||
                 !parameters.vrfInputsPerLane || !parameters.predicateEntries,
             "VLSU requires positive block, byte, VRF input and predicate "
             "limits");
    for (const auto bytes : {parameters.loadBlockBytes,
                             parameters.storeBlockBytes}) {
        fatal_if(bytes && (bytes > parameters.maxBlockBytes || bytes % 8),
                 "Directional VLSU block limits must be multiples of 8 "
                 "within the common limit");
    }
    fatal_if(address_bits != 32 && address_bits != 64,
             "VLSU requires a 32-bit or 64-bit target address width");
    addressMask = address_bits == 64 ? std::numeric_limits<Addr>::max()
                                     : Addr{0xffffffff};
    fatal_if(!sendMemory || !queryBoundaries || !wakeVrf || !sendCompletion ||
                 !sendAddressCheck || !sendProbe || !sendStoreData ||
                 !sendStoreReservation || !sendStoreRelease,
             "VLSU requires memory, boundary, VRF, completion, address "
             "check, probe and store reservation endpoints");

    // Atribución por grupo (fase 3.7-C): la VLSU sigue siendo global y
    // llega al LRF de cada lane por su grupo; aquí sólo se cuenta cuántos
    // bytes del VRF lee o escribe en cada uno.
    vrfReadBytes.init(placement.numClusters());
    vrfWriteBytes.init(placement.numClusters());
    for (ClusterId cluster = 0; cluster < placement.numClusters(); ++cluster) {
        const auto name = "cluster" + std::to_string(cluster);
        vrfReadBytes.subname(cluster, name);
        vrfWriteBytes.subname(cluster, name);
    }

    // Un bloque empieza en un offset múltiplo del elemento, que puede quedar
    // en mitad de una palabra; por eso puede tocar una palabra más.
    const auto word_bytes = mapper.geometry().laneWordBytes;
    const uint32_t max_words = parameters.maxBlockBytes / word_bytes + 2;
    const uint32_t byte_bucket =
        std::max<uint32_t>(1, (parameters.maxBlockBytes + 15) / 16);
    blockBytes.init(0, parameters.maxBlockBytes, byte_bucket);
    blockVrfAccesses.init(1, max_words, 1);
}

AraVLSU::~AraVLSU()
{
    // Destruir el módulo no sustituye drain: pueden quedar respuestas que
    // todavía lo referencien, aunque ahora no haya un evento programado.
    panic_if(!isIdle(), "Destroying VLSU before its work has drained");
}

void
AraVLSU::validateTask(const MemoryTask &task) const
{
    // El sequencer entrega una operación ya admitida. Una incoherencia aquí
    // es un error interno del protocolo, no una excepción del programa RVV.
    const auto &unit = task.task;
    const auto &config = task.config;
    const auto &memory = task.memory;
    panic_if(!unit.valid() || unit.unit != VectorUnitClass::Vlsu,
             "Invalid memory task identity or unit");
    panic_if(!VectorSupport::supportsConfiguration(config) ||
                 !unit.elements.fitsWithin(config.vstart, config.vl),
             "Invalid memory task configuration or active elements");
    panic_if(!VectorSupport::supportsMemory(memory, config.sewBits),
             "Unsupported operation in an admitted memory task");
    panic_if(task.checkAvailability && !availability.enabled(),
             "Memory task needs word availability that does not exist");
    panic_if(VectorSupport::elementBytes(memory.elementWidthBits) >
                 parameters.maxBlockBytes,
             "Memory element exceeds the configured block byte limit");
    panic_if(task.requestorId == Request::invldRequestorId,
             "Memory task has no requestor identity");

    // Comprobar en 64 bits antes de usar rangos de bytes de 32 bits evita
    // aceptar un rango truncado al multiplicar por el tamaño de elemento.
    const auto element_bytes =
        VectorSupport::elementBytes(memory.elementWidthBits);
    const uint64_t offset =
        uint64_t{unit.elements.firstElement} * element_bytes;
    const uint64_t size = uint64_t{unit.elements.elementCount} * element_bytes;
    const uint64_t end = offset + size;
    panic_if(end > std::numeric_limits<uint32_t>::max() ||
                 task.dataRange.offset != offset ||
                 task.dataRange.size != size,
             "Memory byte range does not match its elements");
    // LMUL fraccionario usa un registro contenedor, pero sólo permite
    // acceder a su fracción inicial. regCount no expresa esa capacidad.
    const auto capacity =
        VectorSupport::groupBytes(mapper.geometry().vlenBytes, config.lmul);
    const auto registers = VectorSupport::groupRegisterCount(config.lmul);
    panic_if(uint64_t{config.vl} * element_bytes > capacity ||
                 end > capacity || !memory.dataReg.naturallyAligned() ||
                 memory.dataReg.regCount != registers,
             "Memory task exceeds its architectural register group");
}

TransferResult
AraVLSU::acceptTask(const MemoryTask &task)
{
    // Retry no reserva recursos ni conserva referencias a la tarea recibida.
    if (tasks.size() >= parameters.taskEntries) {
        ++stats.retries;
        return TransferResult::Retry;
    }
    validateTask(task);
    for (const auto &state : tasks) {
        panic_if(state.task.task.key == task.task.key,
                 "Duplicate memory task in the VLSU");
    }
    // Cargas y stores conviven (fase 3.4-C). El orden entre sus accesos
    // que se solapan en memoria lo impone el backend con las direcciones
    // físicas; las dependencias de registros, el scoreboard del sequencer.
    // Las fronteras pertenecen al contexto y no cambian durante la tarea:
    // se consultan una vez, antes de formar el primer bloque.
    const auto boundaries = queryBoundaries(task.task.key.command.contextId);
    panic_if(!boundaries.valid(), "VLSU received invalid memory boundaries");
    tasks.emplace_back();
    if (tasks.size() > peakTasks.value()) {
        peakTasks = tasks.size();
    }
    auto &state = tasks.back();
    state.task = task;
    const auto direction_limit = task.memory.direction == MemoryDirection::Load
        ? parameters.loadBlockBytes : parameters.storeBlockBytes;
    state.limits = {direction_limit ? direction_limit
                                    : parameters.maxBlockBytes,
                    boundaries, addressMask};
    state.elementBytes =
        VectorSupport::elementBytes(task.memory.elementWidthBits);
    if (task.memory.direction == MemoryDirection::Load) {
        ++loadTasks;
    } else {
        ++storeTasks;
    }
    stats.accept(task.task.elements.elementCount, task.dataRange.size);
    state.nextElement = task.task.elements.firstElement;
    // MaskUnit envía un predicado por palabra del grupo de datos, con el
    // mismo corte del mapper que usa aquí.
    if (task.config.masked) {
        const auto words = mapper.map(task.memory.dataReg, task.dataRange,
                                      ByteEnable(task.dataRange.size, 1));
        state.predicateWords = static_cast<uint32_t>(words.size());
    }
    // Cancelada por el sequencer tras un fault anterior, o aceptada
    // mientras otra tarea de la VLSU tiene un fault sin cerrar: no tendrá
    // efectos. Sólo recibe y descarta sus predicados.
    const bool older_fault =
        std::any_of(tasks.begin(), std::prev(tasks.end()),
                    [](const TaskState &older) { return older.fault; });
    if (task.cancelled || older_fault) {
        state.cancelled = true;
    }
    // Fase 4.0-A: comprobar ya todas las páginas del acceso. Una tarea
    // cancelada no accede a memoria y no la necesita.
    if (parameters.earlyAddressCheck && !state.cancelled &&
        std::holds_alternative<UnitStrideAddress>(task.memory.addressing)) {
        state.probePending = true;
        state.probeSince = curTick();
        sendProbe(makeProbe(state));
    }
    wakeup();
    return TransferResult::Accepted;
}

AddressProbe
AraVLSU::makeProbe(const TaskState &state) const
{
    const auto &task = state.task;
    AddressProbe probe;
    probe.taskKey = task.task.key;
    probe.direction = task.memory.direction;
    probe.pc = task.pc;
    probe.requestorId = task.requestorId;
    // Mismas direcciones que planMemoryBlock: base + índice * tamaño, con
    // el ancho del objetivo y sin desplazar la base por vstart. Un tramo
    // termina en la frontera de página o al final del espacio.
    const Addr page_bytes = state.limits.boundaries.pageBytes;
    const auto &elements = task.task.elements;
    Addr address = (task.memory.base +
                    Addr{elements.firstElement} * state.elementBytes) &
                   addressMask;
    uint64_t remaining = uint64_t{elements.elementCount} * state.elementBytes;
    while (remaining) {
        uint64_t bytes =
            std::min<uint64_t>(remaining, page_bytes - address % page_bytes);
        if (addressMask - address < bytes - 1) {
            bytes = addressMask - address + 1;
        }
        probe.pages.push_back({address, static_cast<uint32_t>(bytes)});
        remaining -= bytes;
        address = (address + bytes) & addressMask;
    }
    return probe;
}

void
AraVLSU::recvProbe(const TaskKey &task, bool clean)
{
    auto *state = findTask(task.command);
    // La tarea no termina con su prueba pendiente.
    panic_if(!state || state->task.task.key != task || !state->probePending,
             "Early address check result for an unknown VLSU task");
    state->probePending = false;
    state->probeClean = clean;
    if (clean) {
        ++earlyAddressChecks;
        earlyAddressCheckTicks += curTick() - state->probeSince;
    } else {
        ++earlyAddressCheckFallbacks;
    }
    wakeup();
}

AraVLSU::TaskState *
AraVLSU::findTask(CommandKey command)
{
    for (auto &state : tasks) {
        if (state.task.task.key.command == command) {
            return &state;
        }
    }
    return nullptr;
}

std::size_t
AraVLSU::blocksInFlight() const
{
    std::size_t count = 0;
    for (const auto &state : tasks) {
        count += state.blocks.size();
    }
    return count;
}

std::size_t
AraVLSU::predicatesInUse() const
{
    std::size_t count = 0;
    for (const auto &state : tasks) {
        count += state.predicates.size() + state.predicatesReserved;
    }
    return count;
}

InterconnectReceiver &
AraVLSU::predicateReceiver()
{
    return predicateInput;
}

bool
AraVLSU::PredicateInput::reserveReception(TransferKey key, TransferKind kind,
                                          uint32_t bytes)
{
    panic_if(!bytes, "Empty VLSU predicate");
    return vlsu.reservePredicate(key, kind);
}

void
AraVLSU::PredicateInput::receive(const InterconnectPacket &packet)
{
    vlsu.receivePredicate(packet);
}

bool
AraVLSU::reservePredicate(const TransferKey &key, TransferKind kind)
{
    panic_if(kind != TransferKind::Predicate || !key.valid(),
             "VLSU predicate input got another transfer class");
    // MaskUnit recibe su tarea antes: la carga o el store pueden no haber
    // llegado todavía. Sin tarea de ese comando no se reserva nada.
    auto *found = findTask(key.task.command);
    if (!found) {
        ++predicateRetries;
        return false;
    }
    auto &state = *found;
    panic_if(!state.task.config.masked ||
                 key.transferId !=
                     state.predicatesReceived + state.predicatesReserved ||
                 key.transferId >= state.predicateWords,
             "VLSU predicate out of order or for an unknown word");
    // Tras un fault, o en una tarea cancelada, los predicados se aceptan y
    // se descartan al recibirlos. La capacidad es común a todas las tareas:
    // MaskUnit entrega en orden de comando y la tarea más antigua que
    // planifica ya recibió todos los suyos antes que las siguientes.
    const bool discard = state.fault || state.cancelled;
    if (!discard && predicatesInUse() >= parameters.predicateEntries) {
        ++predicateRetries;
        return false;
    }
    ++state.predicatesReserved;
    return true;
}

void
AraVLSU::receivePredicate(const InterconnectPacket &packet)
{
    auto *found = findTask(packet.key.task.command);
    panic_if(!found || packet.kind != TransferKind::Predicate ||
                 !found->predicatesReserved ||
                 packet.data.size() != packet.sourceRange.size,
             "VLSU predicate delivery without its reservation");
    auto &state = *found;
    --state.predicatesReserved;
    ++state.predicatesReceived;
    if (state.fault || state.cancelled) {
        ++discardedPredicates;
        wakeup();
        return;
    }
    // Un 0/1 por elemento de la palabra: el bit del elemento e es el bit
    // e - 8 * sourceRange.offset de los bytes de v0 recibidos.
    const auto &range = packet.destinationRange;
    const auto eb = state.elementBytes;
    panic_if(range.offset % eb || range.size % eb ||
                 (!state.predicates.empty() &&
                  state.predicates.back().range.end() != range.offset),
             "VLSU predicate words are not contiguous whole elements");
    StoredPredicate stored;
    stored.range = range;
    const uint64_t first_bit = uint64_t{packet.sourceRange.offset} * 8;
    for (uint32_t offset = 0; offset < range.size; offset += eb) {
        const uint64_t element = (range.offset + offset) / eb;
        panic_if(element < first_bit ||
                     (element - first_bit) / 8 >= packet.data.size(),
                 "VLSU predicate does not cover its word elements");
        const uint64_t bit = element - first_bit;
        stored.active.push_back((packet.data[bit / 8] >> (bit % 8)) & 1);
    }
    state.predicates.push_back(std::move(stored));
    wakeup();
}

bool
AraVLSU::predicatesCover(const TaskState &state, uint32_t first_byte,
                         uint32_t end_byte) const
{
    // La cola es contigua y empieza en la palabra de nextElement.
    return !state.predicates.empty() &&
           state.predicates.front().range.offset <= first_byte &&
           state.predicates.back().range.end() >= end_byte;
}

bool
AraVLSU::elementActive(const TaskState &state, uint32_t element) const
{
    const uint64_t byte = uint64_t{element} * state.elementBytes;
    for (const auto &stored : state.predicates) {
        if (byte >= stored.range.offset && byte < stored.range.end()) {
            return stored.active[(byte - stored.range.offset) /
                                 state.elementBytes] != 0;
        }
    }
    panic("VLSU element has no stored predicate");
}

void
AraVLSU::releasePredicates(TaskState &state)
{
    // Una palabra ya no hace falta cuando ningún bloque futuro la toca.
    const uint64_t next_byte =
        uint64_t{state.nextElement} * state.elementBytes;
    while (!state.predicates.empty() &&
           state.predicates.front().range.end() <= next_byte) {
        state.predicates.pop_front();
    }
}

void
AraVLSU::assignBurst(TaskState &state, VectorMemoryRequest &request,
                     bool split_element)
{
    if (!parameters.burstMaxBytes || split_element) {
        state.burst.reset();
        return;
    }
    // ¿Cabe entero en la ráfaga en curso? La resta enmascarada trata la
    // vuelta del espacio de direcciones como fuera de la ráfaga.
    auto &burst = state.burst;
    if (burst) {
        const Addr offset =
            (request.virtualAddress - burst->start) & addressMask;
        if (offset < burst->bytes &&
            burst->bytes - offset >= uint64_t{request.size}) {
            request.burstId = burst->id;
            request.burstFirst = false;
            ++burstBlocks;
            return;
        }
    }
    // Empieza otra: hasta burstMaxBytes, cortada en la página. El bloque
    // cabe, porque no cruza página y burstMaxBytes >= maxBlockBytes.
    panic_if(state.nextBurstId == InvalidBurstId,
             "VLSU exhausted burst identifiers");
    const Addr page_bytes = state.limits.boundaries.pageBytes;
    const uint64_t bytes =
        std::min<uint64_t>(parameters.burstMaxBytes,
                           page_bytes - request.virtualAddress % page_bytes);
    panic_if(bytes < request.size, "VLSU block does not fit its burst");
    burst = TaskState::Burst{request.virtualAddress, bytes,
                             state.nextBurstId++};
    request.burstId = burst->id;
    request.burstFirst = true;
    ++bursts;
    ++burstBlocks;
}

AraVLSU::PrepareResult
AraVLSU::prepareBlock(TaskState &state)
{
    panic_if(blocksInFlight() >= parameters.activeBlocks || state.fault ||
                 state.cancelled ||
                 state.nextElement >= state.task.task.elements.end() ||
                 state.nextRequestId == InvalidRequestId,
             "Invalid VLSU block progress or exhausted request identifiers");
    auto plan = planMemoryBlock(state.task.memory.base, state.elementBytes,
                                state.nextElement,
                                state.task.task.elements.end(), state.limits);

    // Predicación: sólo los elementos activos acceden a memoria y al VRF.
    // Hacen falta los predicados de todas las palabras del bloque.
    std::vector<uint8_t> activity;
    if (state.task.config.masked) {
        const auto eb = state.elementBytes;
        if (!predicatesCover(state, plan.elements.firstElement * eb,
                             plan.elements.end() * eb)) {
            ++predicateWaitCycles;
            return PrepareResult::WaitPredicates;
        }
        std::optional<uint32_t> first_active;
        uint32_t last_active = 0;
        for (auto e = plan.elements.firstElement; e < plan.elements.end();
             ++e) {
            if (elementActive(state, e)) {
                if (!first_active) {
                    first_active = e;
                }
                last_active = e;
            }
        }
        if (!first_active) {
            // Ningún elemento activo: ni paquete, ni traducción, ni VRF.
            ++maskedOffBlocks;
            inactiveElements += plan.elements.elementCount;
            releaseElements(state, state.nextElement, plan.elements.end());
            state.nextElement = plan.elements.end();
            releasePredicates(state);
            return PrepareResult::Skipped;
        }
        // Recortar del primer al último activo. Los inactivos anteriores se
        // saltan; los posteriores se planifican en el bloque siguiente. Un
        // recorte de un bloque válido sigue sin cruzar línea ni página.
        inactiveElements += *first_active - plan.elements.firstElement;
        releaseElements(state, state.nextElement, *first_active);
        const ElementRange trimmed{*first_active,
                                   last_active - *first_active + 1};
        plan.virtualAddress =
            (plan.virtualAddress +
             Addr{*first_active - plan.elements.firstElement} * eb) &
            addressMask;
        plan.elements = trimmed;
        plan.bytes = trimmed.elementCount * eb;
        for (auto e = trimmed.firstElement; e < trimmed.end(); ++e) {
            const bool on = elementActive(state, e);
            if (!on) {
                ++inactiveElements;
            }
            activity.push_back(on);
        }
    }

    BlockState block;
    auto &request = block.request;
    request.taskKey = state.task.task.key;
    request.requestId = state.nextRequestId++;
    request.direction = state.task.memory.direction;
    request.registerRef = state.task.memory.dataReg;
    request.elements = plan.elements;
    request.elementBytes = state.elementBytes;
    // El rango del VRF empieza en firstElement * E: vstart elige el primer
    // índice, pero no desplaza la base del vector ni el grupo de registros.
    request.dataRange =
        ByteRange{plan.elements.firstElement * state.elementBytes, plan.bytes};
    request.virtualAddress = plan.virtualAddress;
    request.size = plan.bytes;
    // Sin predicación todos los bytes están habilitados; con ella, sólo los
    // de elementos activos (el primero y el último lo son siempre).
    request.byteEnable.assign(plan.bytes, 1);
    for (std::size_t i = 0; i < activity.size(); ++i) {
        if (!activity[i]) {
            std::fill_n(request.byteEnable.begin() + i * state.elementBytes,
                        state.elementBytes, uint8_t{0});
        }
    }
    request.pc = state.task.pc;
    request.requestorId = state.task.requestorId;
    block.splitElement = plan.splitElement;
    assignBurst(state, request, plan.splitElement);

    // El mapper es la única autoridad de ubicación. Devuelve una entrada por
    // palabra local, en orden creciente de bytes; cada una se convierte en
    // un acceso con identidad propia. Comprobar que los rangos son contiguos
    // garantiza que cada byte del bloque se cubre exactamente una vez.
    const auto mapping =
        mapper.map(request.registerRef, request.dataRange, request.byteEnable);
    panic_if(mapping.empty() ||
                 mapping.size() >= InvalidVrfAccessId - state.nextAccessId,
             "VLSU block has no VRF mapping or exhausted access identifiers");
    block.firstAccessId = state.nextAccessId;
    uint32_t next_offset = request.dataRange.offset;
    for (const auto &fragment : mapping) {
        panic_if(fragment.originalRange.offset != next_offset ||
                     !fragment.originalRange.valid() ||
                     fragment.laneId >= mapper.geometry().numLanes,
                 "VRF mapping of a VLSU block has gaps or overlaps");
        BlockVrfAccess access;
        access.laneId = fragment.laneId;
        access.word = fragment;
        access.bufferOffset = next_offset - request.dataRange.offset;
        // Una carga sólo escribe en el VRF los bytes activos; un store lee
        // la palabra entera y es la petición la que no escribe inactivos.
        ByteEnable enable(fragment.originalRange.size, 1);
        if (request.direction == MemoryDirection::Load) {
            const auto first =
                request.byteEnable.begin() + access.bufferOffset;
            enable.assign(first, first + fragment.originalRange.size);
        }
        access.access = VrfAccess{
            VrfAccessKey{request.taskKey,
                         VrfRequester{VrfRequesterKind::Vlsu, std::nullopt},
                         state.nextAccessId++},
            request.registerRef, fragment.originalRange, std::move(enable)};
        next_offset = fragment.originalRange.end();
        block.accesses.push_back(std::move(access));
    }
    panic_if(next_offset != request.dataRange.end(),
             "VRF mapping does not cover the whole VLSU block");

    ++blocks;
    if (block.splitElement) {
        ++splitElementBlocks;
    }
    blockBytes.sample(plan.bytes);
    blockVrfAccesses.sample(block.accesses.size());
    block.phaseStart = curTick();

    // Reservar el buffer del bloque antes de cualquier acceso. Una carga lo
    // recibe del backend; un store lo llena con las lecturas del VRF y no
    // se envía a memoria hasta tenerlo completo.
    if (request.direction == MemoryDirection::Load) {
        block.phase = Phase::SendMemory;
    } else {
        request.storeData.assign(plan.bytes, 0);
        block.phase = Phase::PublishReads;
        // Fase 4.0-E: ningún acceso posterior que se solape lo adelanta
        // mientras reúne su dato.
        sendStoreReservation(request);
    }
    // El siguiente bloque empieza tras éste aunque aún no haya terminado:
    // los bloques de una tarea son disjuntos.
    state.nextElement = request.elements.end();
    releasePredicates(state);
    state.blocks.push_back(std::move(block));
    return PrepareResult::Ready;
}

void
AraVLSU::releaseElements(const TaskState &state, uint32_t first, uint32_t end)
{
    if (!state.task.checkAvailability || first >= end) {
        return;
    }
    const auto eb = state.elementBytes;
    const ByteRange range{first * eb, (end - first) * eb};
    const auto command = state.task.task.key.command;
    for (const auto &word : mapper.map(state.task.memory.dataReg, range,
                                       ByteEnable(range.size, 1))) {
        availability.releaseMemory(command, word);
    }
}

bool
AraVLSU::accessAllowed(const TaskState &state,
                       const BlockVrfAccess &access) const
{
    // Entrega por beats (fase 4.0-C): los bytes de la palabra aún no han
    // llegado de memoria.
    if (access.dataReadyAt > curTick()) {
        return false;
    }
    if (!state.task.checkAvailability) {
        return true;
    }
    // Chaining hacia stores: la lectura espera las escrituras anteriores
    // de sus bytes. WAR/WAW de una carga: la escritura espera también las
    // lecturas anteriores (fase 3.5-B).
    const auto &slice = availability.sliceFor(access.word);
    const auto command = state.task.task.key.command;
    if (std::holds_alternative<VrfWriteRequest>(*access.request)) {
        return slice.writable(command, access.word);
    }
    return slice.readable(command, access.word);
}

bool
AraVLSU::hasHeldAccesses(const BlockState &block)
{
    if (block.phase != Phase::GatherReads &&
        block.phase != Phase::ScatterWrites) {
        return false;
    }
    return std::any_of(block.accesses.begin(), block.accesses.end(),
                       [](const BlockVrfAccess &access) {
                           return access.phase == AccessPhase::Idle;
                       });
}

void
AraVLSU::publishAccesses(const TaskState &state, BlockState &block, bool write)
{
    panic_if(block.pendingAccesses || (write && !block.load),
             "VLSU publishes VRF accesses with pending work or no load data");
    // Cada acceso prepara su petición, estable hasta la concesión; se
    // ofrece al LRF cuando la disponibilidad lo permite.
    for (auto &access : block.accesses) {
        panic_if(access.phase != AccessPhase::Idle || access.request,
                 "VLSU word access published more than once");
        if (write) {
            // Copia la palabra local del buffer de carga. LoadData conserva
            // el bloque completo hasta el último WriteAck.
            const auto first = block.load->data.begin() + access.bufferOffset;
            access.request = VrfWriteRequest{
                access.access,
                ByteBuffer(first, first + access.access.range.size)};
        } else {
            access.request = VrfReadRequest{access.access};
        }
    }
    block.pendingAccesses = block.accesses.size();
    block.phaseStart = curTick();
    if (write) {
        block.phase = Phase::ScatterWrites;
    } else {
        block.phase = Phase::GatherReads;
    }
    offerAccesses(state, block);
}

void
AraVLSU::offerAccesses(const TaskState &state, BlockState &block)
{
    // Las ofertas son elegibles desde el siguiente flanco. Cada LRF sólo ve
    // las de su lane, a través de vrfInputsPerLane entradas.
    const Tick eligible_at = vpuClockEdge(owner, Cycles(1));
    std::vector<bool> lanes(mapper.geometry().numLanes, false);
    for (auto &access : block.accesses) {
        if (access.phase != AccessPhase::Idle ||
            !accessAllowed(state, access)) {
            continue;
        }
        access.eligibleAt = eligible_at;
        access.publishedAt = curTick();
        access.phase = AccessPhase::Offered;
        lanes[access.laneId] = true;
    }
    // Wakeup sólo programa arbitraje: ningún LRF responde dentro de él.
    for (LaneId lane_id = 0; lane_id < lanes.size(); ++lane_id) {
        if (lanes[lane_id]) {
            wakeVrf(lane_id);
        }
    }
}

std::optional<VrfOffer>
AraVLSU::peekOffer(LaneId lane_id, uint32_t input) const
{
    // La entrada input muestra el input-ésimo acceso aún no concedido de
    // esta lane, recorriendo tareas y bloques en orden de programa y cada
    // bloque en orden de bytes. Al conceder uno, los siguientes avanzan de
    // entrada; la petición y su dirección en memoria no cambian.
    uint32_t seen = 0;
    for (const auto &state : tasks) {
        for (const auto &block : state.blocks) {
            if (block.phase != Phase::GatherReads &&
                block.phase != Phase::ScatterWrites) {
                continue;
            }
            for (const auto &access : block.accesses) {
                if (access.laneId != lane_id ||
                    access.phase != AccessPhase::Offered) {
                    continue;
                }
                if (seen == input) {
                    panic_if(!access.request,
                             "VLSU offer has no stable request");
                    return VrfOffer{&*access.request, access.eligibleAt,
                                    access.publishedAt};
                }
                ++seen;
            }
        }
    }
    return std::nullopt;
}

VrfRequestPort
AraVLSU::vrfPort(LaneId lane_id, uint32_t input)
{
    panic_if(lane_id >= mapper.geometry().numLanes ||
                 input >= parameters.vrfInputsPerLane,
             "Invalid VLSU VRF port destination or input");
    return {[this, lane_id, input] { return peekOffer(lane_id, input); },
            [this](const VrfAccessKey &key) { recvVrfGrant(key); }};
}

AraVLSU::BlockState &
AraVLSU::blockOfAccess(const VrfAccessKey &key)
{
    auto *state = findTask(key.task.command);
    panic_if(!state || state->task.task.key != key.task,
             "VLSU VRF event without its task");
    // accessId es consecutivo dentro de cada bloque: su rango localiza el
    // bloque y la clave completa detecta respuestas ajenas o duplicadas.
    for (auto &block : state->blocks) {
        if (key.accessId >= block.firstAccessId &&
            key.accessId - block.firstAccessId < block.accesses.size()) {
            return block;
        }
    }
    panic("VLSU VRF event for an access outside the active blocks");
}

AraVLSU::BlockVrfAccess &
AraVLSU::findAccess(BlockState &block, const VrfAccessKey &key,
                    AccessPhase phase)
{
    auto &access = block.accesses[key.accessId - block.firstAccessId];
    panic_if(access.access.key != key || access.phase != phase,
             "VLSU VRF event has wrong identity or access phase");
    return access;
}

void
AraVLSU::recvVrfGrant(const VrfAccessKey &key)
{
    auto &block = blockOfAccess(key);
    auto &access = findAccess(block, key, AccessPhase::Offered);
    panic_if(access.eligibleAt > curTick(), "Early VLSU VRF grant");
    // El LRF ya copió la petición; se conserva hasta la respuesta.
    access.phase = AccessPhase::Granted;
    if (block.phase == Phase::GatherReads) {
        ++vrfReadsGranted;
    } else {
        panic_if(block.phase != Phase::ScatterWrites,
                 "VLSU VRF grant in a phase without offers");
        ++vrfWritesGranted;
    }
}

std::optional<std::size_t>
AraVLSU::planner() const
{
    // Generación de direcciones en orden de programa, como el addrgen de
    // Ara: sólo la tarea más antigua con elementos por planificar forma
    // bloques. Una con fault o cancelada no planifica, ni nada posterior.
    for (std::size_t i = 0; i < tasks.size(); ++i) {
        const auto &state = tasks[i];
        if (state.fault || state.cancelled) {
            return std::nullopt;
        }
        if (state.nextElement < state.task.task.elements.end()) {
            return i;
        }
    }
    return std::nullopt;
}

bool
AraVLSU::canPlan() const
{
    return blocksInFlight() < parameters.activeBlocks && planner().has_value();
}

bool
AraVLSU::canFinish(const TaskState &state) const
{
    // Todos los predicados que MaskUnit debía entregar han llegado (los de
    // una tarea con fault o cancelada se descartan al recibirlos).
    if (state.predicatesReceived != state.predicateWords ||
        state.probePending) {
        return false;
    }
    if (state.cancelled) {
        return state.blocks.empty();
    }
    // Con fault: sólo queda el bloque que falló.
    if (state.fault) {
        return state.blocks.size() == 1 &&
               state.blocks.front().phase == Phase::Faulted;
    }
    return state.blocks.empty() &&
           state.nextElement == state.task.task.elements.end();
}

bool
AraVLSU::addressesReady(const TaskState &state)
{
    if (state.addressesReported || state.fault || state.cancelled) {
        return false;
    }
    // Comprobación anticipada limpia (fase 4.0-A): ningún bloque, planificado
    // o no, puede fallar por traducción.
    if (state.probeClean) {
        return true;
    }
    if (state.nextElement != state.task.task.elements.end()) {
        return false;
    }
    // Los bloques ya cerrados se tradujeron antes de enviarse a memoria.
    return std::all_of(
        state.blocks.begin(), state.blocks.end(),
        [](const BlockState &block) { return block.translated; });
}

bool
AraVLSU::hasReadyWork() const
{
    // En GATHER, SCATTER y WAIT_MEMORY hay operaciones aceptadas: sólo sus
    // respuestas pueden avanzar el bloque. Sondear duplicaría sus efectos.
    for (const auto &state : tasks) {
        if (canFinish(state) || addressesReady(state)) {
            return true;
        }
        for (const auto &block : state.blocks) {
            switch (block.phase) {
                case Phase::PublishReads:
                case Phase::SendMemory:
                case Phase::PublishWrites:
                case Phase::NextBlock:
                case Phase::Discard:
                    return true;
                default:
                    break;
            }
            // Un acceso retenido por la disponibilidad se reevalúa cada
            // ciclo hasta que su palabra queda libre (fase 3.5-B).
            if (hasHeldAccesses(block) || earlySendReady(block)) {
                return true;
            }
        }
    }
    return canPlan();
}

void
AraVLSU::wakeup()
{
    // Incluso una respuesta inmediata continúa en el siguiente ciclo.
    if (hasReadyWork() && !progressEvent.scheduled()) {
        owner.schedule(progressEvent, vpuClockEdge(owner, Cycles(1)));
    }
}

void
AraVLSU::handleMemoryTransfer(BlockState &block, TransferResult result)
{
    switch (result) {
        case TransferResult::Accepted:
            ++memoryRequests;
            // Una respuesta síncrona puede haber avanzado ya la fase.
            // No restaurar WAIT ni sobrescribir el estado de esa respuesta.
            break;
        case TransferResult::Retry:
            ++memoryRetries;
            // El backend rechazó la entrega: se conserva el mismo descriptor
            // y buffer. Responder y rechazar a la vez rompe el contrato.
            panic_if(block.phase != Phase::WaitMemory,
                     "Memory responded to a VLSU block it rejected");
            block.phase = Phase::SendMemory;
            break;
        default:
            panic("Invalid VLSU transfer result");
    }
}

bool
AraVLSU::stepBlock(const TaskState &state, BlockState &block)
{
    // Una transición por bloque y evento, como el recorrido del hito 2.
    switch (block.phase) {
        case Phase::PublishReads:
            publishAccesses(state, block, false);
            return true;
        case Phase::SendMemory:
            block.phase = Phase::WaitMemory;
            handleMemoryTransfer(block, sendMemory(block.request));
            // Tras un Retry, los bloques posteriores esperan: el backend
            // debe recibirlos en orden de elementos.
            return block.phase != Phase::SendMemory;
        case Phase::PublishWrites:
            publishAccesses(state, block, true);
            return true;
        case Phase::GatherReads:
        case Phase::ScatterWrites:
            // Ofrecer los accesos que estaban retenidos y ya pueden.
            if (hasHeldAccesses(block)) {
                offerAccesses(state, block);
            }
            // Fase 4.0-D2: enviar el store con su primer beat. Tras un
            // Retry, los bloques posteriores esperan, como en SendMemory.
            if (earlySendReady(block)) {
                sendEarly(block);
                return block.earlySent;
            }
            return true;
        default:
            return true;
    }
}

void
AraVLSU::evaluate()
{
    // La capacidad se mide al empezar el evento: un bloque que se cierra
    // en este evento deja su sitio al siguiente a partir del próximo, como
    // en el recorrido del hito 2 (cerrar y preparar en eventos distintos).
    const bool plan = canPlan();

    // Avanzar cada bloque, en orden de programa. Se cierran los terminados
    // y se eliminan los descartados tras un fault. Tras un Retry del
    // backend no se entrega ningún bloque posterior en este evento: el
    // backend los traduce en el orden en que los recibe.
    bool send_allowed = true;
    for (auto &state : tasks) {
        for (auto it = state.blocks.begin(); it != state.blocks.end();) {
            auto &block = *it;
            if (block.phase == Phase::NextBlock) {
                closeBlock(block);
                it = state.blocks.erase(it);
                continue;
            }
            if (block.phase == Phase::Discard) {
                // Fase 4.0-E: sin efecto si el backend ya lo aceptó.
                if (block.request.direction == MemoryDirection::Store) {
                    sendStoreRelease(block.request.taskKey,
                                     block.request.requestId);
                }
                it = state.blocks.erase(it);
                continue;
            }
            const bool sends =
                block.phase == Phase::SendMemory || earlySendReady(block);
            if (!sends || send_allowed) {
                send_allowed = stepBlock(state, block) && send_allowed;
            }
            ++it;
        }
    }
    // Estadística (O6): evaluaciones con algún acceso aún retenido.
    const bool held =
        std::any_of(tasks.begin(), tasks.end(), [](const TaskState &state) {
            return std::any_of(state.blocks.begin(), state.blocks.end(),
                               hasHeldAccesses);
        });
    // Fase 4.0-C: retenidos sólo porque sus bytes aún no han llegado.
    const bool beat_held =
        std::any_of(tasks.begin(), tasks.end(), [](const TaskState &state) {
            return std::any_of(
                state.blocks.begin(), state.blocks.end(),
                [](const BlockState &block) {
                    return hasHeldAccesses(block) &&
                           std::any_of(block.accesses.begin(),
                                       block.accesses.end(),
                                       [](const BlockVrfAccess &access) {
                                           return access.phase ==
                                                      AccessPhase::Idle &&
                                                  access.dataReadyAt >
                                                      curTick();
                                       });
                });
        });
    if (beat_held) {
        ++beatWaitCycles;
    }
    if (held && !beat_held) {
        ++rangeWaitCycles;
    }

    // Informar de las tareas cuyas direcciones ya no pueden fallar (fase
    // 3.5-A), antes que de cualquier finalización: una tarea que termina
    // en este evento informa primero de su comprobación.
    std::vector<CommandKey> checked;
    for (auto &state : tasks) {
        if (addressesReady(state)) {
            state.addressesReported = true;
            checked.push_back(state.task.task.key.command);
        }
    }

    // Cerrar las tareas terminadas, en cualquier orden: una carga puede
    // terminar antes que otra anterior cuyos bloques ya no pueden fallar.
    // Se sacan primero y se notifican después, porque un callback puede
    // entregar otra tarea.
    std::vector<UnitCompletion> completions;
    for (auto it = tasks.begin(); it != tasks.end();) {
        if (!canFinish(*it)) {
            ++it;
            continue;
        }
        completions.push_back(finish(*it));
        it = tasks.erase(it);
    }
    if (completions.empty() && plan) {
        if (const auto index = planner(); index && canPlan()) {
            // Sin activos, el bloque se salta; la tarea se cerrará en la
            // próxima evaluación si era su último tramo.
            prepareBlock(tasks[*index]);
        }
    }
    for (const auto &command : checked) {
        sendAddressCheck(command);
    }
    for (const auto &completion : completions) {
        sendCompletion(completion);
    }
    wakeup();
}

void
AraVLSU::recvTranslated(const TaskKey &task, RequestId request_id)
{
    auto *state = findTask(task.command);
    panic_if(!state || state->task.task.key != task,
             "Translation notice for an unknown VLSU task");
    auto found = std::find_if(state->blocks.begin(), state->blocks.end(),
                              [&](const auto &block) {
                                  return block.request.requestId == request_id;
                              });
    // El backend sólo avisa de un bloque aceptado, antes de su respuesta.
    // Un store adelantado (fase 4.0-D2) puede traducirse mientras reúne.
    panic_if(found == state->blocks.end() ||
                 (found->phase != Phase::WaitMemory &&
                  !(found->earlySent &&
                    found->phase == Phase::GatherReads)) ||
                 found->translated,
             "Translation notice with wrong identity or phase");
    found->translated = true;
    wakeup();
}

void
AraVLSU::recvVrfReadResponse(const ReadResponse &response)
{
    auto &block = blockOfAccess(response.key);
    panic_if(block.phase != Phase::GatherReads,
             "Unexpected VLSU VRF read response");
    auto &access = findAccess(block, response.key, AccessPhase::Granted);
    panic_if(response.data.size() != access.access.range.size,
             "VLSU VRF read response has wrong size");
    // La posición procede del acceso, no del orden de llegada. Los bytes se
    // capturan una vez: un retry posterior del backend no relee el VRF.
    std::copy(response.data.begin(), response.data.end(),
              block.request.storeData.begin() + access.bufferOffset);
    vrfReadBytes[placement.clusterOf(access.laneId)] += response.data.size();
    access.request.reset();
    access.phase = AccessPhase::Done;
    --block.pendingAccesses;
    if (!block.pendingAccesses) {
        vrfGatherTicks += curTick() - block.phaseStart;
        block.phaseStart = curTick();
        // Buffer completo: el bloque puede enviarse a memoria, salvo que
        // un fault anterior lo haya cancelado mientras reunía datos. Un
        // store ya enviado (fase 4.0-D2) entrega su dato y espera memoria.
        if (block.earlySent) {
            supplyEarlyData(block);
        } else {
            block.phase =
                block.cancelled ? Phase::Discard : Phase::SendMemory;
        }
        wakeup();
    } else if (parameters.storeBeatBytes) {
        // El primer beat puede estar ya completo.
        wakeup();
    }
}

void
AraVLSU::recvVrfWriteAck(const WriteAck &ack)
{
    auto &block = blockOfAccess(ack.key);
    panic_if(block.phase != Phase::ScatterWrites,
             "Unexpected VLSU VRF write acknowledgement");
    auto &access = findAccess(block, ack.key, AccessPhase::Granted);
    vrfWriteBytes[placement.clusterOf(access.laneId)] +=
        access.access.range.size;
    access.request.reset();
    access.phase = AccessPhase::Done;
    --block.pendingAccesses;
    if (!block.pendingAccesses) {
        // Un WriteAck sólo cierra su palabra; el bloque termina con el último.
        vrfScatterTicks += curTick() - block.phaseStart;
        block.phase = Phase::NextBlock;
        wakeup();
    }
}

void
AraVLSU::recvMemoryResponse(const VectorMemoryResponse &response)
{
    // La asociación se comprueba por clave completa y fase: con varios
    // bloques en vuelo, requestId localiza el bloque, nunca el orden.
    auto *state = findTask(response.taskKey.command);
    panic_if(!state || response.taskKey != state->task.task.key,
             "Unexpected VLSU memory response");
    auto found = std::find_if(
        state->blocks.begin(), state->blocks.end(), [&](const auto &block) {
            return block.request.requestId == response.requestId;
        });
    panic_if(found == state->blocks.end() || found->phase != Phase::WaitMemory,
             "VLSU memory response has wrong identity or phase");
    auto &block = *found;
    const auto &request = block.request;
    memoryTicks += curTick() - block.phaseStart;
    switch (response.status) {
        case MemoryResponseStatus::LoadData:
            panic_if(request.direction != MemoryDirection::Load ||
                         response.data.size() != request.size ||
                         response.fault || block.cancelled,
                     "Invalid load response");
            // Los metadatos de destino proceden de la petición conservada.
            // Todavía falta repartir los bytes y recibir todos los WriteAck.
            block.load = LoadData{request.taskKey,      request.requestId,
                                  request.registerRef,  request.elements,
                                  request.elementBytes, request.dataRange,
                                  response.data};
            // Entrega por beats (fase 4.0-C): cada palabra está disponible
            // cuando llega su último byte, repartiendo cada tramo de forma
            // uniforme entre la llegada del primero y la del último.
            for (auto &access : block.accesses) {
                const uint64_t last =
                    access.bufferOffset + access.access.range.size;
                for (const auto &arrival : response.arrivals) {
                    if (last <= arrival.offset ||
                        last > uint64_t{arrival.offset} + arrival.size) {
                        continue;
                    }
                    const uint64_t span = arrival.end - arrival.start;
                    access.dataReadyAt =
                        arrival.start +
                        divCeil(span * (last - arrival.offset), arrival.size);
                }
            }
            block.phase = Phase::PublishWrites;
            break;
        case MemoryResponseStatus::StoreAck:
            panic_if(request.direction != MemoryDirection::Store ||
                         !response.data.empty() || response.fault ||
                         block.cancelled,
                     "Invalid store acknowledgement");
            block.phase = Phase::NextBlock;
            break;
        case MemoryResponseStatus::Fault:
            // El backend sólo responde Fault cuando ha cerrado sus accesos.
            // El índice es firstElement (véase VectorMemoryRequest); la
            // dirección pertenece al bloque, con la resta enmascarada al
            // ancho del objetivo.
            panic_if(!response.data.empty() || !response.fault ||
                         response.fault->fault == NoFault ||
                         !response.fault->address ||
                         !response.fault->elementIndex ||
                         *response.fault->elementIndex !=
                             request.elements.firstElement ||
                         state->cancelled,
                     "Incomplete or mismatched memory fault");
            // Un error de acceso de un bloque anterior que llega después del
            // fault de uno posterior no puede ser preciso (fase 3.5-C).
            fatal_if(state->fault.has_value(),
                     "Vector memory fault at %#x after a younger fault of "
                     "the same instruction: imprecise, not supported",
                     *response.fault->address);
            panic_if(*response.fault->address > addressMask ||
                         ((*response.fault->address - request.virtualAddress) &
                          addressMask) >= request.size,
                     "Memory fault address is outside the active block");
            state->fault = response.fault;
            // No se escribe una carga fallida ni se planifica otro bloque.
            // El sequencer usará este elementIndex como finalVstart.
            block.phase = Phase::Faulted;
            cancelAfterFault(*state);
            break;
        case MemoryResponseStatus::Cancelled:
            // Posterior a un fault, de esta tarea o de una anterior: el
            // backend no tradujo ni envió nada.
            panic_if(!response.data.empty() || response.fault ||
                         (!state->fault && !state->cancelled),
                     "Cancelled memory response without an older fault");
            block.phase = Phase::Discard;
            break;
        default:
            panic("Invalid memory response status");
    }
    wakeup();
}

void
AraVLSU::cancelAfterFault(TaskState &faulted)
{
    // Los predicados guardados ya no se usan; los que falten se descartarán
    // al llegar.
    faulted.predicates.clear();
    // Los bloques posteriores al que falló no producen más efectos. Los
    // que el backend ya aceptó volverán como Cancelled; los demás se
    // eliminan aquí en cuanto no tengan lecturas del VRF pendientes. Un
    // bloque anterior no puede ser posterior en elementos: se entregan en
    // orden. Tras un error de acceso (fase 3.5-C), los posteriores que ya
    // llegaron a memoria respondieron antes que el fault y terminan: RVV
    // permite que la instrucción que falla actualice elementos posteriores
    // a vstart si reejecutarla desde vstart los sobrescribe.
    bool after = false;
    for (auto &block : faulted.blocks) {
        if (block.phase == Phase::Faulted) {
            after = true;
            continue;
        }
        const bool has_effects = block.phase == Phase::PublishWrites ||
                                 block.phase == Phase::ScatterWrites ||
                                 block.phase == Phase::NextBlock;
        if (after && !has_effects) {
            cancelBlock(block);
        }
    }
    // Las tareas posteriores tampoco (fase 3.4-B): ninguna ha traducido
    // nada, porque el backend traduce en orden y no traduce nada posterior
    // a un fault. Terminan como Cancelled.
    bool younger = false;
    for (auto &state : tasks) {
        if (&state == &faulted) {
            younger = true;
            continue;
        }
        if (!younger || state.cancelled) {
            continue;
        }
        state.cancelled = true;
        state.predicates.clear();
        for (auto &block : state.blocks) {
            cancelBlock(block);
        }
    }
}

void
AraVLSU::cancelBlock(BlockState &block)
{
    panic_if(block.phase == Phase::PublishWrites ||
                 block.phase == Phase::ScatterWrites ||
                 block.phase == Phase::NextBlock,
             "A block after a memory fault already has effects");
    block.cancelled = true;
    if (block.phase == Phase::PublishReads ||
        block.phase == Phase::SendMemory) {
        block.phase = Phase::Discard;
        return;
    }
    if (block.phase == Phase::GatherReads) {
        // Las lecturas retenidas por la disponibilidad (fase 3.5-B) ya no
        // se ofrecen; el bloque espera sólo las concedidas u ofrecidas.
        for (auto &access : block.accesses) {
            if (access.phase == AccessPhase::Idle) {
                access.request.reset();
                access.phase = AccessPhase::Done;
                --block.pendingAccesses;
            }
        }
        if (!block.pendingAccesses) {
            if (block.earlySent) {
                supplyEarlyData(block);
            } else {
                block.phase = Phase::Discard;
            }
        }
    }
}

bool
AraVLSU::earlySendReady(const BlockState &block) const
{
    if (!parameters.storeBeatBytes || block.earlySent || block.cancelled ||
        block.phase != Phase::GatherReads ||
        block.request.direction != MemoryDirection::Store) {
        return false;
    }
    // Todas las palabras con bytes del primer beat, en orden de dirección,
    // ya están reunidas.
    const uint32_t beat =
        std::min(parameters.storeBeatBytes, block.request.size);
    return std::all_of(block.accesses.begin(), block.accesses.end(),
                       [&](const BlockVrfAccess &access) {
                           return access.bufferOffset >= beat ||
                                  access.phase == AccessPhase::Done;
                       });
}

void
AraVLSU::sendEarly(BlockState &block)
{
    auto request = block.request;
    request.storeData.clear();
    request.deferredData = true;
    if (sendMemory(request) == TransferResult::Accepted) {
        block.earlySent = true;
        ++memoryRequests;
        ++earlyStoreRequests;
    } else {
        ++memoryRetries;
    }
}

void
AraVLSU::supplyEarlyData(BlockState &block)
{
    block.phase = Phase::WaitMemory;
    sendStoreData(block.request.taskKey, block.request.requestId,
                  block.request.storeData);
}

void
AraVLSU::closeBlock(const BlockState &block)
{
    // Sólo el último WriteAck o StoreAck llega aquí: ningún efecto del
    // bloque queda pendiente. nextElement ya avanzó al planificarlo.
    panic_if(block.pendingAccesses,
             "Cannot close a VLSU block with pending VRF accesses");
    const auto &request = block.request;
    if (request.direction == MemoryDirection::Load) {
        loadElements += request.elements.elementCount;
        loadBytes += request.size;
    } else {
        storeElements += request.elements.elementCount;
        storeBytes += request.size;
    }
}

UnitCompletion
AraVLSU::finish(TaskState &state)
{
    panic_if(!canFinish(state),
             "Cannot finish a VLSU task with unfinished blocks");
    panic_if(state.predicatesReserved || (!state.fault && !state.cancelled &&
                                          !state.predicates.empty()),
             "Cannot finish a VLSU task with pending predicates");
    auto status = UnitCompletionStatus::Success;
    std::optional<FaultInfo> fault;
    if (state.cancelled) {
        status = UnitCompletionStatus::Cancelled;
        ++cancelledTasks;
    } else if (state.fault) {
        status = UnitCompletionStatus::MemoryFault;
        fault = state.fault;
    }
    // El propietario elimina la tarea antes de notificar: al liberar la
    // capacidad antes del callback se permite admitir otra en él.
    stats.complete(status != UnitCompletionStatus::Success);
    return UnitCompletion{state.task.task.key, status, fault};
}

} // namespace gem5::vector_engine
