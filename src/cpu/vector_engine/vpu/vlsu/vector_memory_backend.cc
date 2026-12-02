// SPDX-License-Identifier: BSD-3-Clause

#include "cpu/vector_engine/vpu/vlsu/vector_memory_backend.hh"

#include <algorithm>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

#include "base/intmath.hh"
#include "base/logging.hh"
#include "cpu/thread_context.hh"
#include "cpu/vector_engine/common/vector_support.hh"
#include "mem/page_table.hh"
#include "sim/full_system.hh"
#include "sim/process.hh"
#include "sim/system.hh"

namespace gem5::vector_engine
{

VectorMemoryBackend::MemoryPort::MemoryPort(VectorMemoryBackend &backend,
                                            const std::string &name)
    : RequestPort(name), backend(backend)
{}

bool
VectorMemoryBackend::MemoryPort::recvTimingResp(PacketPtr packet)
{
    return backend.recvTimingResp(packet);
}

void
VectorMemoryBackend::MemoryPort::recvReqRetry()
{
    backend.recvReqRetry();
}

VectorMemoryBackend::FragmentState::FragmentState(VectorMemoryBackend &backend,
                                                  std::size_t index,
                                                  uint32_t offset,
                                                  RequestPtr request)
    : backend(backend),
      index(index),
      offset(offset),
      request(std::move(request))
{}

void
VectorMemoryBackend::FragmentState::markDelayed()
{
    // La MMU retiene este callback. No se reintenta la traducción: finish()
    // notificará su resultado cuando esté disponible.
    panic_if(phase != Phase::Translating,
             "Delayed translation without a pending VLSU fragment");
}

void
VectorMemoryBackend::FragmentState::finish(const Fault &fault,
                                           const RequestPtr &request,
                                           ThreadContext *context,
                                           BaseMMU::Mode mode)
{
    backend.finishTranslation(*this, fault, request, context, mode);
}

VectorMemoryBackend::ProbeState::ProbeState(VectorMemoryBackend &backend,
                                            const AddressProbe &probe,
                                            ThreadContext *context)
    : backend(backend), probe(probe), context(context)
{}

void
VectorMemoryBackend::ProbeState::markDelayed()
{
    panic_if(!translating, "Delayed translation without a pending probe");
}

void
VectorMemoryBackend::ProbeState::finish(const Fault &fault,
                                        const RequestPtr &request,
                                        ThreadContext *context,
                                        BaseMMU::Mode mode)
{
    backend.finishProbe(*this, fault, request, context, mode);
}

VectorMemoryBackend::VectorMemoryBackend(
    ClockedObject &owner, const MemoryBackendParameters &parameters,
    ContextResolver resolve_context, AccessFaultFactory access_fault,
    ResponseSender send_response, TranslationNotifier notify_translated,
    ProbeNotifier notify_probe)
    : stats(&owner, "memory", "logical memory requests"),
      loads(&stats, "loads", statistics::units::Count::get(),
            "Accepted logical load requests"),
      stores(&stats, "stores", statistics::units::Count::get(),
             "Accepted logical store requests"),
      fragmentsCreated(&stats, "fragmentsCreated",
                       statistics::units::Count::get(),
                       "Physical fragments created before translation"),
      fragmentedRequests(&stats, "fragmentedRequests",
                         statistics::units::Count::get(),
                         "Logical requests split across line or page"),
      translations(&stats, "translations", statistics::units::Count::get(),
                   "Physical fragment translation requests started"),
      translationFaults(&stats, "translationFaults",
                        statistics::units::Count::get(),
                        "Physical fragment translations reporting fault"),
      accessFaults(&stats, "accessFaults", statistics::units::Count::get(),
                   "Physical packet responses reporting access error"),
      sendAttempts(&stats, "sendAttempts", statistics::units::Count::get(),
                   "Physical sendTimingReq attempts including retries"),
      packetsSent(&stats, "packetsSent", statistics::units::Count::get(),
                  "Physical packets accepted by timing port"),
      packetBytes(&stats, "packetBytes", statistics::units::Byte::get(),
                  "Bytes in packets accepted by timing port"),
      packetResponses(&stats, "packetResponses",
                      statistics::units::Count::get(),
                      "Physical packet responses including errors"),
      portRetries(&stats, "portRetries", statistics::units::Count::get(),
                  "Physical sendTimingReq attempts rejected by port"),
      retryNotifications(&stats, "retryNotifications",
                         statistics::units::Count::get(),
                         "recvReqRetry notifications received"),
      cancelledRequests(&stats, "cancelledRequests",
                        statistics::units::Count::get(),
                        "Logical requests younger than a fault, closed "
                        "without effects"),
      peakPacketsInFlight(&stats, "peakPacketsInFlight",
                          statistics::units::Count::get(),
                          "Most physical packets in flight at once"),
      peakTransactions(&stats, "peakTransactions",
                       statistics::units::Count::get(),
                       "Most logical requests accepted at once"),
      orderWaits(&stats, "orderWaits", statistics::units::Count::get(),
                 "Translated fragments held because an older pending "
                 "access overlaps them and one of both is a store"),
      orderWaitTicks(&stats, "orderWaitTicks", statistics::units::Tick::get(),
                     "Ticks fragments waited for older overlapping "
                     "accesses, from the first evaluation that held them"),
      sharedTranslations(&stats, "sharedTranslations",
                         statistics::units::Count::get(),
                         "Blocks that reused the translation of their burst "
                         "(phase 4.0-B)"),
      burstFallbackTranslations(&stats, "burstFallbackTranslations",
                                statistics::units::Count::get(),
                                "Burst blocks translated with the MMU "
                                "because their burst was unknown"),
      burstLimitWaits(&stats, "burstLimitWaits",
                      statistics::units::Count::get(),
                      "Evaluations whose next packet of a new burst waited "
                      "for maxOutstandingBursts"),
      peakBurstsInFlight(&stats, "peakBurstsInFlight",
                         statistics::units::Count::get(),
                         "Most bursts with packets in flight at once"),
      deferredStores(&stats, "deferredStores",
                     statistics::units::Count::get(),
                     "Store blocks accepted with their first beat, before "
                     "their data (phase 4.0-D2)"),
      deferredPackets(&stats, "deferredPackets",
                      statistics::units::Count::get(),
                      "Store packets sent without data, with all byte "
                      "enables off (phase 4.0-D2)"),
      storeBeatLagTicks(&stats, "storeBeatLagTicks",
                        statistics::units::Tick::get(),
                        "Ticks a deferred store's last beat came after the "
                        "end of its reserved transfer (phase 4.0-D2)"),
      probeRequests(&stats, "probeRequests", statistics::units::Count::get(),
                    "Early address checks of whole tasks (phase 4.0-A)"),
      probeTranslations(&stats, "probeTranslations",
                        statistics::units::Count::get(),
                        "Page translations started by early address checks"),
      probeFaults(&stats, "probeFaults", statistics::units::Count::get(),
                  "Early address checks that found a translation fault; "
                  "the task falls back to per-block checks"),
      reservationRetries(&stats, "reservationRetries",
                         statistics::units::Count::get(),
                         "Requests rejected because they may overlap an "
                         "older store block still gathering its data "
                         "(phase 4.0-E)"),
      owner(owner),
      parameters(parameters),
      resolveContext(std::move(resolve_context)),
      accessFault(std::move(access_fault)),
      sendResponse(std::move(send_response)),
      notifyTranslated(std::move(notify_translated)),
      notifyProbe(std::move(notify_probe)),
      port(*this, owner.name() + ".vector_memory"),
      progressEvent([this] { evaluate(); }, owner.name() + ".vector_memory")
{
    const auto address_bits = parameters.addressBits;
    fatal_if(!parameters.maxOutstandingPackets ||
                 !parameters.transactionEntries,
             "Vector memory requires positive packet and request limits");
    fatal_if(FullSystem, "Vector memory backend only supports SE mode");
    fatal_if(address_bits != 32 && address_bits != 64,
             "Vector memory requires a 32-bit or 64-bit address width");
    addressMask = address_bits == 64 ? std::numeric_limits<Addr>::max()
                                     : Addr{0xffffffff};
    fatal_if(!resolveContext || !accessFault || !sendResponse ||
                 !notifyTranslated || !notifyProbe,
             "Vector memory requires context, fault, response, "
             "translation and probe callbacks");
}

VectorMemoryBackend::~VectorMemoryBackend()
{
    // Un paquete aceptado pertenece al camino de memoria. Destruir aquí su
    // estado de retorno dejaría referencias inválidas en una respuesta futura.
    panic_if(!isIdle(), "Destroying vector memory before its work drained");
}

MemoryBoundaries
VectorMemoryBackend::contextBoundaries(ThreadContext &context) const
{
    const Addr line = context.getSystemPtr()->cacheLineSize();
    const MemoryBoundaries result{
        line, context.getProcessPtr()->pTable->pageSize(),
        parameters.packetBytes ? Addr{parameters.packetBytes} : line};
    fatal_if(!result.valid(),
             "Vector memory requires power-of-two cache line and page sizes "
             "and a power-of-two packet size between the line and the page");
    return result;
}

MemoryBoundaries
VectorMemoryBackend::boundaries(ContextID context_id) const
{
    auto *context = resolveContext(context_id);
    panic_if(!context || context->contextId() != context_id ||
                 !context->getProcessPtr() || !context->getSystemPtr(),
             "Vector memory boundaries have no matching SE context");
    return contextBoundaries(*context);
}

void
VectorMemoryBackend::validateRequest(const VectorMemoryRequest &request) const
{
    // Son invariantes de mensajes internos, no fallos de traducción/acceso.
    // El rango y los buffers describen elementos enteros; uno solo puede
    // necesitar varios paquetes físicos si cruza una línea o una página.
    panic_if(!request.taskKey.valid() ||
                 request.requestId == InvalidRequestId ||
                 request.requestorId == Request::invldRequestorId,
             "Invalid vector memory request identity");
    panic_if(request.direction != MemoryDirection::Load &&
                 request.direction != MemoryDirection::Store,
             "Invalid vector memory direction");
    panic_if(!request.validBlockShape() ||
                 !VectorSupport::supportsElementBytes(request.elementBytes) ||
                 !request.registerRef.valid() || !request.dataRange.valid() ||
                 request.dataRange.size != request.size ||
                 request.virtualAddress > addressMask ||
                 request.byteEnable.size() != request.size ||
                 std::any_of(request.byteEnable.begin(),
                             request.byteEnable.end(),
                             [](uint8_t enable) { return enable > 1; }) ||
                 !request.byteEnable.front() || !request.byteEnable.back(),
             "Invalid vector memory block descriptor");
    // Sólo un store trae datos de entrada; una carga los recibirá de memoria.
    // Un store diferido (fase 4.0-D2) los entrega después.
    panic_if(request.deferredData &&
                 (request.direction != MemoryDirection::Store ||
                  !parameters.storeBeatBytes),
             "Deferred vector memory data outside a beat store");
    uint32_t store_bytes = 0;
    if (request.direction == MemoryDirection::Store && !request.deferredData) {
        store_bytes = request.size;
    }
    panic_if(request.storeData.size() != store_bytes,
             "Invalid vector memory store buffer");
}

TransferResult
VectorMemoryBackend::acceptRequest(const VectorMemoryRequest &request)
{
    if (transactions.size() >= parameters.transactionEntries) {
        ++stats.retries;
        return TransferResult::Retry;
    }
    validateRequest(request);
    for (const auto &transaction : transactions) {
        panic_if(transaction->request.taskKey == request.taskKey &&
                     transaction->request.requestId == request.requestId,
                 "Duplicate vector memory request identity");
    }
    auto *context = resolveContext(request.taskKey.command.contextId);
    panic_if(!context ||
                 context->contextId() != request.taskKey.command.contextId ||
                 !context->getMMUPtr() || !context->getProcessPtr() ||
                 !context->getSystemPtr(),
             "Vector memory request has no matching SE context");
    fatal_if(!context->getSystemPtr()->isTimingMode() || !port.isConnected(),
             "Vector memory requires a connected timing memory port");
    // Fase 4.0-E: no adelantar a un store anterior que aún reúne su dato.
    if (blockedByReservation(request, *context)) {
        ++reservationRetries;
        return TransferResult::Retry;
    }
    // Reservar el estado y copiar los buffers antes de aceptar. El emisor
    // puede reutilizar sus objetos al volver de esta llamada.
    auto transaction = std::make_unique<TransactionState>();
    transaction->request = request;
    if (request.direction == MemoryDirection::Load) {
        ++loads;
    } else {
        ++stores;
    }
    stats.accept(request.elements.elementCount, request.size);
    transaction->context = context;
    transaction->data = request.direction == MemoryDirection::Store &&
                                !request.deferredData
                            ? request.storeData
                            : ByteBuffer(request.size, 0);
    if (request.deferredData) {
        transaction->awaitingData = true;
        ++deferredStores;
    }
    makeFragments(*transaction);
    if (request.burstId != InvalidBurstId) {
        // Un bloque de ráfaga cabe en un paquete y una página.
        panic_if(transaction->fragments.size() != 1,
                 "A vector burst block needs more than one packet");
        // Decidir ahora, y no al traducir, si comparte la traducción: si el
        // primero de su ráfaga llega después, quedará detrás en la cola de
        // traducción y esperarlo la bloquearía (fase 4.0-E).
        transaction->ownTranslation =
            !request.burstFirst && !burstOf(*transaction);
        if (request.burstFirst) {
            bursts.push_back({request.taskKey, request.burstId,
                              request.virtualAddress, 0, false});
        }
    }
    transactions.push_back(std::move(transaction));
    // Desde aquí lo ordena overlapsOlder, como al resto de transacciones.
    releaseStore(request.taskKey, request.requestId);
    if (transactions.size() > peakTransactions.value()) {
        peakTransactions = transactions.size();
    }
    wakeup();
    return TransferResult::Accepted;
}

void
VectorMemoryBackend::reserveStore(const VectorMemoryRequest &request)
{
    panic_if(request.direction != MemoryDirection::Store ||
                 !request.taskKey.valid() ||
                 request.requestId == InvalidRequestId || !request.size,
             "Invalid vector store reservation");
    for (const auto &reservation : reservations) {
        panic_if(reservation.taskKey == request.taskKey &&
                     reservation.requestId == request.requestId,
                 "Duplicate vector store reservation");
    }
    reservations.push_back({request.taskKey, request.requestId,
                            request.virtualAddress, request.size});
}

void
VectorMemoryBackend::releaseStore(const TaskKey &task, RequestId request_id)
{
    reservations.erase(
        std::remove_if(reservations.begin(), reservations.end(),
                       [&](const StoreReservation &reservation) {
                           return reservation.taskKey == task &&
                                  reservation.requestId == request_id;
                       }),
        reservations.end());
}

bool
VectorMemoryBackend::blockedByReservation(const VectorMemoryRequest &request,
                                          ThreadContext &context) const
{
    using Ranges = std::vector<std::pair<Addr, Addr>>;
    auto *table = context.getProcessPtr()->pTable;
    const Addr page_bytes = table->pageSize();
    // Rangos físicos [inicio, fin) de los bytes; nada si alguna página aún
    // no tiene traducción (cuenta como solape).
    auto physical = [&](Addr address, uint32_t size) -> std::optional<Ranges> {
        Ranges ranges;
        uint64_t offset = 0;
        while (offset < size) {
            const Addr virtual_address = (address + offset) & addressMask;
            const uint64_t bytes =
                std::min<uint64_t>(size - offset,
                                   page_bytes - virtual_address % page_bytes);
            Addr physical_address = 0;
            if (!table->translate(virtual_address, physical_address)) {
                return std::nullopt;
            }
            ranges.emplace_back(physical_address, physical_address + bytes);
            offset += bytes;
        }
        return ranges;
    };
    const auto &command = request.taskKey.command;
    std::optional<std::optional<Ranges>> mine;
    for (const auto &reservation : reservations) {
        // Sólo bloquean las reservas de instrucciones anteriores: los
        // bloques de una misma instrucción son disjuntos.
        const auto &older = reservation.taskKey.command;
        if (older.contextId != command.contextId ||
            older.commandId >= command.commandId) {
            continue;
        }
        if (!mine) {
            mine = physical(request.virtualAddress, request.size);
        }
        const auto theirs =
            physical(reservation.virtualAddress, reservation.size);
        if (!*mine || !theirs) {
            return true;
        }
        for (const auto &[first, end] : **mine) {
            for (const auto &[other_first, other_end] : *theirs) {
                if (first < other_end && other_first < end) {
                    return true;
                }
            }
        }
    }
    return false;
}

void
VectorMemoryBackend::acceptProbe(const AddressProbe &probe)
{
    panic_if(!probe.taskKey.valid() ||
                 probe.requestorId == Request::invldRequestorId ||
                 (probe.direction != MemoryDirection::Load &&
                  probe.direction != MemoryDirection::Store) ||
                 probe.pages.empty(),
             "Invalid early address check");
    for (const auto &other : probes) {
        panic_if(other->probe.taskKey == probe.taskKey,
                 "Duplicate early address check");
    }
    auto *context = resolveContext(probe.taskKey.command.contextId);
    panic_if(!context ||
                 context->contextId() != probe.taskKey.command.contextId ||
                 !context->getMMUPtr() || !context->getProcessPtr() ||
                 !context->getSystemPtr(),
             "Early address check has no matching SE context");
    const Addr page_bytes = contextBoundaries(*context).pageBytes;
    for (const auto &page : probe.pages) {
        panic_if(!page.bytes || page.address > addressMask ||
                     page.address % page_bytes + page.bytes > page_bytes,
                 "Early address check range crosses a page");
    }
    ++probeRequests;
    probes.push_back(std::make_unique<ProbeState>(*this, probe, context));
    wakeup();
}

void
VectorMemoryBackend::supplyStoreData(const TaskKey &task, RequestId request_id,
                                     const ByteBuffer &data)
{
    const auto found =
        std::find_if(transactions.begin(), transactions.end(),
                     [&](const auto &transaction) {
                         return transaction->request.taskKey == task &&
                                transaction->request.requestId == request_id;
                     });
    panic_if(found == transactions.end() || !(*found)->awaitingData ||
                 data.size() != (*found)->request.size,
             "Store data for an unknown or complete vector store");
    auto &transaction = **found;
    transaction.data = data;
    transaction.awaitingData = false;
    transaction.dataAt = curTick();
    // Los fragmentos que salieron sin dato lo reciben ahora; los demás
    // saldrán con él.
    for (auto &fragment : transaction.fragments) {
        if (fragment->deferred) {
            commitDeferred(transaction, *fragment);
        }
    }
    wakeup();
}

void
VectorMemoryBackend::commitDeferred(TransactionState &transaction,
                                    FragmentState &fragment)
{
    // Un fragmento cancelado o con fault antes de enviarse no escribe.
    if (transaction.cancelled || fragment.phase == Phase::Failed) {
        return;
    }
    // Escritura funcional con la máscara original: atraviesa la caché
    // write-through (que actualiza o invalida su copia) hasta memoria.
    const auto size = fragment.request->getSize();
    auto request = std::make_shared<Request>(
        fragment.request->getPaddr(), size, fragment.request->getFlags(),
        fragment.request->requestorId());
    if (!fragment.savedEnable.empty()) {
        request->setByteEnable(fragment.savedEnable);
    }
    Packet packet(request, MemCmd::WriteReq);
    packet.dataStatic(transaction.data.data() + fragment.offset);
    port.sendFunctional(&packet);
    if (fragment.respondedAt) {
        settleDeferred(transaction, fragment);
    }
}

void
VectorMemoryBackend::settleDeferred(TransactionState &transaction,
                                    const FragmentState &fragment)
{
    // El último beat sale un ciclo después del dato; la transferencia
    // reservada acabó tamaño / beat ciclos después del envío. Lo que el
    // beat llegue tarde se suma a la respuesta.
    const Tick period = owner.clockPeriod();
    const Tick transfer =
        divCeil(fragment.request->getSize(), parameters.storeBeatBytes) *
        period;
    const Tick last_beat = transaction.dataAt + period;
    const Tick reserved_end = fragment.sentAt + transfer;
    const Tick lag = last_beat > reserved_end ? last_beat - reserved_end : 0;
    storeBeatLagTicks += lag;
    transaction.completeAt =
        std::max(transaction.completeAt, *fragment.respondedAt + lag);
}

bool
VectorMemoryBackend::storePending(const TransactionState &transaction)
{
    return transaction.awaitingData || transaction.completeAt > curTick();
}

void
VectorMemoryBackend::makeFragments(TransactionState &transaction)
{
    const auto &logical = transaction.request;
    const auto limits = contextBoundaries(*transaction.context);
    const Addr packet_bytes = limits.packetBytes;
    const Addr page_bytes = limits.pageBytes;

    // Crear todos los fragmentos antes de publicar callbacks a la MMU.
    // offset avanza exactamente los bytes cubiertos: no hay huecos ni
    // solapamientos y la identidad lógica original se mantiene intacta.
    uint32_t offset = 0;
    while (offset < logical.size) {
        const Addr address = (logical.virtualAddress + offset) & addressMask;
        // Cortar por la frontera más cercana permite traducir cada página
        // por separado y evita que un paquete atraviese su corte: la línea
        // o, con paquetes de varias líneas (fase 4.0-B), packetBytes.
        const Addr size = std::min({Addr{logical.size - offset},
                                    packet_bytes - address % packet_bytes,
                                    page_bytes - address % page_bytes});
        auto request = std::make_shared<Request>(
            address, size, Request::Flags(0), logical.requestorId, logical.pc,
            logical.taskKey.command.contextId);
        // Predicación (fase 3.2-C): los bytes de elementos inactivos van
        // deshabilitados. Una escritura no los modifica (Packet::writeData);
        // una lectura los devuelve, pero la VLSU no los escribe en el VRF.
        const auto first = logical.byteEnable.begin() + offset;
        if (std::find(first, first + size, 0) != first + size) {
            std::vector<bool> enable(first, first + size);
            request->setByteEnable(enable);
        }
        auto fragment = std::make_unique<FragmentState>(
            *this, transaction.fragments.size(), offset, std::move(request));
        fragment->transaction = &transaction;
        transaction.fragments.push_back(std::move(fragment));
        ++fragmentsCreated;
        offset += size;
    }
    // La VLSU sólo agrupa elementos que caben en un paquete y una página. Si
    // un bloque de varios elementos necesitara dividirse, un fallo en su
    // segundo fragmento dejaría escritos elementos del primero sin poder
    // asociarlos a firstElement: es un error del generador de bloques.
    panic_if(logical.elements.elementCount > 1 &&
                 transaction.fragments.size() != 1,
             "A multi-element vector block crosses a packet or page "
             "boundary");
    if (transaction.fragments.size() > 1) {
        ++fragmentedRequests;
    }
}

BaseMMU::Mode
VectorMemoryBackend::translationMode(const TransactionState &transaction)
{
    return transaction.request.direction == MemoryDirection::Load
               ? BaseMMU::Read
               : BaseMMU::Write;
}

VectorMemoryBackend::TransactionState *
VectorMemoryBackend::nextToTranslate() const
{
    // Una traducción cada vez y en orden de aceptación: nada más joven que
    // una transacción con fault, cancelada o aún traduciendo puede
    // traducirse. Así, al traducir una, las anteriores ya no pueden fallar
    // por traducción.
    for (const auto &transaction : transactions) {
        if (transaction->fault || transaction->cancelled ||
            transaction->pendingTranslations) {
            return nullptr;
        }
        if (transaction->nextTranslation < transaction->fragments.size()) {
            // Reutiliza la traducción de su ráfaga: applySharedTranslations
            // la completa cuando el primer bloque esté traducido.
            return sharesTranslation(*transaction) ? nullptr
                                                   : transaction.get();
        }
    }
    return nullptr;
}

VectorMemoryBackend::BurstTranslation *
VectorMemoryBackend::burstOf(const TransactionState &transaction)
{
    return const_cast<BurstTranslation *>(
        std::as_const(*this).burstOf(transaction));
}

const VectorMemoryBackend::BurstTranslation *
VectorMemoryBackend::burstOf(const TransactionState &transaction) const
{
    const auto &request = transaction.request;
    if (request.burstId == InvalidBurstId) {
        return nullptr;
    }
    for (const auto &burst : bursts) {
        if (burst.taskKey == request.taskKey &&
            burst.burstId == request.burstId) {
            return &burst;
        }
    }
    return nullptr;
}

bool
VectorMemoryBackend::sharesTranslation(
    const TransactionState &transaction) const
{
    return !transaction.request.burstFirst && !transaction.ownTranslation &&
           burstOf(transaction);
}

void
VectorMemoryBackend::applySharedTranslations()
{
    // Mismo orden que nextToTranslate, pero sin MMU: varios bloques pueden
    // quedar traducidos en el mismo evento. Se detiene en el primer bloque
    // que necesita la MMU o cuya ráfaga aún no está traducida.
    for (const auto &transaction : transactions) {
        if (transaction->fault || transaction->cancelled ||
            transaction->pendingTranslations) {
            return;
        }
        if (transaction->nextTranslation == transaction->fragments.size()) {
            continue;
        }
        // Un bloque de una ráfaga desconocida lo traduce la MMU
        // (startTranslation lo cuenta en burstFallbackTranslations).
        const auto *burst = burstOf(*transaction);
        if (!sharesTranslation(*transaction) || !burst->translated) {
            return;
        }
        auto &fragment = *transaction->fragments.front();
        const Addr offset =
            (transaction->request.virtualAddress - burst->virtualBase) &
            addressMask;
        fragment.request->setPaddr(burst->physicalBase + offset);
        fragment.phase = Phase::Ready;
        transaction->nextTranslation = transaction->fragments.size();
        ++sharedTranslations;
        notifyTranslated(transaction->request.taskKey,
                         transaction->request.requestId);
    }
}

bool
VectorMemoryBackend::burstActive(const TransactionState &transaction) const
{
    const auto &request = transaction.request;
    return std::any_of(
        transactions.begin(), transactions.end(), [&](const auto &other) {
            return other->request.burstId == request.burstId &&
                   other->request.taskKey == request.taskKey &&
                   other->sentAny && !finished(*other);
        });
}

std::size_t
VectorMemoryBackend::activeBursts() const
{
    std::size_t count = 0;
    for (auto it = transactions.begin(); it != transactions.end(); ++it) {
        const auto &request = (*it)->request;
        if (request.burstId == InvalidBurstId || !(*it)->sentAny ||
            finished(**it)) {
            continue;
        }
        // Contar cada ráfaga una vez: en su primera transacción activa.
        const bool counted = std::any_of(
            transactions.begin(), it, [&](const auto &other) {
                return other->request.burstId == request.burstId &&
                       other->request.taskKey == request.taskKey &&
                       other->sentAny && !finished(*other);
            });
        count += !counted;
    }
    return count;
}

void
VectorMemoryBackend::forgetBursts()
{
    // La última puede recibir bloques nuevos; las demás sólo hacen falta
    // mientras alguna transacción suya siga aquí.
    for (auto it = bursts.begin(); it != bursts.end();) {
        const bool last = std::next(it) == bursts.end();
        const bool used = std::any_of(
            transactions.begin(), transactions.end(), [&](const auto &t) {
                return t->request.burstId == it->burstId &&
                       t->request.taskKey == it->taskKey;
            });
        it = last || used ? std::next(it) : bursts.erase(it);
    }
}

VectorMemoryBackend::TransactionState *
VectorMemoryBackend::nextToSend() const
{
    // El puerto rechazó un paquete: hasta su aviso no se envía otro, y
    // después se reintenta ese mismo antes que ningún otro.
    if (retryOwed) {
        return nullptr;
    }
    if (retryFragment) {
        if (retryFragment->phase == Phase::Ready) {
            return retryFragment->transaction;
        }
        return nullptr;
    }
    if (packetsInFlight >= parameters.maxOutstandingPackets) {
        return nullptr;
    }
    // En orden: la transacción más antigua con su siguiente fragmento
    // listo y con permiso de orden (fase 3.4-C). Nada más joven que un
    // fault o una cancelación se envía, salvo un bloque de la misma
    // instrucción que ya envió algún paquete: tras un error de acceso
    // (fase 3.5-C) debe terminar antes de responder el fault.
    std::optional<CommandKey> faulted;
    for (const auto &transaction : transactions) {
        if (transaction->cancelled) {
            return nullptr;
        }
        if (faulted) {
            if (transaction->fault || !transaction->sentAny ||
                transaction->request.taskKey.command != *faulted) {
                continue;
            }
        } else if (transaction->fault) {
            faulted = transaction->request.taskKey.command;
            continue;
        }
        const auto *fragment = sendable(*transaction);
        if (fragment && !overlapsOlder(*transaction, *fragment)) {
            // Fase 4.0-B: una ráfaga nueva espera si ya hay
            // maxOutstandingBursts con paquetes en vuelo.
            if (parameters.maxOutstandingBursts &&
                transaction->request.burstId != InvalidBurstId &&
                !burstActive(*transaction) &&
                activeBursts() >= parameters.maxOutstandingBursts) {
                continue;
            }
            return transaction.get();
        }
    }
    return nullptr;
}

VectorMemoryBackend::FragmentState *
VectorMemoryBackend::sendable(const TransactionState &transaction)
{
    // Una transacción sólo envía cuando todos sus fragmentos están
    // traducidos, y de uno en uno.
    const auto &fragments = transaction.fragments;
    if (transaction.packetInFlight || transaction.pendingTranslations ||
        transaction.nextTranslation != fragments.size() ||
        transaction.nextFragment == fragments.size()) {
        return nullptr;
    }
    auto *fragment = fragments[transaction.nextFragment].get();
    if (fragment->phase != Phase::Ready) {
        return nullptr;
    }
    return fragment;
}

bool
VectorMemoryBackend::overlapsOlder(const TransactionState &transaction,
                                   const FragmentState &fragment) const
{
    const bool store = transaction.request.direction == MemoryDirection::Store;
    const Addr first = fragment.request->getPaddr();
    const Addr end = first + fragment.request->getSize();
    for (const auto &older : transactions) {
        if (older.get() == &transaction) {
            return false;
        }
        // Dos cargas no se ordenan entre sí. Una cancelada no envía nada,
        // y una con fault ya no enviará ninguno de sus fragmentos.
        const bool older_store =
            older->request.direction == MemoryDirection::Store;
        if (older->cancelled || older->fault || (!store && !older_store)) {
            continue;
        }
        // Fase 4.0-D2: un store sin su dato escrito sigue pendiente aunque
        // sus paquetes ya hayan respondido.
        const bool pending_store = storePending(*older);
        // Pendiente es todo fragmento sin respuesta: listo, rechazado por
        // el puerto o en vuelo. Los anteriores ya están traducidos, porque
        // la traducción va en orden y éste lo está.
        for (const auto &other : older->fragments) {
            if (other->phase == Phase::Complete && !pending_store) {
                continue;
            }
            panic_if(other->phase == Phase::PendingTranslation ||
                         other->phase == Phase::Translating ||
                         other->phase == Phase::Failed,
                     "Older vector memory fragment not translated");
            const Addr other_first = other->request->getPaddr();
            const Addr other_end = other_first + other->request->getSize();
            if (first < other_end && other_first < end) {
                return true;
            }
        }
    }
    panic("Vector memory fragment outside its transaction list");
}

void
VectorMemoryBackend::recordOrderWaits()
{
    // Sólo estadística (O6): un fragmento listo que no sale por solape con
    // un acceso anterior pendiente. Se cuenta una vez por fragmento y la
    // espera se mide desde la primera evaluación que lo retiene.
    for (const auto &transaction : transactions) {
        if (transaction->fault || transaction->cancelled) {
            return;
        }
        auto *fragment = sendable(*transaction);
        if (!fragment || fragment->orderWaited ||
            !overlapsOlder(*transaction, *fragment)) {
            continue;
        }
        fragment->orderWaited = true;
        fragment->orderWaitSince = curTick();
        ++orderWaits;
    }
}

bool
VectorMemoryBackend::finished(const TransactionState &transaction)
{
    // No puede quedar ninguna traducción ni paquete que la referencie.
    if (transaction.pendingTranslations || transaction.packetInFlight) {
        return false;
    }
    // Fase 4.0-D2: la VLSU sólo recibe la respuesta de un store diferido
    // (también un fault o una cancelación) cuando ya ha entregado el dato.
    if (storePending(transaction)) {
        return false;
    }
    if (transaction.cancelled || transaction.fault) {
        return true;
    }
    return transaction.nextFragment == transaction.fragments.size();
}

bool
VectorMemoryBackend::hasReadyWork() const
{
    // Dormir mientras se espera a la MMU o al puerto. En particular, un
    // paquete rechazado sólo se desbloquea con recvReqRetry; no se sondea
    // memoria cada ciclo.
    for (const auto &transaction : transactions) {
        if (responseReady(*transaction)) {
            return true;
        }
    }
    for (const auto &probe : probes) {
        if (probe->done && !probe->translating) {
            return true;
        }
    }
    // Un bloque cuya ráfaga ya está traducida avanza sin MMU.
    for (const auto &transaction : transactions) {
        if (transaction->fault || transaction->cancelled ||
            transaction->pendingTranslations) {
            break;
        }
        if (transaction->nextTranslation < transaction->fragments.size()) {
            const auto *burst = burstOf(*transaction);
            if (sharesTranslation(*transaction) && burst->translated) {
                return true;
            }
            break;
        }
    }
    return nextProbe() || nextToTranslate() || nextToSend();
}

void
VectorMemoryBackend::wakeup()
{
    if (hasReadyWork()) {
        if (!progressEvent.scheduled()) {
            owner.schedule(progressEvent, owner.clockEdge(Cycles(1)));
        }
        return;
    }
    // Fase 4.0-D2: un store con dato termina en completeAt sin otro aviso.
    std::optional<Tick> next;
    for (const auto &transaction : transactions) {
        if (!transaction->awaitingData &&
            transaction->completeAt > curTick()) {
            next = std::min(next.value_or(MaxTick), transaction->completeAt);
        }
    }
    if (!next) {
        return;
    }
    const Tick period = owner.clockPeriod();
    const Tick when = owner.clockEdge(
        Cycles(std::max<Tick>(1, divCeil(*next - curTick(), period))));
    if (!progressEvent.scheduled()) {
        owner.schedule(progressEvent, when);
    } else if (progressEvent.when() > when) {
        owner.reschedule(progressEvent, when);
    }
}

void
VectorMemoryBackend::evaluate()
{
    // Por evento: respuestas terminales, como mucho una traducción y como
    // mucho un paquete. Una transacción que empieza a traducir no envía en
    // el mismo evento, aunque la MMU responda al instante: con una sola
    // transacción se conserva el recorrido del hito 2.
    respondFinished();
    forgetBursts();
    applySharedTranslations();
    // Las pruebas terminadas ya avisaron; su llamada a la MMU ha retornado.
    probes.erase(std::remove_if(probes.begin(), probes.end(),
                                [](const auto &probe) {
                                    return probe->done && !probe->translating;
                                }),
                 probes.end());
    // La comprobación anticipada (fase 4.0-A) usa la misma traducción por
    // evento y tiene prioridad: adelanta la de toda una tarea.
    TransactionState *translated = nullptr;
    if (auto *probe = nextProbe()) {
        startProbe(*probe);
    } else if ((translated = nextToTranslate())) {
        startTranslation(*translated);
    }
    auto *sender = nextToSend();
    if (sender && sender != translated) {
        sendFragment(*sender, *sender->fragments[sender->nextFragment]);
    } else if (!sender && parameters.maxOutstandingBursts &&
               activeBursts() >= parameters.maxOutstandingBursts) {
        ++burstLimitWaits;
    }
    recordOrderWaits();
    wakeup();
}

void
VectorMemoryBackend::startTranslation(TransactionState &transaction)
{
    // Traducir todos los fragmentos antes del primer envío. Así un fallo de
    // traducción en el segundo fragmento de un elemento dividido no deja
    // escrito el primero. Las cargas siguen el mismo recorrido.
    auto &fragment = *transaction.fragments[transaction.nextTranslation];
    panic_if(fragment.phase != Phase::PendingTranslation,
             "Vector memory fragment translated more than once");
    if (transaction.request.burstId != InvalidBurstId &&
        !transaction.request.burstFirst) {
        ++burstFallbackTranslations;
    }
    // La traducción puede terminar dentro de translateTiming: registrar
    // fase y contador antes de llamar, sin sobrescribirlos al retornar.
    fragment.phase = Phase::Translating;
    ++transaction.pendingTranslations;
    ++translations;
    transaction.context->getMMUPtr()->translateTiming(
        fragment.request, transaction.context, &fragment,
        translationMode(transaction));
    // finishTranslation programa progreso incluso si responde al instante.
}

VectorMemoryBackend::ProbeState *
VectorMemoryBackend::nextProbe() const
{
    // Una traducción de prueba cada vez, en orden de llegada.
    for (const auto &probe : probes) {
        if (probe->translating) {
            return nullptr;
        }
        if (!probe->done) {
            return probe.get();
        }
    }
    return nullptr;
}

void
VectorMemoryBackend::startProbe(ProbeState &probe)
{
    const auto &page = probe.probe.pages[probe.nextPage];
    probe.request = std::make_shared<Request>(
        page.address, page.bytes, Request::Flags(0), probe.probe.requestorId,
        probe.probe.pc, probe.probe.taskKey.command.contextId);
    // Como en startTranslation: la MMU puede responder dentro de la llamada.
    probe.translating = true;
    ++probeTranslations;
    probe.context->getMMUPtr()->translateTiming(
        probe.request, probe.context, &probe,
        probe.probe.direction == MemoryDirection::Load ? BaseMMU::Read
                                                       : BaseMMU::Write);
}

void
VectorMemoryBackend::finishProbe(ProbeState &probe, const Fault &fault,
                                 const RequestPtr &request,
                                 ThreadContext *context, BaseMMU::Mode mode)
{
    const auto expected = probe.probe.direction == MemoryDirection::Load
                              ? BaseMMU::Read
                              : BaseMMU::Write;
    panic_if(!probe.translating || probe.done || probe.request != request ||
                 probe.context != context || mode != expected,
             "Unexpected early address check completion");
    probe.translating = false;
    // El fault no se registra ni se devuelve: la tarea lo encontrará al
    // traducir su bloque. El aviso, como notifyTranslated, sale dentro de
    // la respuesta de la MMU; la VLSU sólo registra el resultado.
    if (fault != NoFault) {
        ++probeFaults;
        probe.done = true;
        notifyProbe(probe.probe.taskKey, false);
    } else if (++probe.nextPage == probe.probe.pages.size()) {
        probe.done = true;
        notifyProbe(probe.probe.taskKey, true);
    }
    wakeup();
}

VectorMemoryBackend::TransactionState &
VectorMemoryBackend::transactionOf(const FragmentState &fragment)
{
    const auto found =
        std::find_if(transactions.begin(), transactions.end(),
                     [&](const auto &transaction) {
                         return transaction.get() == fragment.transaction;
                     });
    panic_if(found == transactions.end() ||
                 fragment.index >= (*found)->fragments.size() ||
                 (*found)->fragments[fragment.index].get() != &fragment,
             "Vector memory fragment without its transaction");
    return **found;
}

void
VectorMemoryBackend::finishTranslation(FragmentState &fragment,
                                       const Fault &fault,
                                       const RequestPtr &request,
                                       ThreadContext *context,
                                       BaseMMU::Mode mode)
{
    auto &transaction = transactionOf(fragment);
    panic_if(fragment.index != transaction.nextTranslation ||
                 fragment.phase != Phase::Translating ||
                 transaction.pendingTranslations != 1 ||
                 fragment.request != request ||
                 transaction.context != context ||
                 mode != translationMode(transaction),
             "Unexpected vector memory translation completion");
    // Este callback registra el resultado. El cierre de la transacción queda
    // para otro evento, cuando la MMU ya no esté ejecutando este método.
    --transaction.pendingTranslations;
    ++transaction.nextTranslation;
    if (transaction.cancelled) {
        // Cancelada mientras traducía: el resultado no se usa.
        fragment.phase = Phase::Complete;
    } else if (fault != NoFault) {
        ++translationFaults;
        recordFault(transaction, fragment, fault);
    } else {
        panic_if(!request->hasPaddr() || request->isLocalAccess(),
                 "SE vector translation must produce a memory address");
        const Addr packet_bytes = contextBoundaries(*context).packetBytes;
        panic_if(request->getSize() >
                     packet_bytes - request->getPaddr() % packet_bytes,
                 "Translated vector fragment crosses a physical packet "
                 "boundary");
        fragment.phase = Phase::Ready;
        // Primer bloque de una ráfaga (fase 4.0-B): los demás reutilizan
        // su traducción, que empieza en su dirección virtual.
        if (transaction.request.burstFirst) {
            if (auto *burst = burstOf(transaction)) {
                burst->physicalBase = request->getPaddr();
                burst->translated = true;
            }
        }
        // Último fragmento traducido sin fault (los anteriores también lo
        // están, porque un fault detiene la traducción): el bloque ya no
        // puede fallar por traducción (fase 3.5-A).
        if (transaction.nextTranslation == transaction.fragments.size()) {
            notifyTranslated(transaction.request.taskKey,
                             transaction.request.requestId);
        }
    }
    wakeup();
}

void
VectorMemoryBackend::sendFragment(TransactionState &transaction,
                                  FragmentState &fragment)
{
    if (!fragment.retryPacket) {
        const bool load =
            transaction.request.direction == MemoryDirection::Load;
        auto *packet = new Packet(fragment.request,
                                  load ? MemCmd::ReadReq : MemCmd::WriteReq);
        // El paquete posee su buffer. Copiar los bytes evita compartir memoria
        // cuya liberación pudiera confundirse con la del buffer lógico. Un
        // store enmascarado (fase 3.2-C) es una escritura con byte enable:
        // gem5 no deja escribir en ella con getPtr, así que se le entrega
        // un buffer propio ya lleno, que el paquete libera al destruirse.
        if (load) {
            packet->allocate();
        } else {
            const auto size = fragment.request->getSize();
            if (transaction.awaitingData) {
                // Fase 4.0-D2: sin dato aún, sale sin escribir nada; el
                // dato se escribirá con su máscara original.
                fragment.deferred = true;
                fragment.savedEnable = fragment.request->getByteEnable();
                fragment.request->setByteEnable(
                    std::vector<bool>(size, false));
                ++deferredPackets;
            }
            auto *bytes = new uint8_t[size];
            std::copy_n(transaction.data.data() + fragment.offset, size,
                        bytes);
            packet->dataDynamic(bytes);
        }
        packet->pushSenderState(new ReturnState(&transaction, fragment.index));
        fragment.retryPacket = packet;
    }

    // Habilitar recepción antes de enviar: una respuesta inmediata puede
    // liberar el paquete dentro de sendTimingReq. El fragmento sigue vivo y
    // su fase permite saber si el callback ya completó la operación.
    PacketPtr packet = fragment.retryPacket;
    fragment.retryPacket = nullptr;
    if (fragment.orderWaitSince) {
        // Ya tiene permiso de orden: termina su espera por solape.
        orderWaitTicks += curTick() - *fragment.orderWaitSince;
        fragment.orderWaitSince.reset();
    }
    if (retryFragment == &fragment) {
        retryFragment = nullptr;
    }
    fragment.phase = Phase::Sending;
    transaction.packetInFlight = true;
    ++packetsInFlight;
    ++sendAttempts;
    const auto packet_size = fragment.request->getSize();
    fragment.sentAt = curTick();
    if (port.sendTimingReq(packet)) {
        ++packetsSent;
        packetBytes += packet_size;
        transaction.sentAny = true;
        if (packetsInFlight > peakPacketsInFlight.value()) {
            peakPacketsInFlight = packetsInFlight;
        }
        if (transaction.request.burstId != InvalidBurstId) {
            const auto active = activeBursts();
            if (active > peakBurstsInFlight.value()) {
                peakBurstsInFlight = active;
            }
        }
        if (fragment.phase == Phase::Sending) {
            fragment.phase = Phase::WaitResponse;
        }
    } else {
        panic_if(fragment.phase != Phase::Sending,
                 "Memory responded to a rejected vector packet");
        // El puerto no adquirió el paquete. Conservar exactamente este objeto
        // y sus datos hasta que recvReqRetry permita un nuevo intento.
        ++portRetries;
        transaction.packetInFlight = false;
        --packetsInFlight;
        fragment.retryPacket = packet;
        fragment.phase = Phase::WaitRetry;
        retryFragment = &fragment;
    }
}

void
VectorMemoryBackend::recvReqRetry()
{
    // Aviso por un paquete ya descartado: sólo vuelve a permitir envíos.
    if (retryOwed) {
        panic_if(retryFragment, "Vector memory owes two retries");
        retryOwed = false;
        ++retryNotifications;
        wakeup();
        return;
    }
    panic_if(!retryFragment || retryFragment->phase != Phase::WaitRetry ||
                 !retryFragment->retryPacket,
             "Vector memory retry without a rejected packet");
    // El aviso autoriza un intento nuevo, no un sondeo periódico. Si vuelve
    // a fallar el envío, se esperará otro aviso con el mismo paquete.
    ++retryNotifications;
    retryFragment->phase = Phase::Ready;
    wakeup();
}

bool
VectorMemoryBackend::recvTimingResp(PacketPtr packet)
{
    panic_if(!packet || !packet->isResponse(),
             "Unexpected vector memory packet response");
    // Recuperar la asociación explícita; no inferirla del orden de llegada.
    // La fase y el RequestPtr también deben coincidir con el acceso pendiente.
    auto *state = dynamic_cast<ReturnState *>(packet->senderState);
    panic_if(!state, "Vector memory response has invalid correlation state");
    const auto found =
        std::find_if(transactions.begin(), transactions.end(),
                     [&](const auto &transaction) {
                         return transaction.get() == state->transaction;
                     });
    panic_if(found == transactions.end() ||
                 state->fragment != (*found)->nextFragment ||
                 state->fragment >= (*found)->fragments.size(),
             "Vector memory response has invalid correlation state");
    auto &transaction = **found;
    auto &fragment = *transaction.fragments[state->fragment];
    panic_if((fragment.phase != Phase::Sending &&
              fragment.phase != Phase::WaitResponse) ||
                 !transaction.packetInFlight ||
                 packet->req != fragment.request ||
                 packet->getSize() != fragment.request->getSize(),
             "Duplicate or mismatched vector memory packet response");

    ++packetResponses;
    transaction.packetInFlight = false;
    --packetsInFlight;
    if (packet->isError()) {
        ++accessFaults;
        checkPreciseAccessError(found, fragment);
        // Un error del puerto se convierte en un fault del objetivo. Los de
        // traducción ya llegan como Fault directamente desde la MMU.
        const Fault fault = accessFault(fragment.request->getVaddr(),
                                        transaction.request.direction);
        panic_if(fault == NoFault, "Access-fault factory returned NoFault");
        recordFault(transaction, fragment, fault);
    } else {
        const bool load =
            transaction.request.direction == MemoryDirection::Load;
        panic_if(load ? !packet->isRead() : !packet->isWrite(),
                 "Vector memory response has the wrong direction");
        if (load) {
            panic_if(!packet->hasData(), "Vector load response has no data");
            if (parameters.beatTiming) {
                // Fase 4.0-C: el primer byte llega tras la cabecera
                // pendiente y el último, tras el payload.
                fragment.dataStart = curTick() + packet->headerDelay;
                fragment.dataEnd = fragment.dataStart + packet->payloadDelay;
                packet->headerDelay = packet->payloadDelay = 0;
            }
            // Reunir bytes en su posición original, sin publicar todavía una
            // carga parcial ni reinterpretar su orden según el host.
            std::copy_n(packet->getConstPtr<uint8_t>(), packet->getSize(),
                        transaction.data.data() + fragment.offset);
        } else if (fragment.deferred) {
            fragment.respondedAt = curTick();
            if (!transaction.awaitingData) {
                settleDeferred(transaction, fragment);
            }
        }
        fragment.phase = Phase::Complete;
        ++transaction.nextFragment;
    }
    // La respuesta devuelve la propiedad del paquete. Retirar nuestro estado
    // y liberarlo una sola vez; RequestPtr conserva su gestión compartida.
    delete packet->popSenderState();
    delete packet;
    wakeup();
    // La recepción estaba reservada al aceptar la petición lógica: no hay
    // backpressure de respuestas ni necesidad de que memoria las reenvíe.
    return true;
}

void
VectorMemoryBackend::recordFault(TransactionState &transaction,
                                 FragmentState &fragment, const Fault &fault)
{
    panic_if(fault == NoFault, "Cannot record an empty vector memory fault");
    fragment.fault = fault;
    fragment.phase = Phase::Failed;
    if (!transaction.fault) {
        // Conservar la dirección del fragmento y firstElement. Un bloque de
        // varios elementos es un único paquete en una página: si falla, no
        // se ha escrito ninguno de sus bytes. Un bloque de un elemento sólo
        // puede fallar en ese elemento. Un error de acceso no revierte
        // stores de bloques anteriores, ya confirmados.
        transaction.fault =
            FaultInfo{fault, fragment.request->getVaddr(),
                      transaction.request.elements.firstElement};
    }
}

void
VectorMemoryBackend::respondFinished()
{
    // Sacar primero de la cola todas las transacciones terminadas, en
    // orden, y responder después: un callback puede aceptar otra petición
    // sin invalidar este recorrido. Al responder un fault, todo lo más
    // joven queda cancelado: o aún no ha traducido, o está traducido sin
    // enviar. Los bloques de su instrucción ya enviados respondieron antes
    // (responseReady) y un envío de otra instrucción habría sido fatal
    // (checkPreciseAccessError).
    std::vector<std::unique_ptr<TransactionState>> done;
    bool cancel_younger = false;
    for (auto it = transactions.begin(); it != transactions.end();) {
        auto &transaction = **it;
        if (cancel_younger && !transaction.cancelled) {
            panic_if(transaction.sentAny,
                     "Cancelling a vector memory block already sent");
            transaction.cancelled = true;
            discardRetry(transaction);
        }
        if (!responseReady(transaction)) {
            ++it;
            continue;
        }
        if (transaction.fault) {
            cancel_younger = true;
        }
        done.push_back(std::move(*it));
        it = transactions.erase(it);
    }
    for (auto &transaction : done) {
        respond(*transaction);
    }
}

bool
VectorMemoryBackend::youngerSentPending(
    const TransactionState &transaction) const
{
    // Bloques posteriores de la misma instrucción que ya enviaron algún
    // paquete: siguen en la cola hasta responder.
    bool younger = false;
    for (const auto &other : transactions) {
        if (other.get() == &transaction) {
            younger = true;
            continue;
        }
        if (younger && other->sentAny &&
            other->request.taskKey.command ==
                transaction.request.taskKey.command) {
            return true;
        }
    }
    return false;
}

bool
VectorMemoryBackend::responseReady(const TransactionState &transaction) const
{
    if (!finished(transaction)) {
        return false;
    }
    // Fase 3.5-C: el fault espera a que respondan los bloques posteriores
    // de su instrucción ya enviados. Así la VLSU recibe sus datos o su
    // StoreAck antes del fault y no los confunde con bloques cancelados.
    return !transaction.fault || !youngerSentPending(transaction);
}

void
VectorMemoryBackend::checkPreciseAccessError(
    std::deque<std::unique_ptr<TransactionState>>::iterator found,
    const FragmentState &fragment)
{
    // RVV 1.0 (edición 20240411, «Precise vector traps») exige que ninguna
    // instrucción posterior haya modificado el estado; sólo la propia
    // puede haber actualizado elementos posteriores a vstart. Un error de
    // acceso llega con la respuesta del paquete, cuando lo posterior quizá
    // ya escribió memoria. Si no se puede entregar como fault preciso, la
    // simulación termina con fatal(), como hace Minor con un error escalar.
    // El sequencer comprueba además los comandos posteriores que ya
    // escribieron el VRF o se notificaron a la CPU.
    const auto &transaction = **found;
    const auto command = transaction.request.taskKey.command;
    const Addr address = fragment.request->getVaddr();
    for (const auto &other : transactions) {
        // Dos faults en vuelo: el posterior pudo responderse antes.
        fatal_if(other.get() != &transaction && other->fault,
                 "Vector memory access error at %#x while another vector "
                 "memory fault is pending: imprecise, not supported",
                 address);
    }
    for (auto younger = std::next(found); younger != transactions.end();
         ++younger) {
        // Un bloque de la misma instrucción ya enviado está permitido: se
        // deja terminar antes de responder el fault (responseReady).
        fatal_if((*younger)->sentAny &&
                     (*younger)->request.taskKey.command != command,
                 "Vector memory access error at %#x after a younger vector "
                 "instruction reached memory: imprecise, not supported",
                 address);
    }
}

void
VectorMemoryBackend::discardRetry(TransactionState &transaction)
{
    // Un paquete rechazado de una transacción cancelada no se enviará: se
    // libera, pero el puerto aún debe su aviso de reintento y no se puede
    // enviar otro paquete antes de recibirlo.
    if (!retryFragment || retryFragment->transaction != &transaction) {
        return;
    }
    auto *packet = retryFragment->retryPacket;
    panic_if(!packet, "Vector memory retry fragment without its packet");
    delete packet->popSenderState();
    delete packet;
    retryFragment->retryPacket = nullptr;
    retryFragment->phase = Phase::Complete;
    retryFragment = nullptr;
    retryOwed = true;
}

void
VectorMemoryBackend::respond(TransactionState &transaction)
{
    // Sólo una respuesta terminal por petición. Antes de emitirla no puede
    // quedar ningún objeto que memoria o la MMU todavía puedan referenciar.
    for (const auto &fragment : transaction.fragments) {
        panic_if(fragment->retryPacket ||
                     fragment->phase == Phase::Translating ||
                     fragment->phase == Phase::Sending ||
                     fragment->phase == Phase::WaitResponse ||
                     fragment->phase == Phase::WaitRetry,
                 "Vector memory completion still has outstanding work");
    }

    VectorMemoryResponse response;
    response.taskKey = transaction.request.taskKey;
    response.requestId = transaction.request.requestId;
    if (transaction.cancelled) {
        response.status = MemoryResponseStatus::Cancelled;
        ++cancelledRequests;
    } else if (transaction.fault) {
        response.status = MemoryResponseStatus::Fault;
        response.fault = transaction.fault;
    } else if (transaction.request.direction == MemoryDirection::Load) {
        response.status = MemoryResponseStatus::LoadData;
        response.data = transaction.data;
        if (parameters.beatTiming) {
            for (const auto &fragment : transaction.fragments) {
                response.arrivals.push_back(
                    {fragment->offset,
                     static_cast<uint32_t>(fragment->request->getSize()),
                     fragment->dataStart, fragment->dataEnd});
            }
        }
    } else {
        response.status = MemoryResponseStatus::StoreAck;
    }

    // La capacidad ya se liberó al sacarla de la cola; la transacción vive
    // hasta que el callback vuelva. La respuesta lleva su propia copia de
    // los datos y del fault.
    stats.complete(transaction.fault.has_value() || transaction.cancelled);
    sendResponse(response);
}

} // namespace gem5::vector_engine
