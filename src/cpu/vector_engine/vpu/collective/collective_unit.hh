// Copyright (c) 2026 Félix Garcia Narocki (UCM)
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __CPU_VECTOR_ENGINE_VPU_COLLECTIVE_COLLECTIVE_UNIT_HH__
#define __CPU_VECTOR_ENGINE_VPU_COLLECTIVE_COLLECTIVE_UNIT_HH__

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include "cpu/vector_engine/common/backend_task.hh"
#include "cpu/vector_engine/common/lane_placement.hh"
#include "cpu/vector_engine/common/module_stats.hh"
#include "cpu/vector_engine/common/unit_completion.hh"
#include "cpu/vector_engine/vpu/interconnect/vector_interconnect.hh"
#include "cpu/vector_engine/vpu/register_file/address_mapper.hh"
#include "cpu/vector_engine/vpu/register_file/availability_directory.hh"
#include "cpu/vector_engine/vpu/register_file/vrf_port.hh"
#include "cpu/vector_engine/vpu/register_file/word_availability.hh"
#include "enums/ByteOrder.hh"
#include "sim/clocked_object.hh"
#include "sim/eventq.hh"

namespace gem5::vector_engine
{

/**
 * Forma de la combinación entre lanes de un trabajo colectivo sin orden
 * (fases 3.6-C y 3.7-C). Separa el algoritmo de reducción del transporte:
 * dice a qué nodo envía cada lane su parcial y cuántas contribuciones
 * espera, pero no cómo viajan.
 *
 * Es un único plan en dos niveles, sobre los grupos de LanePlacement:
 *
 * 1. **Dentro del grupo.** Árbol binario como el de Ara (valu.sv,
 *    INTER_LANES_REDUCTION) entre las n lanes del grupo, numeradas
 *    relativas a la raíz del grupo: rel = (posición - posición raíz) mod n.
 *    En el paso s, la lane con rel múltiplo impar de 2^s envía a
 *    rel - 2^s. Tras log2(n) pasos el parcial del grupo queda en su raíz.
 * 2. **Entre grupos.** El mismo árbol entre las raíces de los C grupos,
 *    numerados relativos al grupo de la raíz global. Tras log2(C) pasos
 *    el resultado queda en la raíz global.
 *
 * La raíz de cada grupo es la lane que ocupa en él la misma posición que
 * la raíz global en el suyo, como hace AraXL con la lane 0 de cada
 * clúster. Con N no potencia de dos, los hijos que no existen se omiten.
 *
 * Con un único grupo el segundo nivel no tiene pasos y el plan es el
 * árbol de Ara de la 3.6-C, con rel = (lane - root) mod N. Con varios
 * grupos, sólo los envíos del segundo nivel cruzan entre grupos: C - 1
 * contribuciones por trabajo, en lugar de las que dé un árbol plano.
 *
 * Orden: el plan sólo sirve para combinaciones sin orden. Un orden
 * Sequential (reducciones FP ordenadas) recorrería los elementos en orden
 * de índice, grupo a grupo; queda para la fase 4.4. Una plantilla T1
 * (anillo) sustituiría esta clase sin cambiar CollectiveUnit.
 */
class CollectiveCombinePlan
{
  public:
    /** placement debe sobrevivir al plan; root, una lane existente. */
    CollectiveCombinePlan(const LanePlacement &placement, LaneId root);

    LaneId
    root() const
    {
        return rootLane;
    }
    /** Lane a la que envía su parcial; vacío en la raíz global. */
    std::optional<LaneId> parent(LaneId lane) const;
    /** Número de contribuciones que recibe y combina esa lane. */
    uint32_t children(LaneId lane) const;
    /**
     * Pasos de la combinación entre lanes: los del árbol del grupo más
     * grande más los del árbol entre grupos.
     */
    uint32_t depth() const;

  private:
    const LanePlacement &placement;
    const LaneId rootLane;
    const ClusterId rootCluster;
    const uint32_t rootIndex;

