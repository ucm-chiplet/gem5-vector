// SPDX-License-Identifier: BSD-3-Clause

#ifndef __CPU_VECTOR_ENGINE_VPU_LANES_ARA_LANE_HH__
#define __CPU_VECTOR_ENGINE_VPU_LANES_ARA_LANE_HH__

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "cpu/vector_engine/common/lane_completion.hh"
#include "cpu/vector_engine/common/module_stats.hh"
#include "cpu/vector_engine/common/operation_traits.hh"
#include "cpu/vector_engine/vpu/lanes/alu.hh"
#include "cpu/vector_engine/vpu/lanes/fpu.hh"
#include "cpu/vector_engine/vpu/register_file/address_mapper.hh"
#include "enums/ByteOrder.hh"

namespace gem5::vector_engine
{

/**
 * Lane con contextos acotados para fragmentos de tareas aritméticas.
 * Puede solapar lectura, cálculo y writeback de fragmentos de varias
 * instrucciones independientes; el scoreboard del sequencer garantiza que
 * no comparten registros con riesgo RAW, WAR ni WAW.
 *
 * Los contextos se ordenan por admisión. El distribuidor entrega en cada
 * lane las tareas en orden de inicio y los fragmentos de cada tarea en
 * orden, así que la admisión coincide con la antigüedad del fragmento.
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
 * disjuntos, incluso con alias legal de igual ancho. No se introduce
 * chaining ni predicación.
 *
 * El accessId de cada acceso al VRF es fragmentId * 4 + papel, único
 * dentro de su TaskKey y de esta lane sin necesidad de contadores.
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
    TransferResult acceptTask(const LaneTask &task);
    void recvVrfReadResponse(const ReadResponse &response);
    void recvVrfWriteAck(const WriteAck &ack);
    void wakeup();
    bool isIdle() const;

  private:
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
        statistics::Scalar resultWaitCycles;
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
        // Clase de unidad que ejecuta el fragmento, fijada al admitirlo.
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
        bool resultReserved = false;
        std::optional<ExecutionResult> result;
        std::optional<PendingVrfAccess> writeback;
    };

    ModuleStats stats;
    // Phase accounting within the result reservation, not another resource.
    ModuleStats writebacks;
    statistics::Scalar vrfReads;
    statistics::Scalar vrfWrites;
    UnitClassState aluClass;
    UnitClassState fpuClass;
    ClockedObject &owner;
    const AddressMapper &mapper;
    const LaneParameters &parameters;
    const LaneId laneId;
    const ByteOrder targetByteOrder;
    VrfWakeup wakeVrf;
    CompletionSender sendCompletion;
    std::vector<std::optional<LaneFragmentState>> contexts;
    uint64_t nextAdmission = 0;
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
    UnitClassState &unitClass(ExecutionClass unit);
    const UnitClassState &unitClass(ExecutionClass unit) const;
    void issue(const std::vector<std::size_t> &order, ExecutionClass unit);
    void tryExecute(LaneFragmentState &state);
    TransferResult sendToUnit(const LaneFragmentState &state);
    bool operandsHeld(const LaneFragmentState &state) const;
    static bool usesOperand(const LaneTask &task, AccessRole role);
    static bool operandsReady(const LaneFragmentState &state);
    static bool noReadsInFlight(const LaneFragmentState &state);
    std::optional<std::size_t>
    nextStreamTarget(ExecutionClass unit, AccessRole role) const;
    bool streamCanAdvance(ExecutionClass unit, AccessRole role) const;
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
