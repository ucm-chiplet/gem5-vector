/*
 * Copyright (c) 2026 Félix Garcia Narocki (UCM)
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met: redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer;
 * redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution;
 * neither the name of the copyright holders nor the names of its
 * contributors may be used to endorse or promote products derived from
 * this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#ifndef __CPU_VECTOR_ENGINE_FRONTEND_TASK_DISTRIBUTOR_HH__
#define __CPU_VECTOR_ENGINE_FRONTEND_TASK_DISTRIBUTOR_HH__

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <vector>

#include "cpu/vector_engine/common/backend_task.hh"
#include "cpu/vector_engine/common/lane_completion.hh"
#include "cpu/vector_engine/common/lane_placement.hh"
#include "cpu/vector_engine/common/module_stats.hh"
#include "cpu/vector_engine/common/operation_traits.hh"
#include "cpu/vector_engine/common/vpu_parameters.hh"
#include "cpu/vector_engine/vpu/register_file/address_mapper.hh"
#include "sim/clocked_object.hh"
#include "sim/eventq.hh"

namespace gem5::vector_engine
{

/**
 * Reparte tareas aritméticas activas en fragmentos contiguos por lane.
 * El propietario conecta los callbacks al sequencer y a las lanes; una
 * aceptación transfiere una copia y obliga a emitir una sola finalización.
 * Las lanes sólo responden después de confirmar sus escrituras en el VRF.
 *
 * Admite hasta max_tasks tareas a la vez, cada una con su estado y sus
 * fragmentos. Las conserva en orden de llegada, que es el orden de inicio
 * del sequencer. El orden de envío depende de la admisión de la lane:
 *
 * - Shared: en cada lane sólo se intenta, por ciclo, el siguiente fragmento
 *   de la tarea más antigua que aún tenga fragmentos para ella. Una tarea
 *   joven no adelanta a otra anterior en la misma lane, aunque ésta reciba
 *   Retry.
 * - PerClass (fase 3.3-A2): la misma regla dentro de cada clase de unidad
 *   (ALU, FPU), con un intento por lane y clase en cada ciclo. Una tarea
 *   FPU no espera a que se envíen los fragmentos de una ALU anterior, como
 *   en las colas de instrucciones por unidad de Ara.
 *
 * Terminación en dos niveles (fase 3.7-B): al aceptar una tarea, el
 * distribuidor anuncia a cada grupo de lanes (LanePlacement) cuántos
 * fragmentos tendrá. Cada grupo reúne las finalizaciones de sus lanes y
 * devuelve una ClusterCompletion con su parte; la tarea termina cuando
 * han informado todos los grupos con fragmentos. Con un solo grupo, su
 * finalización llega en el mismo instante que la del último fragmento.
 *
 * Las finalizaciones se asocian por TaskKey y pueden cerrar tareas en
 * cualquier orden. Sin chaining por rangos, las tareas activas no dependen
 * entre sí. Con él (fase 3.3-A) puede haber RAW entre tareas aritméticas;
 * lo resuelve cada lane por palabra. El progreso se apoya en que las
 * dependencias sólo apuntan a tareas más antiguas y en que dentro de cada
 * conjunto de contextos (toda la lane o una clase) se admite en orden de
 * edad: la tarea más antigua sin terminar nunca espera a una más joven.
 *
 * Se permiten respuestas síncronas durante el envío. Los callbacks no
 * destruyen el módulo. Propietario, mapper y receptores deben sobrevivirlo;
 * su destrucción no sustituye drain ni cancela trabajo aceptado.
 */
class TaskDistributor
{
  public:
    using LaneSender = std::function<TransferResult(const LaneTask &)>;
    // Anuncia a un grupo los fragmentos que recibirá de una tarea.
    using ClusterAnnouncer = std::function<void(
        ClusterId, const TaskKey &, uint32_t fragments, bool fp_context)>;
    using CompletionSender = std::function<void(const UnitCompletion &)>;

    TaskDistributor(ClockedObject &owner, const AddressMapper &mapper,
                    const LanePlacement &placement, uint32_t max_tasks,
                    LaneAdmission admission,
                    IntegerMultiplyUnit integer_multiply_unit,
                    ClusterAnnouncer announce_cluster, LaneSender send_lane,
                    CompletionSender send_completion);
    ~TaskDistributor();

    TaskDistributor(const TaskDistributor &) = delete;
    TaskDistributor &operator=(const TaskDistributor &) = delete;

    TransferResult acceptTask(const ArithmeticTask &task);
    // Parte terminada de una tarea en un grupo de lanes.
    void recvCompletion(const ClusterCompletion &completion);

    // Programa evaluación en el siguiente ciclo, nunca envía directamente.
    void wakeup();

    // Estado local; el propietario coordina el drain conjunto de la VPU.
    bool
    isIdle() const
    {
        return tasks.empty() && !progressEvent.scheduled();
    }

  private:
    enum class FragmentPhase
    {
        Pending,
        Sending,
        Accepted,
    };

    struct FragmentState
    {
        LaneTask task;
        FragmentPhase phase = FragmentPhase::Pending;
    };

    struct DistributionState
    {
        ArithmeticTask task;
        // Clase de unidad que ejecuta sus fragmentos: la de la ficha,
        // salvo la multiplicación entera, que sigue integerMultiplyUnit.
        ExecutionClass unit = ExecutionClass::IntegerAlu;

        // El índice es fragmentId; las entradas viven hasta cerrar la tarea.
        // Su tamaño es el siguiente identificador libre durante el reparto.
        std::vector<FragmentState> fragments;
        std::vector<std::deque<LaneFragmentId>> pendingByLane;
        // Fragmentos anunciados a cada grupo; pasa a 0 cuando el grupo
        // informa de su parte.
        std::vector<uint32_t> fragmentsByCluster;
        // Grupos con fragmentos que aún no han informado.
        std::size_t unfinishedClusters = 0;
        FpExceptionFlags fpFlags = 0;
    };

    ModuleStats stats;
    statistics::Scalar fragmentsCreated;
    statistics::Scalar fragmentsAccepted;
    statistics::Scalar fragmentsCompleted;
    statistics::Scalar laneRetries;
    ClockedObject &owner;
    const AddressMapper &mapper;
    const LanePlacement &placement;
    ClusterAnnouncer announceCluster;
    LaneSender sendLane;
    CompletionSender sendCompletion;
    const uint32_t maxTasks;
    const LaneAdmission admission;
    // Debe coincidir con la de las lanes: con PerClass, la tarea se envía
    // por la cola de la clase en la que la lane admitirá sus fragmentos.
    const IntegerMultiplyUnit integerMultiplyUnit;

    // Tareas aceptadas, de la más antigua a la más joven.
    std::vector<DistributionState> tasks;
    EventFunctionWrapper progressEvent;

    void validateTask(const ArithmeticTask &task) const;
    DistributionState makeDistribution(const ArithmeticTask &task) const;
    static bool hasPending(const DistributionState &state);
    bool needsProgress() const;
    // Envía el siguiente fragmento de la tarea más antigua con fragmentos
    // para la lane; con unit, sólo entre las tareas de esa clase.
    void sendToLane(std::size_t lane,
                    std::optional<ExecutionClass> unit = std::nullopt);
    void evaluate();
    void finish(std::size_t index);
};

} // namespace gem5::vector_engine

#endif // __CPU_VECTOR_ENGINE_FRONTEND_TASK_DISTRIBUTOR_HH__
