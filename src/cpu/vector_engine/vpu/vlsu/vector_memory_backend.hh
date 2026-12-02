// SPDX-License-Identifier: BSD-3-Clause

#ifndef __CPU_VECTOR_ENGINE_VPU_VLSU_VECTOR_MEMORY_BACKEND_HH__
#define __CPU_VECTOR_ENGINE_VPU_VLSU_VECTOR_MEMORY_BACKEND_HH__

#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include "arch/generic/mmu.hh"
#include "cpu/vector_engine/common/memory_types.hh"
#include "cpu/vector_engine/common/module_stats.hh"
#include "cpu/vector_engine/common/vpu_parameters.hh"
#include "mem/packet.hh"
#include "mem/port.hh"
#include "sim/clocked_object.hh"
#include "sim/eventq.hh"

namespace gem5::vector_engine
{

/**
 * Adapta los bloques unit-stride de la VLSU a la memoria timing en modo SE.
 *
 * Varias transacciones (fase 3.4-A). Acepta hasta transactionEntries
 * bloques lógicos y mantiene hasta maxOutstandingPackets paquetes físicos
 * en vuelo entre todos ellos. Con ambos a 1 se conserva el recorrido del
 * hito 2, evento a evento.
 *
 * Orden y faults precisos, como el generador de direcciones de Ara:
 *
 * - Las transacciones se traducen en orden de aceptación, una traducción
 *   cada vez. Un bloque sólo se envía cuando todos sus fragmentos están
 *   traducidos, así que cuando una transacción empieza a traducirse todas
 *   las anteriores ya están libres de fault de traducción.
 * - Tras un fault de traducción, ninguna transacción más joven se traduce
 *   ni envía: al emitir la respuesta Fault se cierran como Cancelled. La
 *   VLSU entrega los bloques en orden de programa, así que los cancelados
 *   son exactamente los posteriores al elemento que falla.
 * - Un error de acceso llega con la respuesta del paquete (fase 3.5-C). Es
 *   un fault preciso si ninguna instrucción posterior ha llegado a memoria
 *   y no hay otro fault pendiente; los bloques posteriores de la misma
 *   instrucción ya enviados se dejan terminar y responden antes que el
 *   fault (RVV permite que la instrucción que falla haya actualizado
 *   elementos posteriores a vstart). En otro caso la simulación termina
 *   con fatal(), como Minor ante un error escalar. En SE con SimpleMemory
 *   no se producen.
 * - Los fragmentos de una transacción se envían de uno en uno; varias
 *   transacciones pueden tener su paquete en vuelo a la vez.
 *
 * Orden de memoria entre bloques (fase 3.4-C). Un fragmento traducido sólo
 * se envía si ningún fragmento de una transacción anterior, todavía sin
 * respuesta, se solapa con él en direcciones físicas cuando al menos uno
 * de los dos es un store. Cubre load→store, store→load y store→store; dos
 * cargas no se comparan. Así se cumple que «vector memory instructions
 * appear to execute in program order on the local hart» (RVV 1.0,
 * edición 20240411, «Vector Memory Consistency Model»). Entre harts se
 * sigue RVWMO; este modelo, sin reordenar accesos solapados, es más
 * estricto. No hay especulación: se espera si no se puede probar
 * independencia.
 *
 * - Se comparan direcciones físicas, porque dos virtuales distintas pueden
 *   referirse a los mismos bytes. Al traducirse en orden, cuando un
 *   fragmento joven está traducido todos los anteriores ya lo están.
 * - Se compara el rango completo del fragmento, sin mirar el byte enable
 *   de la predicación: es conservador y nunca adelanta un acceso.
 * - La espera es de envío, no de traducción ni de datos: un store ya tiene
 *   sus bytes del VRF al llegar aquí (datos disponibles) y sólo le falta
 *   este permiso para producir su efecto externo.
 * - Un fragmento retenido no bloquea a las transacciones posteriores que
 *   no se solapan con nada anterior pendiente; éstas lo comparan también
 *   a él, así que tampoco lo adelantan si comparten bytes.
 *
 * Direcciones comprobadas (fase 3.5-A). Cuando el último fragmento de una
 * transacción se traduce sin fault, el backend lo avisa con notifyTranslated
 * (TaskKey y requestId del bloque), antes de su respuesta terminal. Desde
 * ese momento el bloque ya no puede terminar con un fault de traducción;
 * la VLSU agrega los avisos por tarea. Una transacción con fault o
 * cancelada no avisa. El aviso se emite dentro de la respuesta de la MMU:
 * el receptor sólo registra el estado y programa su progreso.
 *
 * Entrega por beats (fase 4.0-C, beatTiming). El crossbar entrega una
 * respuesta al llegar la cabecera y deja al receptor el tiempo de
 * transferencia del dato (payloadDelay), como pagan SimpleMemory y las
 * cachés. Con beatTiming el backend lo registra por fragmento y la
 * respuesta de carga lleva la llegada de cada tramo (arrivals); la VLSU
 * escribe cada palabra en el VRF cuando han llegado sus bytes. Sin él,
 * todo el dato está disponible al llegar la cabecera.
 *
 * Stores por beats (fase 4.0-D2, storeBeatBytes). Un store aceptado con
 * deferredData no trae dato: la VLSU lo envía con su primer beat. Sus
 * paquetes salen igual, pero como escrituras con todos los byte enables a
 * cero, que ocupan el bus y la memoria en su momento real sin escribir
 * nada (Packet::writeData). Cuando supplyStoreData entrega el dato, el
 * backend lo escribe con un acceso funcional por el mismo puerto, con la
 * máscara original; si el fragmento aún no había salido, sale ya con su
 * dato. El store no termina hasta tener respuesta y dato: termina tantos
 * ticks después de su respuesta como su último beat (un ciclo después del
 * dato) llegue tarde respecto al fin de la transferencia reservada
 * (tamaño / storeBeatBytes ciclos desde el envío). Mientras tanto sigue
 * pendiente para el orden de accesos (3.4-C), y una respuesta de fault o
 * cancelación también espera al dato, porque la VLSU sólo las recibe con
 * el bloque reunido.
 *
 * Reservas de stores (fase 4.0-E). La regla anterior sólo ordena frente a
 * las transacciones ya aceptadas, pero un bloque de store planificado
 * sigue reuniendo su dato del VRF fuera del backend, y entretanto un
 * acceso posterior de otra instrucción podía adelantarlo (una carga leía
 * el valor viejo). Al planificar el bloque, la VLSU lo reserva con
 * reserveStore; acceptRequest rechaza con Retry todo acceso de una
 * instrucción posterior que se solape con una reserva anterior, y la
 * reserva se borra al aceptar su bloque o con releaseStore si se
 * descarta. El rechazo, y no una espera dentro del backend, evita que
 * los accesos retenidos ocupen las entradas que necesitará el store. Las
 * direcciones físicas se obtienen de la tabla de páginas del proceso, sin
 * pasar por la MMU, así que no cambian la temporización; una página aún
 * sin traducción cuenta como solape. Sin solape no cambia nada.
 *
 * Comprobación anticipada (fase 4.0-A). acceptProbe recibe las páginas de
 * una tarea entera y las traduce con la MMU, una por evento y en orden de
 * llegada, con prioridad sobre las traducciones de los bloques. No crea
 * paquetes ni registra faults: al terminar avisa con notifyProbe de si
 * todas pasaron (o en la primera que falla). No hay límite de pruebas:
 * la VLSU envía como mucho una por tarea aceptada. Cada bloque se sigue
 * traduciendo por fragmento, porque necesita su dirección física.
 *
 * El propietario conecta getPort(), resuelve ContextID a ThreadContext y
 * proporciona la función que construye los faults de acceso del objetivo.
 * Los faults de traducción proceden directamente de la MMU del contexto.
 *
 * Un bloque de varios elementos cabe en un paquete (la línea, o
 * packetBytes) y una página: se traduce una vez y viaja en un paquete. Un
 * bloque de un elemento puede cruzar esas fronteras; en RISC-V SE la MMU
 * admite el acceso desalineado y el backend lo divide en fragmentos,
 * traducidos todos antes del primer envío.
 *
 * Ráfagas (fase 4.0-B). Los bloques de una ráfaga (burstId) están en la
 * misma página. El primero (burstFirst) se traduce con la MMU; los demás
 * reciben su dirección física sumando su desplazamiento virtual, en orden
 * y sin consumir la traducción del evento. Si el primero falla, los demás
 * son más jóvenes y se cancelan como cualquier transacción posterior a un
 * fault. Como mucho maxOutstandingBursts ráfagas tienen paquetes enviados
 * y sin terminar; un paquete de una ráfaga nueva espera, los de una ya
 * activa no. La VLSU planifica una tarea cada vez, así que sólo la última
 * ráfaga recibida puede recibir bloques nuevos; las anteriores se olvidan
 * en cuanto no queda ninguna transacción suya. Los bloques de un store
 * reúnen sus datos del VRF en paralelo y uno posterior puede llegar antes
 * que el primero de su ráfaga: entonces no se conoce su ráfaga y se
 * traduce con la MMU (burstFallbackTranslations), como sin ráfagas. La
 * decisión se toma al aceptarlo y no cambia aunque el primero llegue
 * mientras espera su traducción (fase 4.0-E).
 *
 *
 * El propietario debe ordenar el offload respecto a la memoria escalar y
 * mantener vivos contexto, MMU y backend hasta isIdle(). Drain no cancela
 * traducciones ni paquetes aceptados. El ancho de dirección debe coincidir
 * con el de AraVLSU. Los callbacks pueden responder inmediatamente, pero no
 * destruir este adaptador.
 */
class VectorMemoryBackend
{
  public:
    // Estas dependencias mantienen ThreadContext y los detalles del objetivo
    // dentro del backend; no cruzan la interfaz lógica hacia la VLSU.
    using ContextResolver = std::function<ThreadContext *(ContextID)>;
    using AccessFaultFactory = std::function<Fault(Addr, MemoryDirection)>;
    using ResponseSender = std::function<void(const VectorMemoryResponse &)>;
    using TranslationNotifier =
        std::function<void(const TaskKey &, RequestId)>;
    // Resultado de una comprobación anticipada: true si no falla ninguna.
    using ProbeNotifier = std::function<void(const TaskKey &, bool)>;

