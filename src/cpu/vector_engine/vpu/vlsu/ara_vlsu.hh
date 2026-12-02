// SPDX-License-Identifier: BSD-3-Clause

#ifndef __CPU_VECTOR_ENGINE_VPU_VLSU_ARA_VLSU_HH__
#define __CPU_VECTOR_ENGINE_VPU_VLSU_ARA_VLSU_HH__

#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include "cpu/vector_engine/common/backend_task.hh"
#include "cpu/vector_engine/common/lane_placement.hh"
#include "cpu/vector_engine/common/memory_types.hh"
#include "cpu/vector_engine/common/module_stats.hh"
#include "cpu/vector_engine/common/unit_completion.hh"
#include "cpu/vector_engine/vpu/interconnect/vector_interconnect.hh"
#include "cpu/vector_engine/vpu/register_file/address_mapper.hh"
#include "cpu/vector_engine/vpu/register_file/availability_directory.hh"
#include "cpu/vector_engine/vpu/register_file/vrf_port.hh"
#include "cpu/vector_engine/vpu/register_file/word_availability.hh"
#include "cpu/vector_engine/vpu/vlsu/memory_block_planner.hh"
#include "sim/clocked_object.hh"
#include "sim/eventq.hh"

namespace gem5::vector_engine
{

/**
 * Ejecuta una tarea unit-stride por bloques de elementos contiguos, con un
 * único bloque activo. Cada bloque es una petición lógica de memoria y se
 * reparte en accesos al VRF por palabra local según el mapper:
 *
 * - Store: lee del VRF todas las palabras del bloque, reúne sus bytes en el
 *   buffer por offset, envía el bloque y espera StoreAck.
 * - Carga: envía el bloque, recibe todos sus bytes y escribe cada palabra
 *   en su LRF; el bloque termina al recibir todos los WriteAck.
 *
 * Varios bloques en vuelo (fase 3.4-A). Hasta activeBlocks bloques de la
 * tarea avanzan a la vez, cada uno con su fase: mientras uno espera a
 * memoria, otro reúne datos del VRF o reparte una carga. Los bloques se
 * planifican y se entregan al backend en orden creciente de elementos,
 * que es el orden en que el backend los traduce; con activeBlocks = 1 el
 * recorrido es el del hito 2, evento a evento. Los bloques se forman con
 * planMemoryBlock() a partir de las fronteras de línea y página que
 * proporciona el backend.
 *
 * Varias instrucciones (fases 3.4-B y 3.4-C). Acepta hasta taskEntries
 * tareas de carga o store. Sus bloques se planifican en orden de programa,
 * como en el addrgen de Ara: la tarea más antigua con elementos pendientes
 * forma los suyos y las siguientes esperan; la capacidad de bloques es
 * común. Los bloques de tareas distintas pueden estar en vuelo a la vez y
 * las tareas pueden terminar en otro orden: un bloque joven sólo traduce
 * cuando los anteriores ya no pueden fallar por traducción.
 *
 * Stores (fase 3.4-C): datos separados del permiso para escribir. Un
 * bloque de store reúne sus bytes del VRF en cuanto se planifica y se
 * entrega al backend con ellos; el backend decide cuándo puede producir
 * su efecto. Lo envía a memoria sólo cuando ningún acceso anterior aún
 * pendiente se solapa con él en direcciones físicas (load→store,
 * store→load y store→store; véase VectorMemoryBackend). Esta VLSU no
 * compara direcciones: las virtuales no bastan para probar independencia.
 * Como el bloque reúne su dato fuera del backend, al planificarlo la VLSU
 * lo reserva allí (fase 4.0-E, sendStoreReservation): hasta entregarlo,
 * el backend rechaza los accesos posteriores que se le solapen. Si el
 * bloque se descarta sin entregarse, la VLSU libera la reserva.
 *
 * Direcciones comprobadas (fase 3.5-A). El backend avisa cuando un bloque
 * entregado queda traducido sin fault. Cuando una tarea ya ha planificado
 * todos sus elementos y todos sus bloques pendientes están traducidos (los
 * cerrados ya lo estaban), la VLSU informa al sequencer con
 * sendAddressCheck, una vez y antes de su finalización. Una tarea con fault
 * o cancelada no lo informa. Un bloque sin elementos activos no traduce y
 * no lo retrasa. Un store traduce después de reunir sus datos del VRF, así
 * que su comprobación llega más tarde que la de una carga del mismo tamaño.
 *
 * Comprobación anticipada (fase 4.0-A, earlyAddressCheck). Al aceptar una
 * tarea unit-stride con elementos, no cancelada, la VLSU envía al backend
 * las páginas de todo su rango [vstart, vl) con sendProbe. Si ninguna
 * falla, la tarea informa enseguida con sendAddressCheck, aunque le falten
 * bloques por planificar: como el addrgen de Ara, que comprueba las
 * páginas antes de generar ráfagas. Así la aritmética posterior puede
 * empezar y encadenarse por palabras con la carga (fase 3.5-B). Si alguna
 * falla, el resultado se descarta y la tarea sigue el camino anterior,
 * que encuentra el fault en el elemento exacto; con predicación la prueba
 * incluye páginas de elementos inactivos y, si alguna falla, también se
 * vuelve al camino anterior. La prueba nunca crea un fault ni cambia
 * vstart. En SE la tabla de páginas sólo crece mientras la tarea está en
 * vuelo, así que un bloque no puede fallar por traducción después de una
 * prueba limpia. Una tarea no termina con su prueba pendiente.
 *
 * Entrega por beats (fase 4.0-C). Si la respuesta de una carga trae la
 * llegada de su dato (arrivals), cada escritura de palabra se retiene,
 * como un acceso retenido por disponibilidad, hasta que han llegado sus
 * bytes; así el chaining con la carga sigue al beat y no al paquete.
 *
 * Stores por beats (fase 4.0-D2, storeBeatBytes). Un bloque de store se
 * envía al backend, sin dato (deferredData), en cuanto tiene reunidos los
 * bytes de su primer beat, y sigue reuniendo; al completarse entrega el
 * dato (sendStoreData) y pasa a esperar memoria. Si se cancela mientras
 * reúne, también entrega lo reunido: el backend no lo escribe, porque la
 * transacción cancelada nunca llegó a enviarse.
 *
 * Ráfagas (fase 4.0-B, burstMaxBytes). Los bloques consecutivos de una
 * tarea se agrupan en ráfagas, como las del addrgen de Ara: una empieza en
 * un bloque y abarca hasta burstMaxBytes sin pasar de su página; los
 * bloques siguientes que caben enteros en ella le pertenecen y el primero
 * que no, empieza otra. Un bloque partido (splitElement) no pertenece a
 * ninguna. El backend traduce sólo el primer bloque de cada ráfaga y
 * limita cuántas tienen paquetes en vuelo; los datos siguen viajando y
 * repartiéndose al VRF bloque a bloque, así que el chaining por palabras
 * con las cargas no cambia.
 *
 * Disponibilidad por palabras (fase 3.5-B). Si la tarea llega con
 * checkAvailability, su comando está registrado en WordAvailability y la
 * VLSU ofrece cada acceso al VRF sólo cuando su palabra lo permite: un
 * store lee una palabra cuando ningún comando anterior tiene pendiente su
 * escritura (chaining hacia stores) y una carga la escribe cuando ningún
 * anterior tiene pendiente su lectura ni su escritura (WAR y WAW). Los
 * consumidores posteriores ven cada palabra en cuanto el LRF confirma su
 * escritura (chaining desde cargas). Un acceso retenido no detiene a los
 * demás del bloque; se reevalúa cada ciclo, como el writeback retenido de
 * las lanes. Los elementos que ningún bloque tocará (bloques sin activos e
 * inactivos iniciales recortados) se liberan con releaseMemory al
 * planificar, para que nadie los espere.
 *
 * Faults. Si un bloque informa Fault, no se planifica ninguno más; los
 * anteriores terminan, los posteriores ya entregados vuelven Cancelled
 * del backend y los aún no entregados se descartan aquí sin efectos. La
 * tarea termina con el fault cuando sólo queda el bloque que falló. Las
 * tareas posteriores, y las que se acepten mientras ese fault siga
 * abierto o lleguen marcadas por el sequencer, terminan con Cancelled
 * tras recibir y descartar sus predicados.
 *
 * El propietario conecta los callbacks al backend, los LRF y el sequencer.
 * El backend copia los mensajes aceptados y puede responder dentro de la
 * llamada de envío. Cada LRF consulta vrfInputsPerLane entradas
 * persistentes y notifica cada concesión antes de devolver datos o WriteAck.
 * Ningún callback puede destruir esta VLSU; tanto el propietario como el
 * mapper deben sobrevivir a ella.
 *
 * address_bits indica el ancho de dirección del objetivo (32 o 64), igual
 * al configurado en el backend. Admisión comprueba los LMUL soportados; aquí
 * se valida la coherencia de la tarea con el mapper y la capacidad efectiva.
 * El propietario coordina drain: el trabajo admitido termina y sólo se
 * destruye el módulo cuando isIdle(). No hay reset ni cancelación activa.
 *
 * Predicación (fase 3.2-C). En una carga o store enmascarado sólo los
 * elementos activos acceden a memoria y al VRF (RVV 1.0, edición 20240411,
 * Vector Loads and Stores: «only access memory or raise exceptions for
 * active elements»). MaskUnit entrega por un canal directo el predicado de
 * cada palabra del grupo de datos, en orden; la VLSU los guarda en una
 * cola de predicateEntries palabras y libera cada una cuando nextElement
 * la ha dejado atrás. Antes de formar un bloque espera los predicados de
 * todas sus palabras; el mínimo de entradas cubre las de un bloque, así
 * que la cola nunca retiene la palabra que falta.
 *
 * Con ellos, el bloque planificado se recorta del primer al último
 * elemento activo: dirección, índice de fault y paquete empiezan en un
 * elemento activo. Un bloque sin activos no genera memoria ni VRF. Entre
 * el primero y el último, los inactivos van con byte enable a cero en la
 * petición (un store no los escribe) y en las escrituras de carga al VRF
 * (conservan su valor, válido con mu y ma). Los paquetes de varios
 * elementos no cruzan página, así que una traducción del bloque siempre
 * corresponde a una página con algún elemento activo. Tras un fault, la
 * VLSU recibe y descarta los predicados restantes antes de terminar, para
 * que la tarea de máscara pueda cerrarse.
 */
class AraVLSU
{
  public:
    using MemorySender =
        std::function<TransferResult(const VectorMemoryRequest &)>;
    using BoundaryQuery = std::function<MemoryBoundaries(ContextID)>;
    using VrfWakeup = std::function<void(LaneId)>;
    using CompletionSender = std::function<void(const UnitCompletion &)>;
    using AddressCheckSender = std::function<void(CommandKey)>;
    using ProbeSender = std::function<void(const AddressProbe &)>;
    // Fase 4.0-D2: dato de un store enviado con su primer beat.
    using StoreDataSender = std::function<void(
        const TaskKey &, RequestId, const ByteBuffer &)>;
    // Fase 4.0-E: reserva de orden de un bloque de store planificado y su
    // liberación si se descarta sin entregarse.
    using StoreReservationSender =
        std::function<void(const VectorMemoryRequest &)>;
    using StoreReleaseSender = std::function<void(const TaskKey &, RequestId)>;

