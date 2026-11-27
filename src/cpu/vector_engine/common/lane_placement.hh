// Copyright (c) 2026 Félix Garcia Narocki (UCM)
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __CPU_VECTOR_ENGINE_COMMON_LANE_PLACEMENT_HH__
#define __CPU_VECTOR_ENGINE_COMMON_LANE_PLACEMENT_HH__

#include <cstdint>
#include <vector>

#include "cpu/vector_engine/common/vrf_types.hh"

namespace gem5::vector_engine
{

/** Identidad de un grupo de lanes (clúster), de 0 a numClusters() - 1. */
using ClusterId = uint32_t;

/**
 * Servicio de ubicación de las lanes en grupos (fase 3.7-A).
 *
 * Separa la identidad lógica de una lane de su ubicación. LaneId sigue
 * siendo global e inequívoco en toda la VPU: lo usan el mapper, las
 * tareas, los paquetes de la red y las confirmaciones. AddressMapper
 * resuelve los bytes de un registro a lane, banco y fila; este servicio
 * dice a qué grupo pertenece esa lane. Ningún módulo debe deducir el
 * grupo con aritmética propia sobre LaneId: debe preguntar aquí, para
 * que otra asignación sólo cambie la construcción de este objeto.
 *
 * La asignación actual es por bloques contiguos, como AraXL: con L lanes
 * y C grupos, el grupo c tiene las lanes [c * L / C, (c + 1) * L / C).
 * Con el mapeo word_striped, la palabra w va a la lane w mod L, de modo
 * que las palabras se reparten en bloques de L / C por grupo, igual que
 * los elementos en AraXL (allí dependen de EEW; aquí, no).
 *
 * Un único grupo (el valor por defecto) es la organización sin
 * clusterizar: todas las lanes son locales entre sí. Varios grupos sólo
 * describen la agrupación; en la fase 3.7 los recursos siguen siendo
 * comunes y no hay transporte entre grupos distinto del de la red plana.
 */
class LanePlacement
{
  public:
    /**
     * Construye la asignación por bloques contiguos y la valida. Termina
     * la simulación (fatal) si num_clusters es 0, si no divide num_lanes
     * o si algún grupo queda vacío.
     */
    LanePlacement(uint32_t num_lanes, uint32_t num_clusters);

    uint32_t
    numLanes() const
    {
        return static_cast<uint32_t>(clusterOfLane.size());
    }

    uint32_t
    numClusters() const
    {
        return static_cast<uint32_t>(lanesOfCluster.size());
    }

    /** Grupo al que pertenece la lane; panic si la lane no existe. */
    ClusterId clusterOf(LaneId lane) const;

    /** Lanes del grupo en orden creciente; panic si el grupo no existe. */
    const std::vector<LaneId> &lanesOf(ClusterId cluster) const;

    /** Verdadero si ambas lanes pertenecen al mismo grupo. */
    bool sameCluster(LaneId a, LaneId b) const;

    /**
     * Posición de la lane dentro de lanesOf(clusterOf(lane)), de 0 al
     * tamaño de su grupo menos uno; panic si la lane no existe.
     */
    uint32_t indexInCluster(LaneId lane) const;

  private:
    /**
     * Comprueba que cada lane pertenece a un único grupo existente y que
     * no hay grupos vacíos. No depende de que la asignación sea contigua,
     * para que una asignación explícita futura use la misma validación.
     */
    void validate() const;

    // Grupo de cada lane y su posición en él, indexados por LaneId.
    std::vector<ClusterId> clusterOfLane;
    std::vector<uint32_t> indexOfLane;
    // Lanes de cada grupo, indexadas por ClusterId.
    std::vector<std::vector<LaneId>> lanesOfCluster;
};

} // namespace gem5::vector_engine

#endif // __CPU_VECTOR_ENGINE_COMMON_LANE_PLACEMENT_HH__