    /** Raíz del grupo: la lane en la posición de la raíz global. */
    LaneId clusterRoot(ClusterId cluster) const;
    /** Posición relativa a la raíz de su grupo. */
    uint32_t localRelative(LaneId lane) const;
    /** Grupo relativo al de la raíz global. */
    uint32_t clusterRelative(ClusterId cluster) const;
};

/**
 * Unidad de trabajos colectivos (fase 3.6-C): reúne en un valor los
 * elementos de un grupo repartidos por todas las lanes. Es la estructura
 * que usarán las reducciones de los hitos 4 y 5 (vredsum, vfredusum…) y
 * vcpop.m/vfirst.m. **Ningún comando la activa todavía**: AraSequencer no
 * crea CollectiveTask hasta que una familia la adopte con su propuesta.
 *
 * Como SlideUnit y MaskUnit, es una unidad global con un agente por lane.
 * Cada agente lee las palabras de su lane en su LRF y guarda el parcial.
 * Ara hace la fase local en la ALU o la MFPU de cada lane; aquí la hace el
 * combinador del agente, con su propia latencia, para no tocar el
 * pipeline de las lanes antes de tener una instrucción que lo ejercite.
 * Esta ubicación es provisional: al activar la primera reducción (fase
 * 4.4), vs2 se leerá por las colas de operandos de la lane, la fase local
 * pasará a la ALU o la MFPU y el paso entre lanes ocupará el recurso de
 * slides, como la SLDU de Ara. Este agente quedará como orquestador de la
 * fase entre lanes y del final; el peticionario Collective y
 * combineLatency desaparecerán. Hasta entonces, los tiempos de reducción
 * no son comparables con Ara (véase el documento de la fase 3.6-C).
 *
 * Fases de un trabajo:
 *
 * 1. **Dentro de la lane.** El agente lee en orden cada palabra fuente de
 *    [vstart, vl) que posee su lane y combina sus elementos (SEW) con el
 *    parcial. La lane que posee seed[0] lo lee y lo combina igual. Una
 *    lane sin elementos tiene parcial vacío, que no altera la combinación.
 * 2. **Entre lanes.** Cuando ha combinado todas sus palabras y todas las
 *    contribuciones de sus hijos, una lane envía su parcial a su padre
 *    según CollectiveCombinePlan (dentro de su grupo y, desde la raíz del
 *    grupo, a otro grupo), por VectorInterconnect con la clase
 *    TransferKind::Contribution y TransferKey = (TaskKey, lane origen).
 * 3. **Final.** La raíz es la lane que posee el elemento 0 del destino
 *    vectorial (o de source si el destino es escalar). Con destino
 *    vectorial escribe el elemento 0 de vd, sólo sus SEW/8 bytes: el resto
 *    es tail y se conserva, válido con vta=0 y vta=1. Con destino escalar
 *    adapta el valor (extensión de signo hasta XLEN) y lo devuelve en
 *    UnitCompletion::scalarValue (contrato de la 3.2-D).
 *
 * Recursos finitos y ciclo de vida:
 *
 * - sourceBuffersPerLane palabras leídas o en lectura por lane, que se
 *   liberan al combinarlas.
 * - Un combinador por lane, ocupado combineLatency ciclos por palabra o
 *   contribución.
 * - Un hueco de recepción por hijo del plan (como mucho depth()), dentro
 *   del estado de la tarea: reserveReception sólo acepta contribuciones
 *   esperadas, una vez cada una. Se libera al combinarla.
 * - Una tarea activa a la vez; otra recibe Retry.
 *
 * Progreso: un nodo sólo espera a sus hijos, que no dependen de él, y la
 * recepción ya está reservada; la red no puede bloquear un envío para
 * siempre. Las esperas de disponibilidad apuntan sólo a comandos
 * anteriores.
 *
 * Disponibilidad por palabras: con checkAvailability, una lectura sólo se
 * publica si su palabra es readable y la escritura final si es writable,
 * como en SlideUnit. El registro del comando en WordAvailability lo hará
 * openCommandRanges cuando exista su payload.
 *
 * Fuera de esta versión, y rechazado por validateTask: operaciones FP y de
 * máscara, orden Sequential, predicación (vm=0, que añadiría un consumidor
 * Collective a MaskUnit) y vstart != 0 (ilegal en RVV para reducciones).
 *
 * Identidades: VrfAccessKey usa requester Collective; accessId 2k lee la
 * palabra fuente k (la semilla es la última) y 1 escribe el resultado.
 * Las respuestas se localizan por clave, nunca por orden. Propietario,
 * mapper, red, LRF y receptores sobreviven a la unidad hasta isIdle().
 */
class CollectiveUnit
{
  public:
    using VrfWakeup = std::function<void(LaneId)>;
    using CompletionSender = std::function<void(const UnitCompletion &)>;

    // availability puede no tener slices (sin riesgos por rangos).
    // placement da los grupos del plan de combinación y debe sobrevivir.
    CollectiveUnit(ClockedObject &owner, const AddressMapper &mapper,
                   const LanePlacement &placement,
                   const CollectiveParameters &parameters,
                   VectorInterconnect &network,
                   AvailabilityDirectory &availability,
                   ByteOrder target_byte_order, VrfWakeup wake_vrf,
                   CompletionSender send_completion);
    ~CollectiveUnit();
    CollectiveUnit(const CollectiveUnit &) = delete;
    CollectiveUnit &operator=(const CollectiveUnit &) = delete;

    // Copia la tarea si no hay otra activa; Accepted no indica finalización.
    TransferResult acceptTask(const CollectiveTask &task);
    // Entrada persistente input del LRF lane_id.
    VrfRequestPort vrfPort(LaneId lane_id, uint32_t input);
    // Receptor de contribuciones de la red para lane_id.
    InterconnectReceiver &receiver(LaneId lane_id);
    void recvVrfReadResponse(const ReadResponse &response);
    void recvVrfWriteAck(const WriteAck &ack);
    // Programa evaluación en el siguiente ciclo, nunca avanza directamente.
    void wakeup();