    // availability puede no tener slices (sin riesgos por rangos); debe
    // sobrevivir a la VLSU, como placement, que sólo atribuye bytes del
    // VRF a grupos en las estadísticas.
    AraVLSU(ClockedObject &owner, const AddressMapper &mapper,
            const VlsuParameters &parameters, unsigned address_bits,
            MemorySender send_memory, BoundaryQuery query_boundaries,
            VrfWakeup wake_vrf, CompletionSender send_completion,
            AddressCheckSender send_address_check, ProbeSender send_probe,
            StoreDataSender send_store_data,
            StoreReservationSender send_store_reservation,
            StoreReleaseSender send_store_release,
            AvailabilityDirectory &availability,
            const LanePlacement &placement);
    ~AraVLSU();

    AraVLSU(const AraVLSU &) = delete;
    AraVLSU &operator=(const AraVLSU &) = delete;

    // Copia la tarea si hay capacidad; Accepted no indica finalización.
    TransferResult acceptTask(const MemoryTask &task);

    // Canal directo de MaskUnit para los predicados (fase 3.2-C).
    InterconnectReceiver &predicateReceiver();

    // Entrada persistente input de la LRF lane_id. Ofrece el input-ésimo
    // acceso publicado y no concedido del bloque activo en esa lane.
    VrfRequestPort vrfPort(LaneId lane_id, uint32_t input);

