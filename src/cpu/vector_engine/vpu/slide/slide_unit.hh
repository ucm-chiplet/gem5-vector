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

#ifndef __CPU_VECTOR_ENGINE_VPU_SLIDE_SLIDE_UNIT_HH__
#define __CPU_VECTOR_ENGINE_VPU_SLIDE_SLIDE_UNIT_HH__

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
 * Ejecutor de vslide1up.vx y vslide1down.vx, con o sin máscara (RVV 1.0,
 * edición 20240411, Vector Slide Instructions). Es una unidad global, como
 * la SLDU de Ara, con un agente por lane: cada agente ofrece accesos a su
 * LRF y recibe los paquetes de la red dirigidos a esa lane. No es una SLDU
 * completa: sólo desplaza un elemento.
 *
 * Plan de la tarea. El rango activo de destino es [vstart, vl). El mapper
 * divide sus bytes en palabras destino, cada una en su lane. Las fuentes se
 * derivan del desplazamiento, no del rango de destino: up lee vs2[i-1] y
 * down vs2[i+1]; el escalar ocupa el índice 0 (up, sólo si vstart == 0) o
 * vl-1 (down). Las palabras fuente se obtienen también del mapper. Cada
 * palabra destino se forma con piezas: bytes de una palabra fuente que van
 * a ella. Una pieza es local si fuente y destino están en la misma lane;
 * si no, viaja por VectorInterconnect en paquetes de como máximo
 * maxPacketBytes, con TransferKey = (TaskKey, índice de pieza).
 *
 * Recursos finitos por lane y su ciclo de vida:
 *
 * - Buffer de ensamblado: se reserva para una palabra destino en orden
 *   ascendente, antes de leer sus fuentes. Incluye la recepción de sus
 *   piezas remotas, así que reserveReception() siempre puede aceptar. Se
 *   libera con el WriteAck de la palabra.
 * - Buffer de fuente: se reserva al publicar la lectura de una palabra
 *   fuente, sólo cuando todos sus destinos tienen ensamblado. Se libera
 *   cuando sus piezas locales se han copiado y las remotas se han aceptado
 *   en la red. La red copia los datos aceptados.
 *
 * Las lecturas se publican en orden ascendente de palabra. Como cada fuente
 * alimenta como mucho dos destinos consecutivos y hay al menos dos buffers
 * de ensamblado por lane, la palabra destino más antigua siempre progresa.
 *
 * Solapamiento. Admisión rechaza vd == vs2 en up, porque RVV lo reserva. En
 * down lo admite: la escritura de una palabra destino espera a que se hayan
 * leído todas las palabras fuente que solapan sus bytes. No depende del
 * orden de llegada de los paquetes ni del scoreboard, que no ve riesgos
 * internos de un comando.
 *
 * Las escrituras sólo habilitan los bytes de [vstart, vl): los elementos
 * anteriores y el tail se conservan, lo que también es válido con vta=1.
 *
 * Predicación (fase 3.2-B). En una slide enmascarada, el bit i de v0
 * decide si se escribe el destino i, también el que recibe el escalar
 * (0 en up, vl-1 en down); los inactivos conservan su valor, válido con
 * mu y con ma. MaskUnit entrega los bits de cada palabra destino por un
 * canal directo (predicateReceiver), sin red, como la MASKU de Ara a su
 * SLDU. La recepción sólo se reserva en una palabra con buffer de
 * ensamblado: no hace falta otro recurso. La escritura espera a su
 * predicado y sólo habilita los bytes activos; una palabra sin activos se
 * escribe sin bytes. Las fuentes se leen igual: la máscara se aplica al
 * destino. Progreso: MaskUnit envía en orden de palabra y el ensamblado
 * se reserva en ese mismo orden, así que la palabra más antigua sin
 * escribir siempre puede recibir su predicado.
 * La tarea termina con el último WriteAck; recibir un paquete no completa
 * su escritura. Una sola tarea activa a la vez; otra recibe Retry.
 *
 * Disponibilidad por palabras (fase 3.6-A). Si la tarea llega con
 * checkAvailability, su comando está registrado en WordAvailability:
 *
 * - Una lectura de fuente sólo se publica cuando su palabra es readable
 *   en la slice de su lane, es decir, cuando ningún comando anterior
 *   tiene pendiente su escritura (chaining con la slide como
 *   consumidora). Las lecturas siguen en orden ascendente: la primera
 *   retenida detiene a las siguientes, y su buffer de fuente no se
 *   reserva hasta entonces.
 * - Una escritura de destino sólo se publica cuando su palabra es
 *   writable en la slice de su lane: ningún comando anterior tiene
 *   pendiente su lectura ni su escritura (WAR y WAW). Una palabra retenida
 *   no detiene a las demás, que ya pueden escribirse en otro orden.
 * - El LRF publica cada lectura y cada WriteAck: un consumidor posterior
 *   ve la palabra destino en cuanto se escribe (chaining con la slide
 *   como productora). La disponibilidad no viaja aparte por la red: los
 *   bytes ya la han cruzado antes de la escritura que se publica.
 *
 * Las dos condiciones son monótonas (sólo esperan a comandos anteriores,
 * que no dependen de esta tarea), así que comprobarlas al publicar basta.
 * Un acceso retenido se reevalúa en cada ciclo de la VPU, como en la VLSU.
 * Progreso: la palabra retenida espera a comandos anteriores que no usan
 * recursos de esta unidad, y el buffer de ensamblado sigue reservándose
 * en orden.
 *
 * Ritmo de la SLDU de Ara (fase 4.0-D, rowSteps). Ara procesa una fila de
 * palabras (los bytes [r·L·W, (r+1)·L·W) del grupo, una palabra por lane)
 * en cada paso, y cada paso copia hasta cerrar la fila fuente o la
 * destino. Una fila destino gasta así un paso por cada fila fuente que la
 * alimenta: 2 en una slide de un elemento. Con rowSteps las filas destino
 * se forman en orden, cuando todas sus piezas han llegado, a razón de un
 * paso por ciclo de la VPU; ninguna escritura de la fila se publica antes.
 * Con releaseOnGrant el buffer de ensamblado se libera al conceder el LRF
 * la escritura, como la cola de resultados de Ara cuando la lane la
 * acepta; la tarea sigue terminando con el último WriteAck, como el
 * final_gnt de Ara.
 *
 * Identidades: VrfAccessKey usa requester Slide y accessId 2k para leer la
 * fuente k y 2j+1 para escribir el destino j, únicos en la tarea. Las
 * respuestas y entregas se localizan por clave, nunca por orden.
 *
 * Propietario, mapper, red, LRF y receptores sobreviven al módulo hasta
 * isIdle(). Los callbacks no pueden destruirlo. Tras un Retry de la red, el
 * paquete y su clave se conservan y se reintentan en el ciclo siguiente.
 */