    bool
    isIdle() const
    {
        return !active && !progressEvent.scheduled();
    }

  private:
    /** Agente receptor de una lane; reenvía a la unidad con su lane. */
    class LaneReceiver : public InterconnectReceiver
    {
      public:
        LaneReceiver(CollectiveUnit &unit, LaneId lane)
            : unit(unit), lane(lane)
        {}
        bool reserveReception(TransferKey key, TransferKind kind,
                              uint32_t bytes) override;
        void receive(const InterconnectPacket &packet) override;

      private:
        CollectiveUnit &unit;
        const LaneId lane;
    };

    enum class AccessPhase
    {
        Idle,
        Offered,
        Granted,
        Done
    };

    /** Acceso al VRF de una palabra, publicado hasta su respuesta. */
    struct WordAccess
    {
        MappedVrfFragment word;
        VectorRegRef reg;
        AccessPhase phase = AccessPhase::Idle;
        std::optional<VrfRequest> request;
        Tick eligibleAt = 0;
        Tick publishedAt = 0;
    };

    /** Palabra fuente: sus elementos se combinan con el parcial. */
    struct SourceWord
    {
        WordAccess access;
        // Elementos [first, first + count) del grupo en esta palabra.
        uint32_t firstElement = 0;
        uint32_t elementCount = 0;
        ByteBuffer data;
    };

    /** Estado de un agente: parcial, lecturas, hijos y combinador. */
    struct LaneState
    {
        // Índices en TaskState::sources, en orden creciente de bytes.
        std::vector<std::size_t> words;
        std::size_t nextRead = 0;
        uint32_t buffersInUse = 0;
        // Palabras leídas a la espera del combinador, en orden de llegada.
        std::deque<std::size_t> readyWords;
        std::size_t wordsCombined = 0;
        // Contribuciones esperadas, reservadas, recibidas sin combinar y
        // combinadas.
        uint32_t childrenExpected = 0;
        uint32_t childrenReserved = 0;
        std::deque<std::optional<uint64_t>> readyChildren;
        uint32_t childrenCombined = 0;
        std::optional<uint64_t> partial;
        Tick busyUntil = 0;
        bool sent = false;
        // Lecturas ofrecidas y no concedidas, en orden.
        std::deque<std::size_t> offers;
    };

    struct TaskState
    {
        CollectiveTask task;
        uint32_t elementBytes = 0;
        CollectiveCombinePlan plan;
        std::vector<SourceWord> sources;
        std::vector<LaneState> lanes;
        // Escritura del elemento 0 del destino vectorial.
        std::optional<WordAccess> result;
        bool resultOffered = false;
    };

    ModuleStats stats;
    statistics::Scalar sourceReads;
    statistics::Scalar elementsCombined;
    statistics::Scalar contributionsSent;
    statistics::Scalar contributionsReceived;
    statistics::Scalar contributionRetries;
    statistics::Scalar combineBusyStalls;
    statistics::Scalar rangeReadStalls;
    statistics::Scalar rangeWriteStalls;
    statistics::Scalar vectorResults;
    statistics::Scalar scalarResults;
    ClockedObject &owner;
    const AddressMapper &mapper;
    const LanePlacement &placement;
    const CollectiveParameters &parameters;
    VectorInterconnect &network;
    AvailabilityDirectory &availability;
    const ByteOrder targetByteOrder;
    VrfWakeup wakeVrf;
    CompletionSender sendCompletion;
    std::vector<std::unique_ptr<LaneReceiver>> receivers;
    std::optional<TaskState> active;
    EventFunctionWrapper progressEvent;

    void validateTask(const CollectiveTask &task) const;
    LaneId rootLane(const CollectiveTask &task) const;
    void buildPlan(TaskState &state) const;
    void addSourceWords(TaskState &state, const VectorRegRef &reg,
                        uint32_t first, uint32_t count) const;
    VrfAccessKey accessKey(VrfAccessId access_id) const;
    std::optional<VrfOffer> peekOffer(LaneId lane_id, uint32_t input) const;
    void recvVrfGrant(const VrfAccessKey &key);
    bool readAllowed(const SourceWord &word) const;
    uint64_t combine(std::optional<uint64_t> partial, uint64_t value) const;
    bool publishReads(LaneId lane, std::vector<bool> &woken, bool &held);
    bool combineReady(LaneId lane);
    bool sendPartial(LaneId lane);
    bool reserveReception(LaneId lane, const TransferKey &key,
                          TransferKind kind, uint32_t bytes);
    void receiveContribution(LaneId lane, const InterconnectPacket &packet);
    bool finishRoot(std::vector<bool> &woken, bool &held);
    uint64_t scalarValue(uint64_t value) const;
    void evaluate();
    void finish(std::optional<RegVal> scalar);
};

} // namespace gem5::vector_engine

#endif // __CPU_VECTOR_ENGINE_VPU_COLLECTIVE_COLLECTIVE_UNIT_HH__