    // Las respuestas actualizan el estado y programan progreso posterior.
    // No ejecutan recursivamente el siguiente bloque dentro del callback.
    void recvMemoryResponse(const VectorMemoryResponse &response);
    // Aviso del backend: el bloque requestId ya no puede fallar por
    // traducción (fase 3.5-A). Sólo registra el estado y programa progreso.
    void recvTranslated(const TaskKey &task, RequestId request_id);
    // Resultado de la comprobación anticipada de la tarea (fase 4.0-A).
    void recvProbe(const TaskKey &task, bool clean);
    void recvVrfReadResponse(const ReadResponse &response);
    void recvVrfWriteAck(const WriteAck &ack);
    void wakeup();

    // Estado local: el propietario debe consultar también al resto de la VPU.
    bool
    isIdle() const
    {
        return tasks.empty() && !progressEvent.scheduled();
    }

  private:
    /** Receptor de predicados de MaskUnit; reenvía a la VLSU. */
    class PredicateInput : public InterconnectReceiver
    {
      public:
        explicit PredicateInput(AraVLSU &vlsu) : vlsu(vlsu) {}
        bool reserveReception(TransferKey key, TransferKind kind,
                              uint32_t bytes) override;
        void receive(const InterconnectPacket &packet) override;

      private:
        AraVLSU &vlsu;
    };