    VectorMemoryBackend(ClockedObject &owner,
                        const MemoryBackendParameters &parameters,
                        ContextResolver resolve_context,
                        AccessFaultFactory access_fault,
                        ResponseSender send_response,
                        TranslationNotifier notify_translated,
                        ProbeNotifier notify_probe);
    ~VectorMemoryBackend();

    VectorMemoryBackend(const VectorMemoryBackend &) = delete;
    VectorMemoryBackend &operator=(const VectorMemoryBackend &) = delete;

    // Accepted copia petición y datos; obliga a emitir una respuesta terminal.
    // Sin entrada libre, Retry deja la petición en manos de la VLSU.
    TransferResult acceptRequest(const VectorMemoryRequest &request);

    // Fase 4.0-E: reserva de orden de un bloque de store planificado que
    // aún no se ha entregado; releaseStore la borra si no llega a
    // entregarse (no hace nada si ya no existe).
    void reserveStore(const VectorMemoryRequest &request);
    void releaseStore(const TaskKey &task, RequestId request_id);

    // Copia la prueba; siempre la acepta y emite un único notifyProbe.
    void acceptProbe(const AddressProbe &probe);

    // Fase 4.0-D2: dato de un store aceptado con deferredData.
    void supplyStoreData(const TaskKey &task, RequestId request_id,
                         const ByteBuffer &data);

