// SPDX-License-Identifier: BSD-3-Clause

#include "cpu/vector_engine/vpu/vlsu/vector_memory_backend.hh"

#include <algorithm>
#include <limits>
#include <utility>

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

VectorMemoryBackend::VectorMemoryBackend(
    ClockedObject &owner, const MemoryBackendParameters &parameters,
    ContextResolver resolve_context, AccessFaultFactory access_fault,
    ResponseSender send_response)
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
      owner(owner),
      parameters(parameters),
      resolveContext(std::move(resolve_context)),
      accessFault(std::move(access_fault)),
      sendResponse(std::move(send_response)),
      port(*this, owner.name() + ".vector_memory"),
      progressEvent([this] { evaluate(); }, owner.name() + ".vector_memory")
{
    const auto address_bits = parameters.addressBits;
    fatal_if(parameters.maxOutstandingPackets != 1,
             "Vector memory supports one physical packet in flight");
    fatal_if(FullSystem, "Vector memory backend only supports SE mode");
    fatal_if(address_bits != 32 && address_bits != 64,
             "Vector memory requires a 32-bit or 64-bit address width");
    addressMask = address_bits == 64 ? std::numeric_limits<Addr>::max()
                                     : Addr{0xffffffff};
    fatal_if(!resolveContext || !accessFault || !sendResponse,
             "Vector memory requires context, fault and response callbacks");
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
    const MemoryBoundaries result{context.getSystemPtr()->cacheLineSize(),
                                  context.getProcessPtr()->pTable->pageSize()};
    fatal_if(!result.valid(),
             "Vector memory requires power-of-two cache line and page sizes");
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
    uint32_t store_bytes = 0;
    if (request.direction == MemoryDirection::Store) {
        store_bytes = request.size;
    }
    panic_if(request.storeData.size() != store_bytes,
             "Invalid vector memory store buffer");
}

TransferResult
VectorMemoryBackend::acceptRequest(const VectorMemoryRequest &request)
{
    if (active) {
        ++stats.retries;
        return TransferResult::Retry;
    }
    validateRequest(request);
    auto *context = resolveContext(request.taskKey.command.contextId);
    panic_if(!context ||
                 context->contextId() != request.taskKey.command.contextId ||
                 !context->getMMUPtr() || !context->getProcessPtr() ||
                 !context->getSystemPtr(),
             "Vector memory request has no matching SE context");
    fatal_if(!context->getSystemPtr()->isTimingMode() || !port.isConnected(),
             "Vector memory requires a connected timing memory port");
    // Reservar el estado y copiar los buffers antes de aceptar. El emisor
    // puede reutilizar sus objetos al volver de esta llamada.
    active = std::make_unique<TransactionState>();
    active->request = request;
    if (request.direction == MemoryDirection::Load) {
        ++loads;
    } else {
        ++stores;
    }
    stats.accept(request.elements.elementCount, request.size);
    active->context = context;
    active->data = request.direction == MemoryDirection::Store
                       ? request.storeData
                       : ByteBuffer(request.size, 0);
    makeFragments();
    wakeup();
    return TransferResult::Accepted;
}

