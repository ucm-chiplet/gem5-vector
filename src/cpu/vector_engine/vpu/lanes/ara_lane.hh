// SPDX-License-Identifier: BSD-3-Clause

#ifndef __CPU_VECTOR_ENGINE_VPU_LANES_ARA_LANE_HH__
#define __CPU_VECTOR_ENGINE_VPU_LANES_ARA_LANE_HH__

#include <array>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "cpu/vector_engine/common/lane_completion.hh"
#include "cpu/vector_engine/common/module_stats.hh"
#include "cpu/vector_engine/common/operation_traits.hh"
#include "cpu/vector_engine/vpu/interconnect/vector_interconnect.hh"
#include "cpu/vector_engine/vpu/lanes/alu.hh"
#include "cpu/vector_engine/vpu/lanes/fpu.hh"
#include "cpu/vector_engine/vpu/register_file/address_mapper.hh"
#include "cpu/vector_engine/vpu/register_file/word_availability.hh"
#include "enums/ByteOrder.hh"

namespace gem5::vector_engine
{

/**
 * Lane con contextos acotados para fragmentos de tareas aritméticas.
 * Puede solapar lectura, cálculo y writeback de fragmentos de varias
 * instrucciones. Sin chaining por rangos, el scoreboard del sequencer
 * garantiza que no comparten registros con riesgo RAW, WAR ni WAW.
 *
 * Con chaining por rangos (fase 3.3-A), el sequencer deja iniciar un
 * consumidor aritmético con RAW sobre un productor aritmético. Antes de
 * publicar cada lectura, el flujo consulta la WordAvailability de su
 * slice y no reserva entrada mientras un comando anterior tenga pendiente
 * la escritura de esos bytes, como el operand requester de Ara. Con el
 * mapeo actual y operandos de igual EEW, productor y consumidor de una
 * palabra son fragmentos de esta misma lane. La espera no puede
 * bloquearse: las dependencias sólo apuntan a comandos anteriores y, en
 * cada clase, contextos, flujos, unidad y resultados avanzan en orden de
 * edad, así que el comando más antiguo sin terminar siempre progresa. Con
 * PerClass, un consumidor de una clase admitido antes que parte de su
 * productor de la otra espera en la cabeza de su flujo sin retener
 * recursos de esa otra clase. Mientras espera, la lane se
 * evalúa en cada ciclo y cuenta rangeWaitCycles.
 *
 * Con WAR (3.3-B) o WAW (3.3-B2) por rangos, el writeback de un fragmento
 * no se ofrece al LRF mientras un comando anterior tenga pendiente una
 * lectura o escritura de sus bytes destino; la lane cuenta esa espera en
 * rangeWriteWaitCycles. El resultado conserva su buffer y crédito hasta
 * el WriteAck, sin ocupar un puerto del LRF mientras no sea elegible.
 * Con la política result de WAR, además, el fragmento no
 * lee sus operandos hasta que cada lector anterior de su palabra destino
 * haya escrito su propio resultado de esos elementos, como en Ara. El
 * escritor sólo espera a lectores más antiguos: en su clase, sus lecturas
 * se pidieron antes; en la otra clase, avanzan con recursos propios.
 *
 * Los contextos se ordenan por admisión. Con admisión Shared (hito 2), los
 * contextos son comunes a todas las clases y el distribuidor entrega en
 * cada lane las tareas en orden de inicio y los fragmentos de cada tarea
 * en orden, así que la admisión coincide con la antigüedad del fragmento.
 * Con PerClass (fase 3.3-A2), cada clase tiene su propio conjunto de
 * contextos y el orden de inicio se respeta dentro de cada clase: un
 * fragmento ALU puede admitirse antes que fragmentos FPU de una tarea
 * anterior. Los flujos y la emisión ya recorren sólo su clase, así que la
 * antigüedad dentro de la clase sigue fijando su orden.
 *
 * Cada fragmento pertenece a una clase de unidad (grupo de ALUs o FPU),
 * según la ficha de su operación. Cada clase tiene sus colas de operandos
 * y sus buffers de resultados, como las colas por unidad de Ara: una
 * división FP retenida no ocupa los créditos de las ALUs.
 *
 * Lectura desacoplada (fase 3.1, como AluA/AluB/MfpuC en Ara): cada operando
 * de cada clase tiene un flujo de lectura propio con una cola de
 * operandEntriesPerSource entradas. Hay tres por clase: LHS (vs2), RHS
 * (vs1 o escalar) y ACC, el valor previo de vd que leen las operaciones
 * de multiplicación-acumulación (fase 3.1-B). El flujo ACC sólo visita
 * los fragmentos que lo necesitan; para los demás el operando se da por
 * servido al admitirlos y no ocupa entrada. Cada flujo recorre los
 * fragmentos de su clase en orden de admisión, reserva una entrada y
 * publica su lectura al VRF, con a lo sumo una oferta abierta; al
 * concederse, publica la del fragmento siguiente para el ciclo siguiente.
 * Así un operando puede ir por delante del otro cuando ambos chocan en un
 * banco. Un fragmento pasa
 * a ejecutarse cuando tiene todos sus operandos, y libera sus entradas al
 * entrar en la unidad. No puede bloquearse: los flujos sirven y la unidad
 * consume en el mismo orden, así que lo que le falta al fragmento más
 * antiguo de la clase siempre se puede leer. Saltar en ACC los fragmentos
 * que no lo usan no rompe ese orden: las entradas de ACC las ocupan los
 * fragmentos más antiguos de la clase que sí lo usan. El escalar
 * capturado ocupa su entrada de RHS replicado, sin leer el VRF. Un
 * resultado se reserva antes de enviar a una unidad.
 *
 * En cada ciclo se inicia como máximo un bundle por clase, en orden de
 * admisión dentro de la clase: un fragmento joven no adelanta a otro de su
 * clase que aún reúne operandos, pero sí a uno de la otra clase. Esto no
 * reordena el inicio de instrucciones, que sigue siendo FIFO en el
 * sequencer. Un bundle ALU va a la instancia de menor índice que lo acepte.
 * Contextos, puertos del VRF y writeback siguen siendo compartidos.
 *
 * El LRF ve un puerto por flujo de lectura (AluA, AluB, AluC, FpuA, FpuB,
 * FpuC) y un puerto de escritura por contexto. Cada retorno se localiza
 * por su clave, nunca por orden de llegada.
 * Sólo WriteAck permite completar el fragmento y liberar su resultado.
 * Las fuentes de cada fragmento, incluido el acumulador, se leen antes de
 * escribir su destino; los rangos de otros fragmentos de la tarea son
 * disjuntos, incluso con alias legal de igual ancho. No hay bypass entre
 * unidades: el consumidor encadenado lee del VRF.
 *
 * El accessId de cada acceso al VRF es fragmentId * 4 + papel, único
 * dentro de su TaskKey y de esta lane sin necesidad de contadores.
 *
 * Predicación (fase 3.2). Un fragmento de un comando enmascarado necesita
 * los bits de v0 de sus elementos, que MaskUnit lee en la lane que posee
 * v0 y envía como TransferKind::Predicate. La lane los guarda en su cola
 * de predicados (predicateEntries entradas, comunes a ALU y FPU), con la
 * clave (comando, primer byte destino del fragmento): la entrada se
 * reserva al aceptar la red el paquete y se libera cuando el fragmento lo
 * toma, justo antes de entrar en la unidad, como la cola de máscara de
 * cada unidad en Ara. Puede llegar antes que su fragmento.
 *
 * Un fragmento enmascarado no entra en la unidad sin su predicado; espera
 * en orden dentro de su clase (maskWaitCycles). La unidad no calcula los
 * elementos inactivos ni acumula sus flags, y el writeback sólo habilita
 * los bytes activos: los inactivos conservan su valor (mu, y también con
 * ma, que RVV permite). Una palabra sin elementos activos se escribe sin
 * bytes habilitados, para cerrar su orden de WAR/WAW. Progreso: MaskUnit
 * envía a cada lane en orden de tarea y palabra, que es el orden en que
 * cada clase consume; un predicado retenido en la cola pertenece a un
 * fragmento cuyos anteriores de su clase ya tienen el suyo, así que la
 * cola siempre acaba liberándose.
 *
 * Propietario, mapper, LRF y receptor sobreviven al módulo hasta isIdle().
 * Las respuestas se consumen sin rechazo porque su recepción está reservada.
 */
class AraLane
{
  public:
    // Operandos con flujo de lectura propio por clase (LHS, RHS, ACC) y
    // puertos de lectura que presenta la lane: un flujo por operando y
    // clase (ALU y FPU). VectorEngine los usa para dimensionar el LRF.
    static constexpr std::size_t SourceRoles = 3;
    static constexpr std::size_t ReadStreamPorts = 2 * SourceRoles;

