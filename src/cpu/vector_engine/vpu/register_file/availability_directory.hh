// Copyright (c) 2026 Félix Garcia Narocki (UCM)
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __CPU_VECTOR_ENGINE_VPU_REGISTER_FILE_AVAILABILITY_DIRECTORY_HH__
#define __CPU_VECTOR_ENGINE_VPU_REGISTER_FILE_AVAILABILITY_DIRECTORY_HH__

#include <cstdint>
#include <vector>

#include "cpu/vector_engine/common/command_key.hh"
#include "cpu/vector_engine/common/vrf_types.hh"

namespace gem5::vector_engine
{

class WordAvailability;

/**
 * Directorio de la disponibilidad por palabras (fase 3.7-B).
 *
 * Cada slice de WordAvailability pertenece a un propietario de datos
 * (DataOwner) y vive dentro de su grupo de lanes (LaneCluster), junto al
 * LRF que la publica. El secuenciador y las unidades globales (VLSU,
 * SlideUnit, MaskUnit, CollectiveUnit) no indexan las slices por lane:
 * preguntan aquí por una palabra y el directorio la envía a la slice de
 * su propietario. Así ninguna unidad supone acceso directo a todas las
 * lanes.
 *
 * Contrato temporal: la consulta es inmediata, como antes de la 3.7. En
 * una organización con varios grupos y transporte entre ellos, una
 * consulta remota podría llegar con retraso o por mensajes; ése es el
 * punto de sustitución, y no cambia los contratos de cada slice (alta,
 * publicación, consulta y baja).
 *
 * Sin riesgos por rangos no se registra ninguna slice y enabled() es
 * falso. Con ellos, cada lane tiene la suya; validate() lo comprueba
 * después de construir los grupos.
 *
 * El directorio no posee las slices: sus grupos deben sobrevivirle en
 * uso. No programa eventos.
 */
class AvailabilityDirectory
{
  public:
    explicit AvailabilityDirectory(uint32_t num_lanes);

    AvailabilityDirectory(const AvailabilityDirectory &) = delete;
    AvailabilityDirectory &operator=(const AvailabilityDirectory &) = delete;

    /** Registra la slice de un propietario; una sola vez por propietario. */
    void attach(WordAvailability &slice);

    /**
     * Comprueba que hay una slice por lane o ninguna. Se llama al terminar
     * de construir los grupos, antes de admitir trabajo.
     */
    void validate() const;

    /** Hay slices: los riesgos por rangos están habilitados. */
    bool enabled() const;

    /** Propietario de una palabra mapeada. Hoy, la lane que la contiene. */
    static DataOwner ownerOf(const MappedVrfFragment &word);

    /** Slice del propietario de la palabra; panic si no existe. */
    WordAvailability &sliceFor(const MappedVrfFragment &word) const;

    /** Consultas y liberación encaminadas al propietario de la palabra. */
    bool readable(CommandKey command, const MappedVrfFragment &word) const;
    bool writable(CommandKey command, const MappedVrfFragment &word) const;
    void releaseMemory(CommandKey command, const MappedVrfFragment &word);

    /** Alta y baja de un comando en todas las slices. */
    void open(CommandKey command);
    void close(CommandKey command, bool discard);

    /** Ninguna slice tiene comandos registrados. */
    bool empty() const;

  private:
    // Slice de cada propietario de clase Lane, indexada por LaneId.
    std::vector<WordAvailability *> laneSlices;
    uint32_t attached = 0;
};

} // namespace gem5::vector_engine

#endif // __CPU_VECTOR_ENGINE_VPU_REGISTER_FILE_AVAILABILITY_DIRECTORY_HH__