    /** Actividad de los elementos de una palabra del grupo de datos. */
    struct StoredPredicate
    {
        // Bytes de la palabra, relativos al grupo, y un 0/1 por elemento.
        ByteRange range;
        std::vector<uint8_t> active;
    };

    /** Resultado de preparar el siguiente bloque. */
    enum class PrepareResult
    {
        Ready,
        // Faltan predicados del bloque: se reintenta en otra evaluación.
        WaitPredicates,
        // Ningún elemento activo: se avanzó nextElement sin bloque.
        Skipped,
    };

    // Fases de un bloque. PUBLISH crea las ofertas al VRF; GATHER y
    // SCATTER esperan todas sus respuestas. WAIT_MEMORY espera la única
    // respuesta terminal del backend. Sólo las fases sin operación aceptada
    // pendiente programan progreso (véase hasReadyWork()). Faulted conserva
    // el bloque que falló hasta terminar la tarea; Discard, uno posterior
    // a un fault que se elimina sin efectos.
    enum class Phase
    {
        PublishReads,
        GatherReads,
        SendMemory,
        WaitMemory,
        PublishWrites,
        ScatterWrites,
        NextBlock,
        Faulted,
        Discard,
    };

    // Estado de un acceso por palabra. Offered: visible para su LRF hasta
    // la concesión. Granted: el LRF debe devolver una respuesta terminal.
    enum class AccessPhase
    {
        Idle,
        Offered,
        Granted,
        Done,
    };

    /**
     * Acceso al VRF de una palabra local del bloque. Su accessId es único en
     * la tarea y distinto del requestId del bloque. bufferOffset sitúa sus
     * bytes en el buffer del bloque; no depende del orden de respuestas.
     */
    struct BlockVrfAccess
    {
        LaneId laneId = 0;
        VrfAccess access;
        // Palabra local que consulta la disponibilidad (fase 3.5-B).
        MappedVrfFragment word;
        uint32_t bufferOffset = 0;
        AccessPhase phase = AccessPhase::Idle;
        // Estable desde la publicación hasta la concesión; se conserva hasta
        // la respuesta para mantener la asociación con su productor.
        std::optional<VrfRequest> request;
        Tick eligibleAt = 0;
        Tick publishedAt = 0;
        // Fase 4.0-C: llegada del último byte de la palabra en una carga
        // con entrega por beats; antes no se ofrece al LRF.
        Tick dataReadyAt = 0;
    };