    using VrfWakeup = std::function<void()>;
    using CompletionSender = std::function<void(const LaneCompletion &)>;

    AraLane(ClockedObject &owner, const AddressMapper &mapper,
            const LaneParameters &parameters, LaneId lane_id,
            ByteOrder target_byte_order, VrfWakeup wake_vrf,
            CompletionSender send_completion);
    ~AraLane();
    AraLane(const AraLane &) = delete;
    AraLane &operator=(const AraLane &) = delete;

    // Un puerto estable por contexto y papel; se enlazan durante construcción.
    std::vector<VrfRequestPort> vrfPorts();
    // Cola de predicados de la lane (fase 3.2). Recibe los paquetes
    // Predicate de la red y las entregas locales de MaskUnit.
    InterconnectReceiver &predicateReceiver();
    // Sólo construcción: activa la consulta de disponibilidad por palabra
    // (riesgos por rangos). range_war y release fijan la condición de los
    // escritores con WAR. La slice debe sobrevivir a la lane.
    void attachAvailability(const WordAvailability &slice, bool range_war,
                            WarRelease release);
    TransferResult acceptTask(const LaneTask &task);
    void recvVrfReadResponse(const ReadResponse &response);
    void recvVrfWriteAck(const WriteAck &ack);
    void wakeup();
    bool isIdle() const;

