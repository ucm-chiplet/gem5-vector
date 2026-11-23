// Copyright (c) 2026 Félix Garcia Narocki (UCM)
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __CPU_VECTOR_ENGINE_VPU_REGISTER_FILE_VRF_ARBITER_POLICY_HH__
#define __CPU_VECTOR_ENGINE_VPU_REGISTER_FILE_VRF_ARBITER_POLICY_HH__

#include <cstddef>
#include <vector>

#include "cpu/vector_engine/common/vpu_parameters.hh"
#include "cpu/vector_engine/vpu/register_file/vrf_port.hh"

namespace gem5::vector_engine
{

/**
 * Orden en que un banco del LRF prueba a sus candidatos (fase 3.3-C).
 *
 * La política sólo decide el orden: el LRF sigue comprobando capacidad,
 * puertos, conflictos de fila y el orden entre accesos a la misma palabra
 * (blockedByOlder). Por eso ninguna prioridad deja que un acceso joven
 * adelante a uno anterior en conflicto, y RAW/WAR/WAW por rangos conservan
 * sus garantías.
 *
 * Cada candidato compite en un nivel; el LRF prueba los niveles de menor a
 * mayor índice y, dentro de cada uno, rota desde el turno guardado para ese
 * banco, puerto y nivel. El turno avanza sólo cuando su nivel concede.
 *
 * - RoundRobin: un único nivel. Equivale al árbitro del hito 2: un turno
 *   por banco/puerto que pasa a la entrada siguiente a la concedida.
 * - Priority: nivel 0 (alto) para operandos y writebacks de la lane y
 *   nivel 1 (bajo) para VLSU, slides y máscara, como el árbitro de dos
 *   niveles de
 *   operand_requester.sv en Ara. Una petición baja que ha esperado
 *   maxWait ciclos elegible compite en el nivel alto (ascenso por espera).
 *
 * Cota de espera con Priority y maxWait > 0: una vez ascendida, la entrada
 * está en la rotación del nivel alto, que concede a cada entrada como
 * mucho una vez antes de volver a ella. Otros bloqueos (capacidad del
 * banco, conflicto de fila, orden por palabra) se suman a esa espera y no
 * dependen de la política.
 */
class VrfArbiterPolicy
{
  public:
    /** Nivel en que compite un candidato este ciclo. */
    struct Standing
    {
        std::size_t level = 0;
        // Petición de nivel bajo que compite en el alto por su espera.
        bool promoted = false;
    };

    explicit VrfArbiterPolicy(const VrfArbitrationParameters &parameters);

    /** Sólo construcción: un banco con portCount puertos físicos. */
    void addBank(std::size_t port_count);

    /** Niveles que recorre el LRF: 1 con RoundRobin, 2 con Priority. */
    std::size_t levels() const;

    /**
     * Nivel de una entrada del grupo indicado que lleva waited ciclos VPU
     * elegible sin concesión. No tiene efectos laterales.
     */
    Standing standing(VrfRequesterGroup group, Cycles waited) const;

    /** Primera entrada que se prueba en este banco, puerto y nivel. */
    std::size_t start(BankId bank, std::size_t port, std::size_t level,
                      std::size_t inputs) const;

    /** Avanza el turno del nivel tras conceder a input. */
    void granted(BankId bank, std::size_t port, std::size_t level,
                 std::size_t input, std::size_t inputs);

    /** Nivel fijo del grupo con Priority, antes de cualquier ascenso. */
    static std::size_t priorityLevel(VrfRequesterGroup group);

    VrfArbitrationPolicy
    policy() const
    {
        return parameters.policy;
    }

  private:
    const VrfArbitrationParameters parameters;
    // Turno por [banco][puerto][nivel]: índice de la entrada que se prueba
    // primero. Se reduce módulo el número de entradas al usarlo.
    std::vector<std::vector<std::vector<std::size_t>>> next;
};

} // namespace gem5::vector_engine

#endif // __CPU_VECTOR_ENGINE_VPU_REGISTER_FILE_VRF_ARBITER_POLICY_HH__
