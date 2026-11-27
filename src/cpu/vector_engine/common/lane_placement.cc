// Copyright (c) 2026 Félix Garcia Narocki (UCM)
// SPDX-License-Identifier: BSD-3-Clause

#include "cpu/vector_engine/common/lane_placement.hh"

#include "base/logging.hh"

namespace gem5::vector_engine
{

LanePlacement::LanePlacement(uint32_t num_lanes, uint32_t num_clusters)
{
    fatal_if(num_lanes == 0, "Lane placement requires at least one lane");
    fatal_if(num_clusters == 0, "num_clusters must be at least 1");
    // La condición se calcula aparte: fatal_if copia su texto en el
    // formato del mensaje, y un '%' en él rompería ese formato.
    const bool uneven_clusters = num_lanes % num_clusters != 0;
    fatal_if(uneven_clusters,
             "num_clusters (%u) must divide num_lanes (%u): clusters are "
             "contiguous blocks of equal size",
             num_clusters, num_lanes);

    // Bloques contiguos del mismo tamaño, como AraXL.
    const uint32_t lanes_per_cluster = num_lanes / num_clusters;
    clusterOfLane.resize(num_lanes);
    indexOfLane.resize(num_lanes);
    lanesOfCluster.resize(num_clusters);
    for (LaneId lane = 0; lane < num_lanes; ++lane) {
        const ClusterId cluster = lane / lanes_per_cluster;
        clusterOfLane[lane] = cluster;
        indexOfLane[lane] =
            static_cast<uint32_t>(lanesOfCluster[cluster].size());
        lanesOfCluster[cluster].push_back(lane);
    }
    validate();
}

void
LanePlacement::validate() const
{
    // Cada lane aparece exactamente una vez, en el grupo que dice su tabla.
    std::vector<uint32_t> appearances(clusterOfLane.size(), 0);
    for (ClusterId cluster = 0; cluster < lanesOfCluster.size(); ++cluster) {
        fatal_if(lanesOfCluster[cluster].empty(),
                 "Lane placement leaves cluster %u without lanes", cluster);
        for (const LaneId lane : lanesOfCluster[cluster]) {
            fatal_if(lane >= clusterOfLane.size(),
                     "Lane placement names a lane that does not exist");
            const auto &members = lanesOfCluster[cluster];
            const bool index_ok = indexOfLane[lane] < members.size() &&
                                  members[indexOfLane[lane]] == lane;
            fatal_if(clusterOfLane[lane] != cluster || !index_ok,
                     "Lane placement tables disagree for lane %u", lane);
            ++appearances[lane];
        }
    }
    for (LaneId lane = 0; lane < appearances.size(); ++lane) {
        fatal_if(appearances[lane] != 1,
                 "Lane %u must belong to exactly one cluster", lane);
    }
}

ClusterId
LanePlacement::clusterOf(LaneId lane) const
{
    panic_if(lane >= clusterOfLane.size(),
             "Lane placement queried for a lane that does not exist");
    return clusterOfLane[lane];
}

const std::vector<LaneId> &
LanePlacement::lanesOf(ClusterId cluster) const
{
    panic_if(cluster >= lanesOfCluster.size(),
             "Lane placement queried for a cluster that does not exist");
    return lanesOfCluster[cluster];
}

bool
LanePlacement::sameCluster(LaneId a, LaneId b) const
{
    return clusterOf(a) == clusterOf(b);
}

uint32_t
LanePlacement::indexInCluster(LaneId lane) const
{
    panic_if(lane >= indexOfLane.size(),
             "Lane placement queried for a lane that does not exist");
    return indexOfLane[lane];
}

} // namespace gem5::vector_engine