  private:
    /** Receptor de predicados; reenvía a la lane. */
    class PredicateQueue : public InterconnectReceiver
    {
      public:
        explicit PredicateQueue(AraLane &lane) : lane(lane) {}
        bool reserveReception(TransferKey key, TransferKind kind,
                              uint32_t bytes) override;
        void receive(const InterconnectPacket &packet) override;

      private:
        AraLane &lane;
    };
    /** Bits de v0 recibidos para un fragmento que aún no los ha tomado. */
    struct StoredPredicate
    {
        // Bytes de v0 que llegaron, relativos a v0: el bit del elemento e
        // es el bit e - 8 * maskBytes.offset de bits.
        ByteRange maskBytes;
        ByteBuffer bits;
    };
    // (comando, destinationRange.offset del fragmento).
    using PredicateKey = std::pair<CommandKey, uint32_t>;

    enum class Phase
    {
        Prepare,
        Read,
        Execute,
        WaitExecution,
        Write,
        Finish
    };
    // Los tres primeros papeles son operandos con flujo de lectura propio
    // y sirven de índice en los arrays de tamaño SourceRoles.
    enum class AccessRole : std::size_t
    {
        Lhs = 0,
        Rhs = 1,
        Acc = 2,
        Destination = 3
    };
    static constexpr std::array<AccessRole, SourceRoles> SourceRoleList{
        AccessRole::Lhs, AccessRole::Rhs, AccessRole::Acc};
    struct PendingVrfAccess
    {
        VrfRequest request;
        Tick eligibleAt;
        Tick publishedAt;
        bool granted = false;
    };
    /**
     * Flujo de lectura de un operando de una clase. held cuenta las
     * entradas de su cola ocupadas (lectura publicada, en vuelo o dato
     * esperando a la unidad). offer es la única lectura publicada y aún no
     * concedida, del fragmento en offerContext.
     */
    struct OperandStream
    {
        uint32_t held = 0;
        std::optional<PendingVrfAccess> offer;
        std::size_t offerContext = 0;
    };
    /**
     * Colas y esperas de una clase de unidad en esta lane. Los contadores
     * separan la espera de operandos (lectura), de resultados (writeback)
     * y los rechazos de la unidad (cálculo).
     */
    struct UnitClassState : public statistics::Group
    {
        UnitClassState(statistics::Group *parent, const std::string &name,
                       const ExecutionParameters &parameters);