    // Línea de caché y página del contexto, para formar bloques en la VLSU.
    // No reserva recursos ni depende de una transacción activa.
    MemoryBoundaries boundaries(ContextID context_id) const;
    RequestPort &
    getPort()
    {
        return port;
    }
    void wakeup();

    // Incluye traducciones, paquetes y respuesta lógica todavía pendiente.
    bool
    isIdle() const
    {
        return transactions.empty() && probes.empty() &&
               !progressEvent.scheduled();
    }

  private:
    // El puerto sólo reenvía notificaciones de gem5 al estado del backend.
    class MemoryPort : public RequestPort
    {
      public:
        MemoryPort(VectorMemoryBackend &backend, const std::string &name);

      protected:
        bool recvTimingResp(PacketPtr packet) override;
        void recvReqRetry() override;

      private:
        VectorMemoryBackend &backend;
    };

    // Estados de un fragmento físico, distintos de las fases de AraVLSU.
    // WaitRetry conserva un paquete rechazado; WaitResponse espera uno que
    // memoria ya aceptó. Sólo el primero permite volver a enviarlo.
    enum class Phase
    {
        PendingTranslation,
        Translating,
        Ready,
        Sending,
        WaitRetry,
        WaitResponse,
        Complete,
        Failed,
    };

    /**
     * Estado y callback de traducción con dirección estable. La transacción
     * lo posee mediante unique_ptr y no se libera dentro de su finish():
     * el evento posterior deja que antes retorne la llamada de la MMU.
     */
    struct TransactionState;

