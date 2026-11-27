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

#ifndef __CPU_VECTOR_ENGINE_VPU_MASK_MASK_UNIT_HH__
#define __CPU_VECTOR_ENGINE_VPU_MASK_MASK_UNIT_HH__

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include "cpu/vector_engine/common/backend_task.hh"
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
 * Unidad de máscaras (fase 3.2), como la MASKU de Ara: lee v0 y entrega a
 * cada lane los bits de máscara de los elementos que ejecuta. Es una
 * unidad global con un agente por lane, igual que SlideUnit: lee cada
 * palabra de v0 en el LRF que la posee y envía los bits desde esa lane.
 *
 * Por qué hace falta: el bit del elemento i está en el bit i de v0 (RVV
 * 1.0, edición 20240411, Mask Register Layout), mientras que los datos
 * del elemento están donde el AddressMapper coloca su byte i * EEW/8. En
 * general son lanes distintas, así que la máscara cruza la red.
 *
 * Plan de una tarea (MaskTask):
 *
 * - Palabras de v0: los bytes [vstart / 8, ceil(vl / 8)) de v0, cortados
 *   por el mapper en palabras, cada una en su lane.
 * - Palabras destino: destinationRange cortado en palabras. Con un solo
 *   EEW, cada una coincide con un fragmento de lane. Sus elementos son
 *   contiguos y alineados a laneWordBytes / EEW, que divide a los 8 *
 *   laneWordBytes bits de una palabra de v0: los bits de una palabra
 *   destino están siempre en una sola palabra de v0.
 * - Predicado: los bytes de v0 que contienen los bits de una palabra
 *   destino. Viajan sin reordenar, como TransferKind::Predicate. Para la
 *   aritmética van de la lane de v0 a la del destino, sin red si
 *   coinciden. Para una slide (fase 3.2-B) o un acceso a memoria (3.2-C)
 *   van por un canal directo a SlideUnit o AraVLSU, unidades globales que
 *   reservan su recepción con su propio recurso: el buffer de ensamblado
 *   de la palabra destino o la cola de predicados de la VLSU.
 *
 * Recursos finitos y su ciclo de vida:
 *
 * - taskEntries tareas aceptadas. Sólo la más antigua lee y envía, así que
 *   cada lane recibe los predicados en orden de tarea y, dentro de ella,
 *   en orden creciente de palabra. Ése es el orden en que los consume la
 *   lane dentro de cada clase de unidad, lo que asegura progreso con una
 *   cola de predicados finita y común a las clases.
 * - v0BufferWords palabras de v0: se reservan al publicar la lectura y se
 *   liberan cuando todos sus predicados han sido aceptados por la red o
 *   entregados en la propia lane.
 * - La recepción la reserva la cola de predicados de la lane destino. Un
 *   predicado sin reserva se reintenta en el ciclo siguiente.
 *
 * Dependencias: si el comando está registrado en la disponibilidad por
 * palabras (MaskTask::checkAvailability), una palabra de v0 sólo se lee
 * cuando ningún comando anterior tiene pendiente su escritura (RAW sobre
 * v0 resuelto por palabra, como el resto de operandos). Las esperas sólo
 * apuntan a comandos anteriores, que no dependen de esta unidad: la tarea
 * más antigua siempre progresa. Sin riesgos por rangos, el scoreboard ya
 * impide iniciar un comando enmascarado con v0 pendiente.
 *
 * La tarea termina cuando todos sus predicados han salido; su comando no
 * puede terminar antes de que las lanes los consuman. La interpretación de
 * los bits supone el orden little-endian de RISC-V.
 *
 * Identidades: VrfAccessKey usa requester Mask y accessId = índice de la
 * palabra de v0. TransferKey = (TaskKey de la máscara, índice de la
 * palabra destino). Propietario, mapper, red, LRF, directorio y receptores
 * sobreviven a la unidad hasta isIdle().
 */
class MaskUnit
{
  public:
    using VrfWakeup = std::function<void(LaneId)>;
    using CompletionSender = std::function<void(const UnitCompletion &)>;
    // Cola de predicados de una lane, para las entregas sin red.
    using LocalReceiver = std::function<InterconnectReceiver &(LaneId)>;
    // Receptor de una unidad global consumidora (SlideUnit), por el canal
    // directo; recibe los mismos paquetes Predicate sin pasar por la red.
    using UnitReceiver =
        std::function<InterconnectReceiver &(VectorUnitClass)>;