        const ExecutionParameters &parameters;
        ModuleStats lhsBuffers;
        ModuleStats rhsBuffers;
        ModuleStats accBuffers;
        ModuleStats resultBuffers;
        statistics::Scalar operandWaitCycles;
        statistics::Scalar rangeWaitCycles;
        statistics::Scalar rangeWriteWaitCycles;
        statistics::Scalar resultWaitCycles;
        statistics::Scalar maskWaitCycles;
        statistics::Scalar admissionRetries;
        statistics::Scalar executionRetries;
        std::array<OperandStream, SourceRoles> streams;
        uint32_t resultBundles = 0;

        ModuleStats &buffers(AccessRole role);
    };
    struct LaneFragmentState
    {
        LaneTask task;
        // Orden de admisión en esta lane; fija la prioridad de inicio.
        uint64_t admission = 0;
        // Clase de unidad que ejecuta el fragmento, fijada al admitirlo
        // con laneExecutionUnit y la integerMultiplyUnit de la lane.
        ExecutionClass unit = ExecutionClass::IntegerAlu;
        Phase phase = Phase::Prepare;
        ExecutionBundle bundle;
        // Por operando: su flujo ya lo atendió (requested, no vuelve a
        // false), ocupa una entrada de la cola (held, hasta entrar en la
        // unidad), la lectura concedida espera respuesta (inFlight) o el
        // dato está en el bundle (ready). Un operando que el fragmento no
        // usa (ACC sin acumulador) nace requested y ready, sin entrada.
        std::array<bool, SourceRoles> requested{};
        std::array<bool, SourceRoles> held{};
        std::array<std::optional<VrfAccessKey>, SourceRoles> inFlight;
        std::array<bool, SourceRoles> ready{};
        // Palabra local de cada operando leído del VRF, calculada una vez
        // al admitir el fragmento y sólo con chaining por rangos: la
        // consulta de disponibilidad se repite cada ciclo de espera.
        std::array<std::optional<MappedVrfFragment>, SourceRoles>
            sourceWords;
        // Palabra local del destino, con el mismo criterio.
        std::optional<MappedVrfFragment> destinationWord;
        bool resultReserved = false;
        std::optional<ExecutionResult> result;
        std::optional<PendingVrfAccess> writeback;
        // El writeback existe pero no se ofrece al LRF: un comando
        // anterior aún no ha leído su palabra destino (WAR por rangos).
        bool writebackHeld = false;
        // Fragmento enmascarado: ya tomó su predicado de la cola. Desde
        // entonces bundle.active y writeEnable describen sus elementos.
        bool predicateTaken = false;
        // Bytes del destino que escribe: los de los elementos activos.
        ByteEnable writeEnable;
    };