    struct FragmentState : public BaseMMU::Translation
    {
        VectorMemoryBackend &backend;
        // Transacción dueña; vive mientras viva el fragmento.
        TransactionState *transaction = nullptr;
        const std::size_t index;
        // Posición de este fragmento dentro del buffer lógico del bloque.
        const uint32_t offset;
        // La dirección física sólo es válida tras una traducción correcta.
        RequestPtr request;
        Phase phase = Phase::PendingTranslation;
        // Propiedad local mientras el puerto no lo acepte; nullptr en vuelo.
        PacketPtr retryPacket = nullptr;
        Fault fault = NoFault;
        // Ya esperó alguna vez por solape con un acceso anterior (3.4-C);
        // orderWaitSince marca el inicio de la espera aún sin enviar.
        bool orderWaited = false;
        std::optional<Tick> orderWaitSince;
        // Fase 4.0-C: llegada del primer y del último byte de la respuesta.
        Tick dataStart = 0;
        Tick dataEnd = 0;
        // Fase 4.0-D2: salió sin dato (byte enables a cero); máscara
        // original, envío y respuesta para calcular su fin.
        bool deferred = false;
        std::vector<bool> savedEnable;
        Tick sentAt = 0;
        std::optional<Tick> respondedAt;

        FragmentState(VectorMemoryBackend &backend, std::size_t index,
                      uint32_t offset, RequestPtr request);
        void markDelayed() override;
        void finish(const Fault &fault, const RequestPtr &request,
                    ThreadContext *context, BaseMMU::Mode mode) override;
    };

    struct TransactionState
    {
        // La clave lógica no cambia al dividir el acceso en fragmentos.
        VectorMemoryRequest request;
        ThreadContext *context = nullptr;
        // Reúne la carga del bloque o conserva los bytes originales del store.
        ByteBuffer data;
        std::vector<std::unique_ptr<FragmentState>> fragments;
        // Primero se traducen todos; después se envían de uno en uno.
        std::size_t nextTranslation = 0;
        // Impide cerrar la transacción mientras la MMU pueda responder.
        std::size_t pendingTranslations = 0;
        std::size_t nextFragment = 0;
        // Conserva el primer fallo e impide emitir fragmentos posteriores.
        std::optional<FaultInfo> fault;
        // Más joven que una transacción con fault: se cierra sin efectos.
        bool cancelled = false;
        // Algún paquete suyo llegó a enviarse (errores de acceso, 3.5-C).
        bool sentAny = false;
        // Paquete de esta transacción enviado y sin respuesta.
        bool packetInFlight = false;
        // Fase 4.0-D2: dato aún no entregado, tick de la entrega y fin del
        // store (respuesta más el retraso de su último beat).
        bool awaitingData = false;
        Tick dataAt = 0;
        Tick completeAt = 0;
        // Bloque no inicial que llegó antes que el primero de su ráfaga: se
        // traduce con la MMU aunque la ráfaga se conozca después, porque la
        // traducción va en orden y el primero quedó detrás (fase 4.0-E).
        bool ownTranslation = false;
    };