    // availability puede no tener slices (sin riesgos por rangos).
    MaskUnit(ClockedObject &owner, const AddressMapper &mapper,
             const MaskParameters &parameters, VectorInterconnect &network,
             AvailabilityDirectory &availability, ByteOrder target_byte_order,
             LocalReceiver local_receiver, UnitReceiver unit_receiver,
             VrfWakeup wake_vrf, CompletionSender send_completion);
    ~MaskUnit();
    MaskUnit(const MaskUnit &) = delete;
    MaskUnit &operator=(const MaskUnit &) = delete;

    // Copia la tarea si hay entrada libre; Accepted no indica finalización.
    TransferResult acceptTask(const MaskTask &task);
    // Entrada persistente input del LRF lane_id.
    VrfRequestPort vrfPort(LaneId lane_id, uint32_t input);
    void recvVrfReadResponse(const ReadResponse &response);
    // MaskUnit no escribe el VRF; un WriteAck es un error del modelo.
    void recvVrfWriteAck(const WriteAck &ack);
    void wakeup();

    bool
    isIdle() const
    {
        return tasks.empty() && !progressEvent.scheduled();
    }

  private:
    enum class ReadPhase
    {
        Idle,
        Offered,
        Granted,
        Done,
        Released
    };
    /** Palabra de v0: lectura, datos y predicados que alimenta. */
    struct MaskWord
    {
        MappedVrfFragment mapping;
        // Bytes de v0 de esta palabra dentro del rango de la máscara.
        ByteRange range;
        ReadPhase phase = ReadPhase::Idle;
        std::optional<VrfRequest> request;
        Tick eligibleAt = 0;
        Tick publishedAt = 0;
        ByteBuffer data;
        // Palabras destino [firstDestination, endDestination).
        std::size_t firstDestination = 0;
        std::size_t endDestination = 0;
    };
    /** Palabra destino: lane y elementos que controla su predicado. */
    struct DestinationWord
    {
        LaneId lane = 0;
        ByteRange range;
        // Bytes de v0 con los bits de sus elementos.
        ByteRange maskBytes;
        std::size_t maskWord = 0;
    };
    struct TaskState
    {
        MaskTask task;
        std::vector<MaskWord> words;
        std::vector<DestinationWord> destinations;
        std::size_t nextRead = 0;
        // Palabra de v0 cuyos predicados se envían y siguiente destino.
        std::size_t nextSendWord = 0;
        std::size_t nextDestination = 0;
        uint32_t buffersInUse = 0;
        // Lecturas ofrecidas y no concedidas, por lane y en orden.
        std::vector<std::deque<std::size_t>> offers;
    };

    ModuleStats stats;
    statistics::Scalar v0Reads;
    statistics::Scalar predicatesLocal;
    statistics::Scalar predicatesRemote;
    statistics::Scalar predicatesDirect;
    statistics::Scalar predicateBytes;
    statistics::Scalar predicateRetries;
    statistics::Scalar v0RangeWaitCycles;
    statistics::Scalar v0BufferWaitCycles;
    ClockedObject &owner;
    const AddressMapper &mapper;
    const MaskParameters &parameters;
    VectorInterconnect &network;
    AvailabilityDirectory &availability;
    LocalReceiver localReceiver;
    UnitReceiver unitReceiver;
    VrfWakeup wakeVrf;
    CompletionSender sendCompletion;
    // De más antigua a más joven; sólo la primera avanza.
    std::deque<TaskState> tasks;
    EventFunctionWrapper progressEvent;

    void validateTask(const MaskTask &task) const;
    TaskState buildPlan(const MaskTask &task) const;
    std::optional<VrfOffer> peekOffer(LaneId lane_id, uint32_t input) const;
    void recvVrfGrant(const VrfAccessKey &key);
    bool publishReads(TaskState &state, std::vector<bool> &woken);
    bool sendPredicates(TaskState &state);
    TransferResult deliver(TaskState &state, std::size_t destination);
    void evaluate();
    void finish();
};

} // namespace gem5::vector_engine

#endif // __CPU_VECTOR_ENGINE_VPU_MASK_MASK_UNIT_HH__