    ModuleStats stats;
    // Phase accounting within the result reservation, not another resource.
    ModuleStats writebacks;
    statistics::Scalar vrfReads;
    statistics::Scalar vrfWrites;
    statistics::Scalar predicatesReceived;
    statistics::Scalar inactiveElements;
    statistics::Scalar emptyWrites;
    statistics::Scalar predicateRetries;
    UnitClassState aluClass;
    UnitClassState fpuClass;
    ClockedObject &owner;
    const AddressMapper &mapper;
    const LaneParameters &parameters;
    const LaneId laneId;
    const ByteOrder targetByteOrder;
    VrfWakeup wakeVrf;
    CompletionSender sendCompletion;
    // Nulo sin riesgos por rangos: toda lectura y escritura está libre.
    const WordAvailability *availability = nullptr;
    // Política result de WAR: las lecturas de un escritor esperan a que
    // sus lectores anteriores escriban su resultado (momento de Ara).
    bool warResultGating = false;
    std::vector<std::optional<LaneFragmentState>> contexts;
    uint64_t nextAdmission = 0;
    PredicateQueue predicateQueue;
    std::map<PredicateKey, StoredPredicate> predicates;
    // Entradas reservadas o con datos; no superan predicateEntries.
    uint32_t predicateEntriesInUse = 0;
    // Instancias independientes; unique_ptr porque Alu no se puede mover.
    std::vector<std::unique_ptr<Alu>> alus;
    Fpu fpu;
    EventFunctionWrapper progressEvent;

    void validateTask(const LaneTask &task) const;
    static VrfAccess makeAccess(const LaneFragmentKey &fragment,
                                AccessRole role, LaneId lane,
                                const VectorRegRef &reg,
                                const ByteRange &range);
    std::vector<std::size_t> orderedContexts() const;
    // Posiciones [first, last) de contexts que puede ocupar un fragmento de
    // la clase: toda la lane con admisión Shared, las de su clase con
    // PerClass.
    std::pair<std::size_t, std::size_t>
    contextRange(ExecutionClass unit) const;
    UnitClassState &unitClass(ExecutionClass unit);
    const UnitClassState &unitClass(ExecutionClass unit) const;
    void issue(const std::vector<std::size_t> &order, ExecutionClass unit);
    bool reservePredicate(TransferKind kind, uint32_t bytes);
    void receivePredicate(const InterconnectPacket &packet);
    // Toma de la cola el predicado del fragmento si ya ha llegado.
    bool takePredicate(LaneFragmentState &state);
    void tryExecute(LaneFragmentState &state);
    TransferResult sendToUnit(const LaneFragmentState &state);
    bool operandsHeld(const LaneFragmentState &state) const;
    static bool usesOperand(const LaneTask &task, AccessRole role);
    static bool operandsReady(const LaneFragmentState &state);
    static bool noReadsInFlight(const LaneFragmentState &state);
    std::optional<std::size_t>
    nextStreamTarget(ExecutionClass unit, AccessRole role) const;
    bool streamCanAdvance(ExecutionClass unit, AccessRole role) const;
    std::optional<VrfAccess> operandRead(const LaneFragmentState &state,
                                         AccessRole role) const;
    bool operandAvailable(const LaneFragmentState &state,
                          AccessRole role) const;
    // WAR por rangos: ningún comando anterior lee aún la palabra destino.
    bool destinationWritable(const LaneFragmentState &state) const;
    void advanceStream(ExecutionClass unit, AccessRole role);
    void releaseOperands(LaneFragmentState &state);
    std::optional<VrfOffer> peekStream(ExecutionClass unit,
                                       AccessRole role) const;
    void recvStreamGrant(ExecutionClass unit, AccessRole role,
                         const VrfAccessKey &key);
    std::optional<VrfOffer> peekWriteback(std::size_t context) const;
    void recvWritebackGrant(std::size_t context, const VrfAccessKey &key);
    void evaluate();
    void recvExecutionResult(const ExecutionResult &result);
    void finish(std::size_t context);
};

} // namespace gem5::vector_engine

#endif // __CPU_VECTOR_ENGINE_VPU_LANES_ARA_LANE_HH__
