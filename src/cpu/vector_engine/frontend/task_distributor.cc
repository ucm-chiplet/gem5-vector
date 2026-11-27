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

#include "cpu/vector_engine/frontend/task_distributor.hh"

#include <algorithm>
#include <limits>
#include <utility>
#include <variant>

#include "base/logging.hh"
#include "cpu/vector_engine/common/vector_support.hh"

namespace gem5::vector_engine
{

TaskDistributor::TaskDistributor(ClockedObject &owner,
                                 const AddressMapper &mapper,
                                 const LanePlacement &placement,
                                 uint32_t max_tasks, LaneAdmission admission,
                                 IntegerMultiplyUnit integer_multiply_unit,
                                 ClusterAnnouncer announce_cluster,
                                 LaneSender send_lane,
                                 CompletionSender send_completion)
    : stats(&owner, "distributor", "arithmetic tasks"),
      fragmentsCreated(&stats, "fragmentsCreated",
                       statistics::units::Count::get(),
                       "Lane fragments created for accepted tasks"),
      fragmentsAccepted(&stats, "fragmentsAccepted",
                        statistics::units::Count::get(),
                        "Lane fragments accepted; excludes retry"),
      fragmentsCompleted(&stats, "fragmentsCompleted",
                         statistics::units::Count::get(),
                         "Lane fragment completions received"),
      laneRetries(&stats, "laneRetries", statistics::units::Count::get(),
                  "Failed fragment admission attempts at lanes"),
      owner(owner),
      mapper(mapper),
      placement(placement),
      announceCluster(std::move(announce_cluster)),
      sendLane(std::move(send_lane)),
      sendCompletion(std::move(send_completion)),
      maxTasks(max_tasks),
      admission(admission),
      integerMultiplyUnit(integer_multiply_unit),
      progressEvent([this] { evaluate(); }, owner.name() + ".task_distributor")
{
    fatal_if(!announceCluster || !sendLane || !sendCompletion,
             "TaskDistributor requires cluster, lane and completion senders");
    fatal_if(placement.numLanes() != mapper.geometry().numLanes,
             "TaskDistributor placement and VRF geometry differ in lanes");
    fatal_if(maxTasks == 0, "TaskDistributor requires task capacity");
    tasks.reserve(maxTasks);
}

TaskDistributor::~TaskDistributor()
{
    if (progressEvent.scheduled()) {
        owner.deschedule(progressEvent);
    }
}

void
TaskDistributor::validateTask(const ArithmeticTask &task) const
{
    const auto &unit = task.task;
    const auto &config = task.config;
    const auto &arithmetic = task.arithmetic;

    panic_if(!unit.valid() || unit.unit != VectorUnitClass::Lanes,
             "Invalid arithmetic task identity or unit");
    panic_if(!VectorSupport::supportsConfiguration(config) ||
                 !unit.elements.fitsWithin(config.vstart, config.vl),
             "Invalid arithmetic task configuration or active elements");
    panic_if(!VectorSupport::supportsExecution(arithmetic, config.sewBits,
                                               task.fpContext),
             "Unsupported operation in an admitted arithmetic task");

    const auto *second_source =
        std::get_if<VectorRegRef>(&arithmetic.secondOperand);
    const auto element_bytes = VectorSupport::elementBytes(config.sewBits);
    const uint64_t offset =
        uint64_t{unit.elements.firstElement} * element_bytes;
    const uint64_t size = uint64_t{unit.elements.elementCount} * element_bytes;
    const uint64_t end = offset + size;
    panic_if(end > std::numeric_limits<uint32_t>::max() ||
                 task.destinationRange.offset != offset ||
                 task.destinationRange.size != size,
             "Arithmetic byte range does not match its elements");

    const auto vlen_bytes = mapper.geometry().vlenBytes;
    const auto effective_bytes =
        VectorSupport::groupBytes(vlen_bytes, config.lmul);
    panic_if(uint64_t{config.vl} * element_bytes > effective_bytes ||
                 end > effective_bytes,
             "Arithmetic task exceeds effective LMUL capacity");

    const auto expected_regs = VectorSupport::groupRegisterCount(config.lmul);
    const auto check_register = [&](const VectorRegRef &reg) {
        panic_if(!reg.naturallyAligned() || reg.regCount != expected_regs ||
                     end > uint64_t{vlen_bytes} * reg.regCount,
                 "Arithmetic task has an invalid register group");
    };
    check_register(arithmetic.destination);
    check_register(arithmetic.vectorSource);
    if (second_source) {
        check_register(*second_source);
    }
}

TaskDistributor::DistributionState
TaskDistributor::makeDistribution(const ArithmeticTask &task) const
{
    DistributionState state;
    state.task = task;
    state.unit =
        laneExecutionUnit(task.arithmetic.operation, integerMultiplyUnit);
    state.pendingByLane.resize(mapper.geometry().numLanes);
    state.fragmentsByCluster.resize(placement.numClusters(), 0);

    const auto &arithmetic = task.arithmetic;
    const auto &range = task.destinationRange;
    const auto element_bytes =
        VectorSupport::elementBytes(task.config.sewBits);
    const ByteEnable byte_enable(range.size, 1);
    std::vector<VrfMapping> mappings;
    mappings.push_back(mapper.map(arithmetic.destination, range, byte_enable));
    mappings.push_back(
        mapper.map(arithmetic.vectorSource, range, byte_enable));
    if (const auto *source =
            std::get_if<VectorRegRef>(&arithmetic.secondOperand)) {
        mappings.push_back(mapper.map(*source, range, byte_enable));
    }

    // Recorrer conjuntamente destino y fuentes, cortando en cada frontera.
    // VLEN es múltiplo de una franja completa de lanes: el mismo offset de
    // registros distintos pertenece a la misma lane, también en m2/m4/m8.
    // El rango conserva índices globales al cruzar de un registro al otro.
    std::vector<std::size_t> positions(mappings.size(), 0);
    uint32_t offset = range.offset;
    while (offset < range.end()) {
        panic_if(positions.front() >= mappings.front().size(),
                 "Destination mapping has a coverage gap");
        const LaneId lane = mappings.front()[positions.front()].laneId;
        uint32_t end = range.end();

        for (std::size_t i = 0; i < mappings.size(); ++i) {
            panic_if(positions[i] >= mappings[i].size(),
                     "Operand mapping has a coverage gap");
            const auto &mapped = mappings[i][positions[i]];
            panic_if(!mapped.originalRange.valid() ||
                         offset < mapped.originalRange.offset ||
                         offset >= mapped.originalRange.end() ||
                         mapped.laneId != lane,
                     "Operand mapping does not belong to the same lane");
            end = std::min(end, mapped.originalRange.end());
        }

        panic_if(offset % element_bytes || end % element_bytes ||
                     end <= offset || lane >= state.pendingByLane.size(),
                 "Mapped fragment does not contain whole lane elements");
        panic_if(state.fragments.size() >= InvalidLaneFragmentId,
                 "Lane fragment identifiers exhausted");
        const auto fragment_id =
            static_cast<LaneFragmentId>(state.fragments.size());
        // El rango ya está limitado por vl/vstart y la capacidad efectiva.
        // En fraccionales no se amplía hasta el final de la palabra física:
        // los byte enables preservarán el resto del registro contenedor.
        const ByteRange fragment_range{offset, end - offset};

        LaneTask fragment;
        fragment.key = LaneFragmentKey{task.task.key, fragment_id};
        fragment.laneId = lane;
        fragment.sewBits = task.config.sewBits;
        fragment.arithmetic = arithmetic;
        fragment.fpContext = task.fpContext;
        fragment.lmul = task.config.lmul;
        // Con vm=0 la lane espera los bits de v0 que le envía MaskUnit.
        fragment.masked = task.config.masked;
        fragment.elements = ElementRange{offset / element_bytes,
                                         (end - offset) / element_bytes};
        fragment.destinationRange = fragment_range;
        fragment.vectorSourceRange = fragment_range;
        if (mappings.size() == 3) {
            fragment.secondVectorSourceRange = fragment_range;
        }
        // El acumulador es vd: comparte el mapeo del destino, así que el
        // corte por fronteras ya lo cubre y no añade otro mapeo.
        if (operationTraits(arithmetic.operation)->readsDestination) {
            fragment.accumulatorRange = fragment_range;
        }

        state.fragments.push_back(FragmentState{std::move(fragment)});
        state.pendingByLane[lane].push_back(fragment_id);
        ++state.fragmentsByCluster[placement.clusterOf(lane)];
        for (std::size_t i = 0; i < mappings.size(); ++i) {
            if (end == mappings[i][positions[i]].originalRange.end()) {
                ++positions[i];
            }
        }
        offset = end;
    }

    for (std::size_t i = 0; i < mappings.size(); ++i) {
        panic_if(positions[i] != mappings[i].size(),
                 "Operand mapping extends beyond the task range");
    }
    state.unfinishedClusters = std::count_if(
        state.fragmentsByCluster.begin(), state.fragmentsByCluster.end(),
        [](uint32_t fragments) { return fragments != 0; });
    return state;
}

TransferResult
TaskDistributor::acceptTask(const ArithmeticTask &task)
{
    if (tasks.size() >= maxTasks) {
        ++stats.retries;
        return TransferResult::Retry;
    }

    validateTask(task);
    for (const auto &state : tasks) {
        panic_if(state.task.task.key == task.task.key,
                 "Duplicate arithmetic task in TaskDistributor");
    }
    tasks.push_back(makeDistribution(task));
    const auto &state = tasks.back();
    fragmentsCreated += state.fragments.size();
    // Anunciar la parte de cada grupo antes de enviar ningún fragmento:
    // el primer envío ocurre en evaluate(), en un ciclo posterior.
    for (ClusterId cluster = 0; cluster < state.fragmentsByCluster.size();
         ++cluster) {
        const uint32_t fragments = state.fragmentsByCluster[cluster];
        if (fragments != 0) {
            announceCluster(cluster, task.task.key, fragments,
                            task.fpContext.has_value());
        }
    }
    stats.accept(task.task.elements.elementCount, task.destinationRange.size);
    wakeup();
    return TransferResult::Accepted;
}

bool
TaskDistributor::hasPending(const DistributionState &state)
{
    return std::any_of(state.pendingByLane.begin(), state.pendingByLane.end(),
                       [](const auto &queue) { return !queue.empty(); });
}

bool
TaskDistributor::needsProgress() const
{
    // Hay trabajo propio si alguna tarea puede cerrarse o aún tiene
    // fragmentos por enviar. Los fragmentos aceptados progresan en la lane.
    return std::any_of(tasks.begin(), tasks.end(), [](const auto &state) {
        return state.unfinishedClusters == 0 || hasPending(state);
    });
}

void
TaskDistributor::wakeup()
{
    if (progressEvent.scheduled() || !needsProgress()) {
        return;
    }
    owner.schedule(progressEvent, owner.clockEdge(Cycles(1)));
}

void
TaskDistributor::sendToLane(std::size_t lane,
                            std::optional<ExecutionClass> unit)
{
    // Elegir la tarea más antigua con fragmentos para esta lane (y de esta
    // clase, si se indica). Las más jóvenes esperan aunque ésta reciba
    // Retry: la lane recibe las tareas de cada conjunto de contextos en
    // orden de inicio y nunca le llega un fragmento fuera de orden.
    for (auto &state : tasks) {
        auto &pending = state.pendingByLane[lane];
        if (pending.empty() || (unit && state.unit != *unit)) {
            continue;
        }

        auto &fragment = state.fragments[pending.front()];
        panic_if(fragment.phase != FragmentPhase::Pending,
                 "Non-pending fragment in the lane send queue");

        // El grupo puede informar de su parte durante el callback.
        // recvCompletion no añade ni elimina tareas, así que la referencia
        // sigue siendo válida durante la llamada. Una finalización de un
        // fragmento rechazado la detecta el grupo, que no lo tiene
        // pendiente en su cuenta.
        fragment.phase = FragmentPhase::Sending;
        switch (sendLane(fragment.task)) {
            case TransferResult::Accepted:
                ++fragmentsAccepted;
                fragment.phase = FragmentPhase::Accepted;
                pending.pop_front();
                break;

            case TransferResult::Retry:
                ++laneRetries;
                fragment.phase = FragmentPhase::Pending;
                break;

            default:
                panic("Invalid lane transfer result");
        }
        return;
    }
}

void
TaskDistributor::evaluate()
{
    // Cerrar las tareas terminadas, en cualquier orden. finish() elimina la
    // entrada, de modo que el índice ya apunta a la siguiente.
    std::size_t i = 0;
    while (i < tasks.size()) {
        if (tasks[i].unfinishedClusters == 0) {
            finish(i);
        } else {
            ++i;
        }
    }

    // Como máximo un intento por lane en cada evaluación; con admisión por
    // clase, uno por lane y clase, porque cada clase tiene sus contextos.
    const auto num_lanes = mapper.geometry().numLanes;
    for (std::size_t lane = 0; lane < num_lanes; ++lane) {
        if (admission == LaneAdmission::PerClass) {
            sendToLane(lane, ExecutionClass::IntegerAlu);
            sendToLane(lane, ExecutionClass::FloatingPoint);
        } else {
            sendToLane(lane);
        }
    }

    // recvCompletion sólo registra estado; el cierre ocurre en otro evento.
    wakeup();
}

void
TaskDistributor::recvCompletion(const ClusterCompletion &completion)
{
    panic_if(!completion.task.valid(),
             "Cluster completion without a valid identity");
    DistributionState *state = nullptr;
    for (auto &candidate : tasks) {
        if (candidate.task.task.key == completion.task) {
            state = &candidate;
            break;
        }
    }
    panic_if(!state, "Cluster completion does not match an active task");
    panic_if(completion.cluster >= state->fragmentsByCluster.size() ||
                 state->fragmentsByCluster[completion.cluster] == 0 ||
                 state->fragmentsByCluster[completion.cluster] !=
                     completion.fragments,
             "Duplicate cluster completion or fragments not announced");
    panic_if(completion.status != UnitCompletionStatus::Success,
             "Arithmetic cluster reported an invalid completion status");
    panic_if(!validFpFlags(completion.fpFlags) ||
                 (!state->task.fpContext && completion.fpFlags != 0),
             "Cluster completion has invalid or unexpected FP flags");
    panic_if(state->unfinishedClusters == 0,
             "Cluster completion accounting underflow");

    fragmentsCompleted += completion.fragments;
    state->fragmentsByCluster[completion.cluster] = 0;
    state->fpFlags |= completion.fpFlags;
    --state->unfinishedClusters;
    wakeup();
}

void
TaskDistributor::finish(std::size_t index)
{
    panic_if(index >= tasks.size() || tasks[index].unfinishedClusters != 0 ||
                 hasPending(tasks[index]),
             "Cannot complete an unfinished arithmetic task");
    const UnitCompletion completion{tasks[index].task.task.key,
                                    UnitCompletionStatus::Success,
                                    std::nullopt, tasks[index].fpFlags};

    // Liberar antes del callback permite admitir la siguiente tarea.
    stats.complete();
    tasks.erase(tasks.begin() + index);
    sendCompletion(completion);
}

} // namespace gem5::vector_engine