    /**
     * Comprobación anticipada en curso (fase 4.0-A) y su callback de la MMU.
     * Se elimina en un evento posterior a su último resultado, cuando la
     * MMU ya no está dentro de finish().
     */
    struct ProbeState : public BaseMMU::Translation
    {
        VectorMemoryBackend &backend;
        AddressProbe probe;
        ThreadContext *context = nullptr;
        RequestPtr request;
        std::size_t nextPage = 0;
        bool translating = false;
        bool done = false;

        ProbeState(VectorMemoryBackend &backend, const AddressProbe &probe,
                   ThreadContext *context);
        void markDelayed() override;
        void finish(const Fault &fault, const RequestPtr &request,
                    ThreadContext *context, BaseMMU::Mode mode) override;
    };

    // Bloque de store planificado y aún no entregado (fase 4.0-E).
    struct StoreReservation
    {
        TaskKey taskKey;
        RequestId requestId = InvalidRequestId;
        Addr virtualAddress = 0;
        uint32_t size = 0;
    };

    // Traducción de una ráfaga (fase 4.0-B), compartida por sus bloques.
    struct BurstTranslation
    {
        TaskKey taskKey;
        BurstId burstId = InvalidBurstId;
        Addr virtualBase = 0;
        Addr physicalBase = 0;
        bool translated = false;
    };

    // Viaja en el paquete para recuperar transacción y fragmento al volver.
    // No apunta a una instrucción de CPU ni crea otro requestId lógico.
    struct ReturnState : public Packet::SenderState
    {
        TransactionState *transaction;
        std::size_t fragment;

        ReturnState(TransactionState *transaction, std::size_t fragment)
            : transaction(transaction), fragment(fragment)
        {}
    };

    ModuleStats stats;
    statistics::Scalar loads;
    statistics::Scalar stores;
    statistics::Scalar fragmentsCreated;
    statistics::Scalar fragmentedRequests;
    statistics::Scalar translations;
    statistics::Scalar translationFaults;
    statistics::Scalar accessFaults;
    statistics::Scalar sendAttempts;
    statistics::Scalar packetsSent;
    statistics::Scalar packetBytes;
    statistics::Scalar packetResponses;
    statistics::Scalar portRetries;
    statistics::Scalar retryNotifications;
    statistics::Scalar cancelledRequests;
    statistics::Scalar peakPacketsInFlight;
    statistics::Scalar peakTransactions;
    statistics::Scalar orderWaits;
    statistics::Scalar orderWaitTicks;
    statistics::Scalar sharedTranslations;
    statistics::Scalar burstFallbackTranslations;
    statistics::Scalar burstLimitWaits;
    statistics::Scalar peakBurstsInFlight;
    statistics::Scalar deferredStores;
    statistics::Scalar deferredPackets;
    statistics::Scalar storeBeatLagTicks;
    statistics::Scalar probeRequests;
    statistics::Scalar probeTranslations;
    statistics::Scalar probeFaults;
    statistics::Scalar reservationRetries;
    ClockedObject &owner;
    const MemoryBackendParameters &parameters;
    Addr addressMask;
    ContextResolver resolveContext;
    AccessFaultFactory accessFault;
    ResponseSender sendResponse;
    TranslationNotifier notifyTranslated;
    ProbeNotifier notifyProbe;
    MemoryPort port;
    // En orden de aceptación, que es el orden de programa de los bloques.
    std::deque<std::unique_ptr<TransactionState>> transactions;
    // Ráfagas recibidas aún necesarias, la última al final (fase 4.0-B).
    std::deque<BurstTranslation> bursts;
    // Bloques de store reservados, en orden de planificación (fase 4.0-E).
    std::deque<StoreReservation> reservations;
    // Comprobaciones anticipadas, en orden de llegada (fase 4.0-A).
    std::deque<std::unique_ptr<ProbeState>> probes;
    // Paquetes enviados sin respuesta, entre todas las transacciones.
    uint32_t packetsInFlight = 0;
    // Fragmento cuyo paquete rechazó el puerto; bloquea nuevos envíos
    // hasta recvReqRetry, como exige el protocolo timing de gem5.
    FragmentState *retryFragment = nullptr;
    // El puerto rechazó un paquete que después se descartó al cancelar su
    // transacción: hay que esperar su aviso antes de enviar otro.
    bool retryOwed = false;
    EventFunctionWrapper progressEvent;