class SlideUnit
{
  public:
    using VrfWakeup = std::function<void(LaneId)>;
    using CompletionSender = std::function<void(const UnitCompletion &)>;

    // availability puede no tener slices (sin riesgos por rangos); debe
    // sobrevivir a la unidad. Una tarea con checkAvailability la requiere.
    SlideUnit(ClockedObject &owner, const AddressMapper &mapper,
              const SlideParameters &parameters, VectorInterconnect &network,
              AvailabilityDirectory &availability, ByteOrder target_byte_order,
              VrfWakeup wake_vrf, CompletionSender send_completion);
    ~SlideUnit();
    SlideUnit(const SlideUnit &) = delete;
    SlideUnit &operator=(const SlideUnit &) = delete;

    // Copia la tarea si no hay otra activa; Accepted no indica finalización.
    TransferResult acceptTask(const SlideTask &task);
    // Canal directo de MaskUnit para los predicados (fase 3.2-B).
    InterconnectReceiver &predicateReceiver();
    // Entrada persistente input del LRF lane_id: ofrece el input-ésimo
    // acceso publicado y no concedido de esa lane.
    VrfRequestPort vrfPort(LaneId lane_id, uint32_t input);
    // Receptor de la red para lane_id; vive tanto como esta unidad.
    InterconnectReceiver &receiver(LaneId lane_id);
    void recvVrfReadResponse(const ReadResponse &response);
    void recvVrfWriteAck(const WriteAck &ack);
    // Programa evaluación en el siguiente ciclo, nunca avanza directamente.
    void wakeup();

