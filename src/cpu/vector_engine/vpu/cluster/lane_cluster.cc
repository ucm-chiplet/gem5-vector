// Copyright (c) 2026 Félix Garcia Narocki (UCM)
// SPDX-License-Identifier: BSD-3-Clause

#include "cpu/vector_engine/vpu/cluster/lane_cluster.hh"

#include <algorithm>
#include <string>
#include <utility>

#include "base/logging.hh"
#include "cpu/vector_engine/vpu/interconnect/endpoint_demux.hh"
#include "cpu/vector_engine/vpu/interconnect/vector_interconnect.hh"
#include "cpu/vector_engine/vpu/lanes/ara_lane.hh"
#include "cpu/vector_engine/vpu/register_file/availability_directory.hh"
#include "cpu/vector_engine/vpu/register_file/word_availability.hh"

namespace gem5::vector_engine
{

LaneCluster::LaneCluster(ClockedObject &owner, const AddressMapper &mapper,
                         const LanePlacement &placement, ClusterId cluster_id,
                         const VpuParameters &parameters,
                         ByteOrder target_byte_order,
                         AvailabilityDirectory &availability,
                         GlobalResponders responders,
                         CompletionSender send_completion)
    : stats(&owner, "cluster" + std::to_string(cluster_id),
            "arithmetic task parts"),
      fragmentsCompleted(&stats, "fragmentsCompleted",
                         statistics::units::Count::get(),
                         "Lane fragment completions gathered by the cluster"),
      placement(placement),
      clusterId(cluster_id),
      sendCompletion(std::move(send_completion))
{
    fatal_if(!sendCompletion, "LaneCluster requires a completion sender");
    const auto &members = placement.lanesOf(clusterId);
    const bool ranges =
        parameters.rangeChaining || parameters.rangeWar || parameters.rangeWaw;

    // Las estadísticas de lanes y LRFs cuelgan de owner con su LaneId
    // global, como antes de la 3.7, para que sus nombres no cambien.
    for (std::size_t local = 0; local < members.size(); ++local) {
        const LaneId lane_id = members[local];
        if (ranges) {
            slices.push_back(
                std::make_unique<WordAvailability>(mapper, lane_id));
        }

        registerFiles.push_back(std::make_unique<LaneRegisterFile>(
            owner, mapper, parameters.bank, parameters.vrfArbitration, lane_id,
            LaneRegisterFile::ResponsePort{
                // La lectura de operandos vuelve a la lane solicitante.
                [this, local](const ReadResponse &response) {
                    lanes[local]->recvVrfReadResponse(response);
                },
                // La lane puede completar tras confirmar su writeback.
                [this, local](const WriteAck &ack) {
                    lanes[local]->recvVrfWriteAck(ack);
                }},
            responders.vlsu, responders.slide, responders.mask,
            responders.collective));

        lanes.push_back(std::make_unique<AraLane>(
            owner, mapper, parameters.lane, lane_id, target_byte_order,
            // El almacenamiento del productor es estable hasta la concesión.
            [this, local] { registerFiles[local]->wakeup(); },
            // La terminación de cada fragmento se reúne en el grupo.
            [this](const LaneCompletion &completion) {
                recvLaneCompletion(completion);
            }));

        // Los puertos de la lane van primero en su LRF; después enlazan
        // los suyos la VLSU, SlideUnit, MaskUnit y CollectiveUnit, en ese
        // orden, como antes de la 3.7.
        for (auto &port : lanes[local]->vrfPorts()) {
            registerFiles[local]->bindRequestPort(std::move(port));
        }

        if (ranges) {
            registerFiles[local]->attachAvailability(*slices[local]);
            lanes[local]->attachAvailability(
                *slices[local], parameters.rangeWar, parameters.warRelease);
            availability.attach(*slices[local]);
        }
    }
}

LaneCluster::~LaneCluster()
{
    // Las comprobaciones de los LRF consultan los puertos de sus lanes:
    // liberarlos antes que ellas, aunque el orden de miembros ya lo hace.
    registerFiles.clear();
}

std::size_t
LaneCluster::localIndex(LaneId lane) const
{
    const auto &members = placement.lanesOf(clusterId);
    const auto found = std::lower_bound(members.begin(), members.end(), lane);
    panic_if(found == members.end() || *found != lane,
             "Lane %u does not belong to cluster %u", lane, clusterId);
    return static_cast<std::size_t>(found - members.begin());
}

void
LaneCluster::expectTask(const TaskKey &task, uint32_t fragments,
                        bool fp_context)
{
    panic_if(!task.valid() || fragments == 0,
             "Cluster task announcement without identity or fragments");
    for (const auto &progress : tasks) {
        panic_if(progress.task == task, "Cluster task announced twice");
    }
    tasks.push_back(TaskProgress{task, fragments, fragments, fp_context, 0});
    stats.accept(fragments);
}

TransferResult
LaneCluster::acceptLaneTask(const LaneTask &task)
{
    return lanes[localIndex(task.laneId)]->acceptTask(task);
}

void
LaneCluster::recvLaneCompletion(const LaneCompletion &completion)
{
    panic_if(!completion.key.valid(),
             "Lane completion without a valid identity");
    const auto found =
        std::find_if(tasks.begin(), tasks.end(), [&](const auto &progress) {
            return progress.task == completion.key.task;
        });
    panic_if(found == tasks.end(),
             "Lane completion for a task not announced to the cluster");
    panic_if(completion.status != UnitCompletionStatus::Success,
             "Arithmetic lane reported an invalid completion status");
    panic_if(!validFpFlags(completion.fpFlags) ||
                 (!found->fpContext && completion.fpFlags != 0),
             "Lane completion has invalid or unexpected FP flags");
    panic_if(found->remaining == 0,
             "Cluster fragment completion accounting underflow");

    ++fragmentsCompleted;
    found->fpFlags |= completion.fpFlags;
    if (--found->remaining != 0) {
        return;
    }

    // La parte del grupo ha terminado: liberar su estado antes de
    // informar, por si el receptor reacciona en la misma llamada.
    const ClusterCompletion part{found->task, clusterId, found->expected,
                                 UnitCompletionStatus::Success,
                                 found->fpFlags};
    tasks.erase(found);
    stats.complete();
    sendCompletion(part);
}

void
LaneCluster::bindGlobalRequester(LaneId lane, VrfRequestPort port)
{
    registerFiles[localIndex(lane)]->bindRequestPort(std::move(port));
}

void
LaneCluster::wakeupVrf(LaneId lane)
{
    registerFiles[localIndex(lane)]->wakeup();
}

InterconnectReceiver &
LaneCluster::predicateReceiver(LaneId lane)
{
    return lanes[localIndex(lane)]->predicateReceiver();
}

void
LaneCluster::bindNetwork(VectorInterconnect &network,
                         const LaneReceiver &slide_receiver,
                         const LaneReceiver &collective_receiver)
{
    const auto &members = placement.lanesOf(clusterId);
    for (std::size_t local = 0; local < members.size(); ++local) {
        const LaneId lane_id = members[local];
        endpoints.push_back(std::make_unique<EndpointDemux>(
            slide_receiver(lane_id), lanes[local]->predicateReceiver(),
            collective_receiver(lane_id)));
        network.bindReceiver(lane_id, *endpoints.back());
    }
}

bool
LaneCluster::isIdle() const
{
    if (!tasks.empty()) {
        return false;
    }
    for (const auto &lane : lanes) {
        if (!lane->isIdle()) {
            return false;
        }
    }
    for (const auto &lrf : registerFiles) {
        if (!lrf->isIdle()) {
            return false;
        }
    }
    // Cada comando registrado se da de baja al cerrarse en el secuenciador.
    for (const auto &slice : slices) {
        if (!slice->empty()) {
            return false;
        }
    }
    return true;
}

} // namespace gem5::vector_engine