    struct BlockState
    {
        // Mantiene (TaskKey, requestId) hasta cerrar también el VRF. En
        // stores, request.storeData es el buffer de reunión del bloque.
        VectorMemoryRequest request;
        bool splitElement = false;
        // Accesos en orden creciente de bytes; accessId = firstAccessId + i.
        std::vector<BlockVrfAccess> accesses;
        VrfAccessId firstAccessId = InvalidVrfAccessId;
        // Accesos concedidos o publicados cuya respuesta falta.
        std::size_t pendingAccesses = 0;
        // Conserva los bytes de carga hasta recibir todos los WriteAck.
        std::optional<LoadData> load;
        // Inicio de la fase actual, para separar esperas de VRF y memoria.
        Tick phaseStart = 0;
        Phase phase = Phase::SendMemory;
        // Posterior a un fault: no produce efectos y se elimina en cuanto
        // no tiene accesos al VRF ni petición de memoria pendientes.
        bool cancelled = false;
        // El backend tradujo todos sus fragmentos sin fault (fase 3.5-A).
        bool translated = false;
        // Fase 4.0-D2: store aceptado por el backend con su primer beat;
        // su dato se entrega al completar la reunión.
        bool earlySent = false;
    };

    struct TaskState
    {
        MemoryTask task;
        MemoryBlockLimits limits;
        uint32_t elementBytes = 0;
        // Índice absoluto dentro del vector, no relativo a vstart.
        uint32_t nextElement = 0;
        // Contadores separados; un retry no consume identificadores nuevos.
        RequestId nextRequestId = 0;
        VrfAccessId nextAccessId = 0;
        // Bloques planificados y aún no cerrados, en orden de elementos.
        std::deque<BlockState> blocks;
        std::optional<FaultInfo> fault;
        // Posterior a un fault (fase 3.4-B): no planifica ni tiene efectos.
        bool cancelled = false;
        // Predicación: palabras del grupo de datos que enviará MaskUnit,
        // recibidas, reservadas y guardadas en orden creciente.
        uint32_t predicateWords = 0;
        uint32_t predicatesReceived = 0;
        uint32_t predicatesReserved = 0;
        std::deque<StoredPredicate> predicates;
        // Ya se informó al sequencer de que sus direcciones no fallan.
        bool addressesReported = false;
        // Comprobación anticipada (fase 4.0-A): pendiente y, al terminar,
        // si ninguna página falló.
        bool probePending = false;
        bool probeClean = false;
        Tick probeSince = 0;
        // Ráfaga en curso (fase 4.0-B): inicio virtual, bytes que abarca
        // e identidad. Los bloques que caben enteros en ella le pertenecen.
        struct Burst
        {
            Addr start = 0;
            uint64_t bytes = 0;
            BurstId id = InvalidBurstId;
        };
        std::optional<Burst> burst;
        BurstId nextBurstId = 0;
    };

    ModuleStats stats;
    statistics::Scalar loadTasks;
    statistics::Scalar storeTasks;
    statistics::Scalar loadElements;
    statistics::Scalar storeElements;
    statistics::Scalar loadBytes;
    statistics::Scalar storeBytes;
    statistics::Scalar blocks;
    statistics::Scalar splitElementBlocks;
    statistics::Distribution blockBytes;
    statistics::Distribution blockVrfAccesses;
    statistics::Scalar memoryRequests;
    statistics::Scalar memoryRetries;
    statistics::Scalar earlyStoreRequests;
    statistics::Scalar memoryTicks;
    statistics::Scalar vrfReadsGranted;
    statistics::Scalar vrfWritesGranted;
    // Bytes de palabras leídas (stores) y escritas (cargas) en el VRF, por
    // grupo propietario de la palabra (fase 3.7-C).
    statistics::Vector vrfReadBytes;
    statistics::Vector vrfWriteBytes;
    statistics::Scalar vrfGatherTicks;
    statistics::Scalar vrfScatterTicks;
    statistics::Scalar maskedOffBlocks;
    statistics::Scalar inactiveElements;
    statistics::Scalar predicateWaitCycles;
    statistics::Scalar predicateRetries;
    statistics::Scalar discardedPredicates;
    statistics::Scalar cancelledTasks;
    statistics::Scalar peakTasks;
    statistics::Scalar rangeWaitCycles;
    statistics::Scalar beatWaitCycles;
    statistics::Scalar bursts;
    statistics::Scalar burstBlocks;
    statistics::Scalar earlyAddressChecks;
    statistics::Scalar earlyAddressCheckFallbacks;
    statistics::Scalar earlyAddressCheckTicks;
    ClockedObject &owner;
    const AddressMapper &mapper;
    const VlsuParameters &parameters;
    Addr addressMask;
    MemorySender sendMemory;
    BoundaryQuery queryBoundaries;
    VrfWakeup wakeVrf;
    CompletionSender sendCompletion;
    AddressCheckSender sendAddressCheck;
    ProbeSender sendProbe;
    StoreDataSender sendStoreData;
    StoreReservationSender sendStoreReservation;
    StoreReleaseSender sendStoreRelease;
    AvailabilityDirectory &availability;
    const LanePlacement &placement;
    // Tareas aceptadas, en orden de programa.
    std::deque<TaskState> tasks;
    PredicateInput predicateInput;
    // Un solo evento evita duplicar reintentos y no depende de actividad CPU.
    EventFunctionWrapper progressEvent;