    MemoryBoundaries contextBoundaries(ThreadContext &context) const;
    void validateRequest(const VectorMemoryRequest &request) const;
    // Fase 4.0-E: si request pertenece a una instrucción posterior a la de
    // un bloque reservado y puede solaparse con él en memoria física.
    bool blockedByReservation(const VectorMemoryRequest &request,
                              ThreadContext &context) const;
    void makeFragments(TransactionState &transaction);
    static BaseMMU::Mode translationMode(const TransactionState &transaction);
    // Transacción con un fragmento por traducir, si el orden lo permite.
    // No devuelve un bloque que reutiliza la traducción de su ráfaga.
    TransactionState *nextToTranslate() const;
    // Fase 4.0-B: ráfaga de la transacción, si se conoce.
    BurstTranslation *burstOf(const TransactionState &transaction);
    const BurstTranslation *
    burstOf(const TransactionState &transaction) const;
    // Bloque no primero de una ráfaga conocida: no pasa por la MMU.
    bool sharesTranslation(const TransactionState &transaction) const;
    // Traduce en orden, sin MMU, los bloques cuya ráfaga ya está traducida.
    void applySharedTranslations();
    // Ráfagas con paquetes enviados y sin terminar.
    std::size_t activeBursts() const;
    bool burstActive(const TransactionState &transaction) const;
    void forgetBursts();
    // Transacción cuyo siguiente fragmento puede enviarse, en orden.
    TransactionState *nextToSend() const;
    // Siguiente fragmento de la transacción, traducido y sin paquete en
    // vuelo, si lo tiene; no mira capacidad, reintentos ni orden.
    static FragmentState *sendable(const TransactionState &transaction);
    // Algún fragmento anterior sin respuesta comparte bytes físicos con
    // éste y uno de los dos es un store (fase 3.4-C).
    bool overlapsOlder(const TransactionState &transaction,
                       const FragmentState &fragment) const;
    // Cuenta los fragmentos que esperan por orden en este evento.
    void recordOrderWaits();
    static bool finished(const TransactionState &transaction);
    // Terminada y, si tiene fault, sin bloques posteriores de su
    // instrucción ya enviados pendientes de responder (fase 3.5-C).
    bool responseReady(const TransactionState &transaction) const;
    bool youngerSentPending(const TransactionState &transaction) const;
    // fatal() si el error de acceso de found no puede ser preciso.
    void checkPreciseAccessError(
        std::deque<std::unique_ptr<TransactionState>>::iterator found,
        const FragmentState &fragment);
    bool hasReadyWork() const;
    void evaluate();
    void startTranslation(TransactionState &transaction);
    // Fase 4.0-D2: escribe el dato de un fragmento enviado sin él y
    // calcula el fin del store cuando tiene respuesta y dato.
    void commitDeferred(TransactionState &transaction,
                        FragmentState &fragment);
    void settleDeferred(TransactionState &transaction,
                        const FragmentState &fragment);
    static bool storePending(const TransactionState &transaction);
    // Prueba con una página por traducir, si ninguna anterior traduce.
    ProbeState *nextProbe() const;
    void startProbe(ProbeState &probe);
    void finishProbe(ProbeState &probe, const Fault &fault,
                     const RequestPtr &request, ThreadContext *context,
                     BaseMMU::Mode mode);
    void finishTranslation(FragmentState &fragment, const Fault &fault,
                           const RequestPtr &request, ThreadContext *context,
                           BaseMMU::Mode mode);
    TransactionState &transactionOf(const FragmentState &fragment);
    void sendFragment(TransactionState &transaction, FragmentState &fragment);
    bool recvTimingResp(PacketPtr packet);
    void recvReqRetry();
    void recordFault(TransactionState &transaction, FragmentState &fragment,
                     const Fault &fault);
    void respondFinished();
    void discardRetry(TransactionState &transaction);
    void respond(TransactionState &transaction);
};

} // namespace gem5::vector_engine

#endif // __CPU_VECTOR_ENGINE_VPU_VLSU_VECTOR_MEMORY_BACKEND_HH__