void
VectorMemoryBackend::makeFragments()
{
    const auto &logical = active->request;
    const auto limits = contextBoundaries(*active->context);
    const Addr line_bytes = limits.lineBytes;
    const Addr page_bytes = limits.pageBytes;

    // Crear todos los fragmentos antes de publicar callbacks a la MMU.
    // offset avanza exactamente los bytes cubiertos: no hay huecos ni
    // solapamientos y la identidad lógica original se mantiene intacta.
    uint32_t offset = 0;
    while (offset < logical.size) {
        const Addr address = (logical.virtualAddress + offset) & addressMask;
        // Cortar por la frontera más cercana permite traducir cada página
        // por separado y evita que un paquete atraviese una línea de caché.
        const Addr size = std::min({Addr{logical.size - offset},
                                    line_bytes - address % line_bytes,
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
        active->fragments.push_back(std::make_unique<FragmentState>(
            *this, active->fragments.size(), offset, std::move(request)));
        ++fragmentsCreated;
        offset += size;
    }
    // La VLSU sólo agrupa elementos que caben en una línea y una página. Si
    // un bloque de varios elementos necesitara dividirse, un fallo en su
    // segundo fragmento dejaría escritos elementos del primero sin poder
    // asociarlos a firstElement: es un error del generador de bloques.
    panic_if(logical.elements.elementCount > 1 &&
                 active->fragments.size() != 1,
             "A multi-element vector block crosses a line or page boundary");
    if (active->fragments.size() > 1) {
        ++fragmentedRequests;
    }
}

BaseMMU::Mode
VectorMemoryBackend::translationMode() const
{
    return active->request.direction == MemoryDirection::Load ? BaseMMU::Read
                                                              : BaseMMU::Write;
}

bool
VectorMemoryBackend::hasReadyWork() const
{
    // Dormir mientras se espera a la MMU o al puerto. En particular, WaitRetry
    // sólo se desbloquea con recvReqRetry; no se sondea memoria cada ciclo.
    if (!active || active->pendingTranslations) {
        return false;
    }
    if (active->fault || active->nextTranslation < active->fragments.size() ||
        active->nextFragment == active->fragments.size()) {
        return true;
    }
    return active->fragments[active->nextFragment]->phase == Phase::Ready;
}

void
VectorMemoryBackend::wakeup()
{
    if (hasReadyWork() && !progressEvent.scheduled()) {
        owner.schedule(progressEvent, owner.clockEdge(Cycles(1)));
    }
}

void
VectorMemoryBackend::evaluate()
{
    if (!hasReadyWork()) {
        return;
    }
    if (active->fault) {
        finish();
        return;
    }
    // Traducir todos los fragmentos antes del primer envío. Así un fallo de
    // traducción en el segundo fragmento de un elemento dividido no deja
    // escrito el primero. Las cargas siguen el mismo recorrido.
    if (active->nextTranslation < active->fragments.size()) {
        auto &fragment = *active->fragments[active->nextTranslation];
        panic_if(fragment.phase != Phase::PendingTranslation,
                 "Vector memory fragment translated more than once");
        // La traducción puede terminar dentro de translateTiming: registrar
        // fase y contador antes de llamar, sin sobrescribirlos al retornar.
        fragment.phase = Phase::Translating;
        ++active->pendingTranslations;
        ++translations;
        active->context->getMMUPtr()->translateTiming(
            fragment.request, active->context, &fragment, translationMode());
        // finishTranslation programa progreso incluso si responde al instante.
        return;
    }
    if (active->nextFragment == active->fragments.size()) {
        finish();
        return;
    }
    auto &fragment = *active->fragments[active->nextFragment];
    panic_if(fragment.phase != Phase::Ready,
             "Vector memory fragment is not ready to send");
    // El índice sólo avanza al recibir la respuesta; nunca hay dos paquetes
    // físicos esperando respuesta simultáneamente.
    sendFragment(fragment);
}

void
VectorMemoryBackend::finishTranslation(FragmentState &fragment,
                                       const Fault &fault,
                                       const RequestPtr &request,
                                       ThreadContext *context,
                                       BaseMMU::Mode mode)
{
    panic_if(!active || fragment.index != active->nextTranslation ||
                 fragment.index >= active->fragments.size() ||
                 active->fragments[fragment.index].get() != &fragment ||
                 fragment.phase != Phase::Translating ||
                 active->pendingTranslations != 1 ||
                 fragment.request != request || active->context != context ||
                 mode != translationMode(),
             "Unexpected vector memory translation completion");
    // Este callback registra el resultado. El cierre de la transacción queda
    // para otro evento, cuando la MMU ya no esté ejecutando este método.
    --active->pendingTranslations;
    ++active->nextTranslation;
    if (fault != NoFault) {
        ++translationFaults;
        recordFault(fragment, fault);
    } else {
        panic_if(!request->hasPaddr() || request->isLocalAccess(),
                 "SE vector translation must produce a memory address");
        const Addr line_bytes = context->getSystemPtr()->cacheLineSize();
        panic_if(request->getSize() >
                     line_bytes - request->getPaddr() % line_bytes,
                 "Translated vector fragment crosses a physical cache line");
        fragment.phase = Phase::Ready;
    }
    wakeup();
}

void
VectorMemoryBackend::sendFragment(FragmentState &fragment)
{
    if (!fragment.retryPacket) {
        const bool load = active->request.direction == MemoryDirection::Load;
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
            auto *bytes = new uint8_t[size];
            std::copy_n(active->data.data() + fragment.offset, size, bytes);
            packet->dataDynamic(bytes);
        }
        packet->pushSenderState(new ReturnState(active.get(), fragment.index));
        fragment.retryPacket = packet;
    }

    // Habilitar recepción antes de enviar: una respuesta inmediata puede
    // liberar el paquete dentro de sendTimingReq. El fragmento sigue vivo y
    // su fase permite saber si el callback ya completó la operación.
    PacketPtr packet = fragment.retryPacket;
    fragment.retryPacket = nullptr;
    fragment.phase = Phase::Sending;
    ++sendAttempts;
    const auto packet_size = fragment.request->getSize();
    if (port.sendTimingReq(packet)) {
        ++packetsSent;
        packetBytes += packet_size;
        if (fragment.phase == Phase::Sending) {
            fragment.phase = Phase::WaitResponse;
        }
    } else {
        panic_if(fragment.phase != Phase::Sending,
                 "Memory responded to a rejected vector packet");
        // El puerto no adquirió el paquete. Conservar exactamente este objeto
        // y sus datos hasta que recvReqRetry permita un nuevo intento.
        ++portRetries;
        fragment.retryPacket = packet;
        fragment.phase = Phase::WaitRetry;
    }
}

void
VectorMemoryBackend::recvReqRetry()
{
    panic_if(!active || active->nextFragment >= active->fragments.size(),
             "Vector memory retry without a transaction");
    auto &fragment = *active->fragments[active->nextFragment];
    panic_if(fragment.phase != Phase::WaitRetry || !fragment.retryPacket,
             "Vector memory retry without a rejected packet");
    // El aviso autoriza un intento nuevo, no un sondeo periódico. Si vuelve
    // a fallar el envío, se esperará otro aviso con el mismo paquete.
    ++retryNotifications;
    fragment.phase = Phase::Ready;
    wakeup();
}

bool
VectorMemoryBackend::recvTimingResp(PacketPtr packet)
{
    panic_if(!active || !packet || !packet->isResponse(),
             "Unexpected vector memory packet response");
    // Recuperar la asociación explícita; no inferirla del orden de llegada.
    // La fase y el RequestPtr también deben coincidir con el acceso pendiente.
    auto *state = dynamic_cast<ReturnState *>(packet->senderState);
    panic_if(!state || state->transaction != active.get() ||
                 state->fragment != active->nextFragment ||
                 state->fragment >= active->fragments.size(),
             "Vector memory response has invalid correlation state");
    auto &fragment = *active->fragments[state->fragment];
    panic_if((fragment.phase != Phase::Sending &&
              fragment.phase != Phase::WaitResponse) ||
                 packet->req != fragment.request ||
                 packet->getSize() != fragment.request->getSize(),
             "Duplicate or mismatched vector memory packet response");

    ++packetResponses;
    if (packet->isError()) {
        ++accessFaults;
        // Un error del puerto se convierte en un fault del objetivo. Los de
        // traducción ya llegan como Fault directamente desde la MMU.
        const Fault fault = accessFault(fragment.request->getVaddr(),
                                        active->request.direction);
        panic_if(fault == NoFault, "Access-fault factory returned NoFault");
        recordFault(fragment, fault);
    } else {
        const bool load = active->request.direction == MemoryDirection::Load;
        panic_if(load ? !packet->isRead() : !packet->isWrite(),
                 "Vector memory response has the wrong direction");
        if (load) {
            panic_if(!packet->hasData(), "Vector load response has no data");
            // Reunir bytes en su posición original, sin publicar todavía una
            // carga parcial ni reinterpretar su orden según el host.
            std::copy_n(packet->getConstPtr<uint8_t>(), packet->getSize(),
                        active->data.data() + fragment.offset);
        }
        fragment.phase = Phase::Complete;
        ++active->nextFragment;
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
VectorMemoryBackend::recordFault(FragmentState &fragment, const Fault &fault)
{
    panic_if(fault == NoFault, "Cannot record an empty vector memory fault");
    fragment.fault = fault;
    fragment.phase = Phase::Failed;
    if (!active->fault) {
        // Conservar la dirección del fragmento y firstElement. Un bloque de
        // varios elementos es un único paquete en una página: si falla, no
        // se ha escrito ninguno de sus bytes. Un bloque de un elemento sólo
        // puede fallar en ese elemento. Un error de acceso no revierte
        // stores de bloques anteriores, ya confirmados.
        active->fault = FaultInfo{fault, fragment.request->getVaddr(),
                                  active->request.elements.firstElement};
    }
}

void
VectorMemoryBackend::finish()
{
    // Sólo una respuesta terminal por petición. Antes de emitirla no puede
    // quedar ningún objeto que memoria o la MMU todavía puedan referenciar.
    panic_if(!active || active->pendingTranslations ||
                 (!active->fault &&
                  active->nextFragment != active->fragments.size()),
             "Cannot complete unfinished vector memory work");
    for (const auto &fragment : active->fragments) {
        panic_if(fragment->retryPacket ||
                     fragment->phase == Phase::Translating ||
                     fragment->phase == Phase::Sending ||
                     fragment->phase == Phase::WaitResponse ||
                     fragment->phase == Phase::WaitRetry,
                 "Vector memory completion still has outstanding work");
    }

    VectorMemoryResponse response;
    response.taskKey = active->request.taskKey;
    response.requestId = active->request.requestId;
    if (active->fault) {
        response.status = MemoryResponseStatus::Fault;
        response.fault = active->fault;
    } else if (active->request.direction == MemoryDirection::Load) {
        response.status = MemoryResponseStatus::LoadData;
        response.data = active->data;
    } else {
        response.status = MemoryResponseStatus::StoreAck;
    }

    // Liberar capacidad antes del callback permite una nueva petición en él.
    // completed conserva la transacción anterior hasta que el callback vuelva;
    // la respuesta lleva su propia copia de los datos y del fault.
    stats.complete(active->fault.has_value());
    auto completed = std::move(active);
    sendResponse(response);
}

} // namespace gem5::vector_engine