    // Estado local; el propietario consulta también red y LRF.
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
        LaneReceiver(SlideUnit &unit, LaneId lane) : unit(unit), lane(lane) {}
        bool reserveReception(TransferKey key, TransferKind kind,
                              uint32_t bytes) override;
        void receive(const InterconnectPacket &packet) override;

      private:
        SlideUnit &unit;
        const LaneId lane;
    };

    /** Receptor de predicados de MaskUnit; reenvía a la unidad. */
    class PredicateInput : public InterconnectReceiver
    {
      public:
        explicit PredicateInput(SlideUnit &unit) : unit(unit) {}
        bool reserveReception(TransferKey key, TransferKind kind,
                              uint32_t bytes) override;
        void receive(const InterconnectPacket &packet) override;

      private:
        SlideUnit &unit;
    };

    enum class AccessPhase
    {
        Idle,
        Offered,
        Granted,
        Done
    };
    enum class PiecePhase
    {
        // Esperando los datos de su fuente.
        Waiting,
        // Datos capturados; una pieza remota espera que la red la acepte.
        Ready,
        // Aceptada por la red, todavía sin entregar.
        InFlight,
        // Bytes copiados en el buffer de ensamblado.
        Delivered
    };

    /** Acceso al VRF de una palabra, publicado hasta su respuesta. */
    struct WordAccess
    {
        LaneId lane = 0;
        // Bytes relativos al grupo; están en una sola palabra del VRF.
        ByteRange range;
        // Palabra mapeada, para consultar la disponibilidad (fase 3.6-A).
        MappedVrfFragment word;
        AccessPhase phase = AccessPhase::Idle;
        std::optional<VrfRequest> request;
        Tick eligibleAt = 0;
        Tick publishedAt = 0;
    };
    struct SourceWord
    {
        WordAccess access;
        // Piezas que se cortan de esta palabra y destino más joven que
        // alimentan; la lectura espera a que éste tenga ensamblado.
        std::vector<std::size_t> pieces;
        std::size_t lastDestination = 0;
        ByteBuffer data;
        // Piezas remotas capturadas que la red aún no ha aceptado.
        std::size_t unsentPieces = 0;
        bool bufferHeld = false;
    };
    struct DestinationWord
    {
        WordAccess access;
        bool allocated = false;
        ByteBuffer data;
        std::size_t missingPieces = 0;
        // Fuentes [aliasFirst, aliasEnd) que solapan estos bytes cuando
        // vd == vs2; deben estar leídas antes de publicar la escritura.
        std::size_t aliasFirst = 0;
        std::size_t aliasEnd = 0;
        // Slide enmascarada: recepción reservada, predicado recibido y
        // bytes de los elementos activos que habilita la escritura.
        bool predicateReserved = false;
        bool predicateReady = false;
        ByteEnable writeEnable;
        // Fase 4.0-D: fila de la SLDU y ensamblado ya liberado al conceder.
        std::size_t row = 0;
        bool assemblyReleased = false;
    };
    /** Fila destino de la SLDU (fase 4.0-D). */
    struct Row
    {
        std::vector<std::size_t> destinations;
        uint32_t steps = 1;
        std::optional<Tick> formedAt;
    };
    struct Piece
    {
        std::size_t source = 0;
        std::size_t destination = 0;
        ByteRange sourceRange;
        ByteRange destinationRange;
        bool remote = false;
        bool receptionReserved = false;
        PiecePhase phase = PiecePhase::Waiting;
    };
    /** Acceso ofrecido a un LRF: lectura de fuente o escritura de destino. */
    struct Offer
    {
        bool write = false;
        std::size_t index = 0;
    };
    struct TaskState
    {
        SlideTask task;
        uint32_t elementBytes = 0;
        std::vector<SourceWord> sources;
        std::vector<DestinationWord> destinations;
        std::vector<Piece> pieces;
        // Palabra destino que recibe el escalar, si su índice está activo.
        std::optional<std::size_t> scalarDestination;
        uint32_t scalarOffset = 0;
        std::size_t nextAllocation = 0;
        std::size_t nextRead = 0;
        std::size_t nextWriteScan = 0;
        std::size_t writesDone = 0;
        std::vector<uint32_t> assemblyInUse;
        std::vector<uint32_t> sourcesInUse;
        // Accesos ofrecidos y no concedidos, por lane y en orden.
        std::vector<std::deque<Offer>> offers;
        // Piezas remotas listas para enviar, en orden de captura.
        std::deque<std::size_t> readyRemote;
        // Fase 4.0-D: filas destino, siguiente por formar y fin del último
        // paso de la SLDU.
        std::vector<Row> rows;
        std::size_t nextRow = 0;
        Tick lastStepAt = 0;
    };

    ModuleStats stats;
    statistics::Scalar slide1UpTasks;
    statistics::Scalar slide1DownTasks;
    statistics::Scalar sourceReads;
    statistics::Scalar destinationWrites;
    statistics::Scalar localBytes;
    statistics::Scalar remoteBytes;
    statistics::Scalar packetsAccepted;
    statistics::Scalar packetRetries;
    statistics::Scalar scalarInsertions;
    statistics::Scalar assemblyStalls;
    statistics::Scalar sourceBufferStalls;
    statistics::Scalar aliasWriteStalls;
    statistics::Scalar predicatesReceived;
    statistics::Scalar predicateWriteStalls;
    statistics::Scalar inactiveElements;
    statistics::Scalar rangeReadStalls;
    statistics::Scalar rangeWriteStalls;
    statistics::Scalar rowSteps;
    statistics::Scalar rowStepWaits;
    ClockedObject &owner;
    const AddressMapper &mapper;
    const SlideParameters &parameters;
    VectorInterconnect &network;
    AvailabilityDirectory &availability;
    const ByteOrder targetByteOrder;
    VrfWakeup wakeVrf;
    CompletionSender sendCompletion;
    std::vector<std::unique_ptr<LaneReceiver>> receivers;
    std::unique_ptr<PredicateInput> predicateInput;
    std::optional<TaskState> active;
    EventFunctionWrapper progressEvent;

    void validateTask(const SlideTask &task) const;
    void buildPlan(TaskState &state) const;
    void addPieces(TaskState &state, std::size_t destination,
                   const ByteRange &range, int64_t shift) const;
    VrfAccess makeAccess(const TaskState &state, bool write,
                         std::size_t index) const;
    WordAccess &wordAccess(bool write, std::size_t index);
    std::optional<VrfOffer> peekOffer(LaneId lane_id, uint32_t input) const;
    void recvVrfGrant(const VrfAccessKey &key);
    void publish(bool write, std::size_t index, ByteBuffer data,
                 std::vector<bool> &woken);
    bool allocateDestinations();
    // held indica que la disponibilidad retiene algún acceso (fase 3.6-A).
    bool publishReads(std::vector<bool> &woken, bool &held);
    bool sendRemotePieces();
    bool publishWrites(std::vector<bool> &woken, bool &held);
    // La disponibilidad por palabras permite ya ese acceso (fase 3.6-A).
    bool accessAllowed(bool write, std::size_t index) const;
    bool aliasReady(const DestinationWord &word) const;
    void planRows(TaskState &state) const;
    // Forma las filas completas; paced indica que alguna espera su paso.
    bool formRows(bool &paced);
    bool rowFormed(const DestinationWord &word) const;
    void releaseAssembly(DestinationWord &word);
    void deliverPiece(std::size_t piece, const ByteBuffer &bytes);
    void releaseSourceIfDone(std::size_t source);
    bool reserveReception(LaneId lane, const TransferKey &key, uint32_t bytes);
    void receivePacket(LaneId lane, const InterconnectPacket &packet);
    bool reservePredicate(const TransferKey &key, TransferKind kind);
    void receivePredicate(const InterconnectPacket &packet);
    void evaluate();
    void finish();
};

} // namespace gem5::vector_engine

#endif // __CPU_VECTOR_ENGINE_VPU_SLIDE_SLIDE_UNIT_HH__
