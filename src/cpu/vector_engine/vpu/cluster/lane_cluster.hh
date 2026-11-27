// Copyright (c) 2026 Félix Garcia Narocki (UCM)
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __CPU_VECTOR_ENGINE_VPU_CLUSTER_LANE_CLUSTER_HH__
#define __CPU_VECTOR_ENGINE_VPU_CLUSTER_LANE_CLUSTER_HH__

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "cpu/vector_engine/common/lane_completion.hh"
#include "cpu/vector_engine/common/lane_placement.hh"
#include "cpu/vector_engine/common/module_stats.hh"
#include "cpu/vector_engine/common/vpu_parameters.hh"
#include "cpu/vector_engine/vpu/register_file/lane_register_file.hh"
#include "enums/ByteOrder.hh"
#include "sim/clocked_object.hh"

namespace gem5::vector_engine
{

class AraLane;
class AvailabilityDirectory;
class EndpointDemux;
class InterconnectReceiver;
class VectorInterconnect;
class WordAvailability;

/**
 * Grupo de lanes y frontera con el resto de la VPU (fase 3.7-B).
 *
 * Contiene los recursos locales de sus lanes: la AraLane y el LRF de cada
 * una, sus slices de disponibilidad (con riesgos por rangos) y el
 * demultiplexor de su endpoint de red. Fuera del grupo nadie los indexa:
 * el frontend, las unidades globales (VLSU, SlideUnit, MaskUnit y
 * CollectiveUnit) y la red usan este contrato con LaneId globales.
 *
 * - Trabajo: el distribuidor anuncia cuántos fragmentos de cada tarea
 *   tendrá el grupo (expectTask) y le envía cada LaneTask
 *   (acceptLaneTask). El grupo reúne las LaneCompletion de sus lanes y
 *   emite una ClusterCompletion cuando termina su parte.
 * - Datos: una unidad global enlaza su entrada persistente en el LRF de
 *   una lane (bindGlobalRequester) y lo despierta cuando publica trabajo
 *   (wakeupVrf). Las respuestas del LRF vuelven por los ResponsePort que
 *   recibe el grupo al construirse. La cola de predicados de cada lane se
 *   obtiene con predicateReceiver.
 * - Disponibilidad: el grupo registra sus slices en el directorio; las
 *   consultas de otros módulos pasan por él.
 * - Red: el grupo registra un endpoint por lane (bindNetwork).
 * - Drain: isIdle cubre lanes, LRFs, slices y tareas anunciadas.
 *
 * Con un único grupo, todos los contratos son llamadas síncronas, como
 * antes de la 3.7, y los tiempos no cambian. Una organización con varios
 * grupos y recursos propios sustituiría estas llamadas por mensajes con
 * latencia y capacidad sin cambiar quién los emite ni su identidad.
 *
 * Orden de destrucción: los LRF se destruyen antes que las lanes (sus
 * comprobaciones consultan los puertos enlazados) y éstas antes que las
 * slices. Las unidades globales con puertos en los LRF deben seguir vivas
 * hasta destruir el grupo.
 */
class LaneCluster
{
  public:
    /** Respuestas del VRF hacia cada unidad global, comunes a sus lanes. */
    struct GlobalResponders
    {
        LaneRegisterFile::ResponsePort vlsu;
        LaneRegisterFile::ResponsePort slide;
        LaneRegisterFile::ResponsePort mask;
        LaneRegisterFile::ResponsePort collective;
    };
    using CompletionSender = std::function<void(const ClusterCompletion &)>;
    using LaneReceiver = std::function<InterconnectReceiver &(LaneId)>;

    /**
     * Construye las lanes de cluster_id según placement y enlaza en cada
     * LRF los puertos de su lane. Con riesgos por rangos en parameters,
     * crea una slice por lane, la conecta a su LRF y a su lane y la
     * registra en availability. owner, mapper, placement, availability y
     * los destinos de responders y send_completion deben sobrevivirle.
     */
    LaneCluster(ClockedObject &owner, const AddressMapper &mapper,
                const LanePlacement &placement, ClusterId cluster_id,
                const VpuParameters &parameters, ByteOrder target_byte_order,
                AvailabilityDirectory &availability,
                GlobalResponders responders, CompletionSender send_completion);
    ~LaneCluster();

    LaneCluster(const LaneCluster &) = delete;
    LaneCluster &operator=(const LaneCluster &) = delete;

    ClusterId
    id() const
    {
        return clusterId;
    }

    /**
     * Anuncia que la tarea tendrá fragments > 0 fragmentos en el grupo.
     * Debe llegar antes que su primera LaneTask. fp_context indica si sus
     * lanes pueden devolver flags FP.
     */
    void expectTask(const TaskKey &task, uint32_t fragments, bool fp_context);

    /** Entrega un fragmento a su lane; la lane debe ser del grupo. */
    TransferResult acceptLaneTask(const LaneTask &task);

    /** Sólo construcción: enlaza una entrada de una unidad global. */
    void bindGlobalRequester(LaneId lane, VrfRequestPort port);

    /** Una unidad global publica trabajo en el LRF de la lane. */
    void wakeupVrf(LaneId lane);

    /** Cola de predicados de la lane (fase 3.2). */
    InterconnectReceiver &predicateReceiver(LaneId lane);

    /**
     * Sólo construcción: registra el endpoint de cada lane del grupo. Los
     * paquetes RegisterMove van al receptor de SlideUnit de esa lane, los
     * Predicate a su cola de predicados y los Contribution al de
     * CollectiveUnit.
     */
    void bindNetwork(VectorInterconnect &network,
                     const LaneReceiver &slide_receiver,
                     const LaneReceiver &collective_receiver);

    bool isIdle() const;

  private:
    /** Progreso de la parte de una tarea anunciada a este grupo. */
    struct TaskProgress
    {
        TaskKey task;
        uint32_t expected = 0;
        uint32_t remaining = 0;
        bool fpContext = false;
        FpExceptionFlags fpFlags = 0;
    };

    ModuleStats stats;
    statistics::Scalar fragmentsCompleted;
    const LanePlacement &placement;
    const ClusterId clusterId;
    CompletionSender sendCompletion;

    // Declaradas en orden de construcción; se destruyen al revés: LRFs,
    // lanes y slices. Indexadas por posición local en lanesOf(clusterId).
    std::vector<std::unique_ptr<WordAvailability>> slices;
    std::vector<std::unique_ptr<AraLane>> lanes;
    std::vector<std::unique_ptr<LaneRegisterFile>> registerFiles;
    std::vector<std::unique_ptr<EndpointDemux>> endpoints;

    // Tareas anunciadas y aún sin terminar. Como máximo una por tarea
    // activa del distribuidor, así que su tamaño está acotado.
    std::vector<TaskProgress> tasks;

    /** Posición local de una lane del grupo; panic si es de otro. */
    std::size_t localIndex(LaneId lane) const;
    void recvLaneCompletion(const LaneCompletion &completion);
};

} // namespace gem5::vector_engine

#endif // __CPU_VECTOR_ENGINE_VPU_CLUSTER_LANE_CLUSTER_HH__