    std::optional<VrfOffer> peekOffer(LaneId lane_id, uint32_t input) const;
    BlockState &blockOfAccess(const VrfAccessKey &key);
    BlockVrfAccess &findAccess(BlockState &block, const VrfAccessKey &key,
                               AccessPhase phase);
    void recvVrfGrant(const VrfAccessKey &key);
    void validateTask(const MemoryTask &task) const;
    // Páginas de todo el rango activo de una tarea unit-stride.
    AddressProbe makeProbe(const TaskState &state) const;
    TaskState *findTask(CommandKey command);
    std::size_t blocksInFlight() const;
    std::size_t predicatesInUse() const;
    // Tarea que forma bloques: la más antigua con elementos por planificar.
    std::optional<std::size_t> planner() const;
    PrepareResult prepareBlock(TaskState &state);
    // Asigna el bloque a la ráfaga en curso o empieza una (fase 4.0-B).
    void assignBurst(TaskState &state, VectorMemoryRequest &request,
                     bool split_element);
    bool predicatesCover(const TaskState &state, uint32_t first_byte,
                         uint32_t end_byte) const;
    bool elementActive(const TaskState &state, uint32_t element) const;
    void releasePredicates(TaskState &state);
    bool reservePredicate(const TransferKey &key, TransferKind kind);
    void receivePredicate(const InterconnectPacket &packet);
    // Empieza la fase GATHER o SCATTER del bloque y ofrece los accesos que
    // la disponibilidad ya permite.
    void publishAccesses(const TaskState &state, BlockState &block,
                         bool write);
    // Ofrece los accesos aún retenidos que ya pueden leer o escribir su
    // palabra.
    void offerAccesses(const TaskState &state, BlockState &block);
    bool accessAllowed(const TaskState &state,
                       const BlockVrfAccess &access) const;
    static bool hasHeldAccesses(const BlockState &block);
    // Fase 4.0-D2: store que ya tiene su primer beat y aún no se envió.
    bool earlySendReady(const BlockState &block) const;
    void sendEarly(BlockState &block);
    // Entrega el dato de un store adelantado y pasa a esperar memoria.
    void supplyEarlyData(BlockState &block);
    // Libera en la disponibilidad los elementos [first, end) de la tarea,
    // que ningún bloque tocará (fase 3.5-B).
    void releaseElements(const TaskState &state, uint32_t first, uint32_t end);
    // Un paso de un bloque en una fase que no espera respuesta. Devuelve
    // false si el backend pidió reintentar y los posteriores deben esperar.
    bool stepBlock(const TaskState &state, BlockState &block);
    bool hasReadyWork() const;
    bool canPlan() const;
    bool canFinish(const TaskState &state) const;
    // Todas las direcciones de la tarea están traducidas sin fault, o su
    // comprobación anticipada pasó, y aún no se ha informado al sequencer.
    static bool addressesReady(const TaskState &state);
    void evaluate();
    void handleMemoryTransfer(BlockState &block, TransferResult result);
    void cancelAfterFault(TaskState &faulted);
    void cancelBlock(BlockState &block);
    void closeBlock(const BlockState &block);
    // Construye la finalización; el llamante elimina la tarea y notifica.
    UnitCompletion finish(TaskState &state);
};

} // namespace gem5::vector_engine

#endif // __CPU_VECTOR_ENGINE_VPU_VLSU_ARA_VLSU_HH__
