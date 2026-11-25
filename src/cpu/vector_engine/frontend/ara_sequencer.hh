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

#ifndef __CPU_VECTOR_ENGINE_FRONTEND_ARA_SEQUENCER_HH__
#define __CPU_VECTOR_ENGINE_FRONTEND_ARA_SEQUENCER_HH__

#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <variant>
#include <vector>

#include "cpu/vector_engine/common/backend_task.hh"
#include "cpu/vector_engine/common/module_stats.hh"
#include "cpu/vector_engine/common/unit_completion.hh"
#include "cpu/vector_engine/frontend/command_queue.hh"
#include "cpu/vector_engine/frontend/vector_scoreboard.hh"
#include "sim/clocked_object.hh"
#include "sim/eventq.hh"

namespace gem5::vector_engine::detail
{

/**
 * AraSequencer conserva aquí cada comando iniciado y su tarea hasta
 * entregar su finalización. Puede haber hasta max_active_commands.
 */
struct ActiveCommandState
{
    VectorCommand command;

    // AraSequencer crea una tarea para [vstart, vl), salvo si está vacío.
    // Conserva el mismo descriptor y TaskKey cuando la unidad devuelve Retry.
    // CollectiveTask (fase 3.6-C) aún no la crea ningún comando.
    std::optional<
        std::variant<ArithmeticTask, MemoryTask, SlideTask, CollectiveTask>>
        task;

    // La unidad la ha aceptado, pero no terminado; AraSequencer no la reenvía.
    bool taskAccepted = false;

    // Registrado en la disponibilidad por palabras (chaining por rangos);
    // se da de baja al cerrar el comando.
    bool rangesOpen = false;

    // La unidad responde cuando terminan los accesos y las escrituras.
    // AraSequencer comprueba que TaskKey corresponde a la tarea conservada.
    std::optional<UnitCompletion> completion;

    // Comando enmascarado (fase 3.2): tarea de MaskUnit con MaskTaskId,
    // su envío y su finalización. El comando sólo se cierra con las dos
    // finalizaciones; la de la unidad ya implica que las lanes consumieron
    // todos los predicados.
    std::optional<MaskTask> maskTask;
    bool maskAccepted = false;
    std::optional<UnitCompletion> maskCompletion;

    // Fase 3.4-B: posterior a un fault de memoria. Sin reserva en el
    // scoreboard si se canceló antes de empezar (estaba en la cola).
    bool cancelled = false;
    bool reserved = true;

    // Fase 3.5-A, sólo memoria: la VLSU informó de que ninguna dirección
    // activa puede fallar por traducción (o el rango estaba vacío), y si
    // ya se notificó a la CPU. startedAt mide esa espera.
    bool addressesChecked = false;
    bool checkNotified = false;
    Tick startedAt = 0;

    // Fase 3.5-C: un comando posterior terminó (con Success o con fault)
    // mientras éste seguía activo. Un fault de éste ya no sería preciso.
    bool youngerFinished = false;

    // Todas las finalizaciones esperadas han llegado.
    bool
    completed() const
    {
        return completion && (!maskTask || maskCompletion);
    }
};

} // namespace gem5::vector_engine::detail

namespace gem5::vector_engine
{

/**
 * Inicia en orden los comandos de CommandQueue y mantiene varios activos.
 * Recibe comandos ya validados estructuralmente y admitidos por la cola.
 *
 * Sólo la cabeza de pendientes puede iniciar, sin bypass. Antes de hacerlo
 * se comprueban, en este orden de diagnóstico no excluyente:
 *
 * - capacidad: hay menos de max_active_commands activos;
 * - barrera de memoria, con memory_compute_overlap desactivado: la memoria
 *   no convive con aritmética ni slides. Varias instrucciones de memoria,
 *   cargas (fase 3.4-B) o stores (3.4-C), pueden estar activas a la vez;
 *   la VLSU limita cuántas acepta;
 * - barrera de seguridad de fault, con memory_compute_overlap (fase
 *   3.5-A): un comando aritmético o una slide no inicia mientras un
 *   comando de memoria anterior no tenga sus direcciones comprobadas. La
 *   memoria posterior sí inicia: la traducción va en orden y no traduce
 *   nada posterior a un fault. La memoria tampoco espera a la aritmética
 *   anterior, que no produce traps (RVV 1.0 sólo acumula flags);
 * - aislamiento: un comando con vstart != 0 se ejecuta solo;
 * - dependencias: VectorScoreboard no detecta RAW, WAR ni WAW con los
 *   comandos activos (todos anteriores, porque el inicio es en orden).
 *   Con riesgos por rangos, un RAW (fase 3.3-A, range_chaining), WAR
 *   (3.3-B, range_war) o WAW (3.3-B2, range_waw) entre comandos
 *   aritméticos o de memoria (fase 3.5-B) no impide iniciar: los comandos
 *   se registran en la disponibilidad por palabras y cada lane, o la
 *   VLSU, espera la palabra que lee o que va a escribir. Los riesgos
 *   desactivados y cualquiera con slides siguen aquí.
 *
 * Al iniciar, el comando reserva sus registros y pasa a iniciado en la
 * cola, que conserva su crédito. Las tareas se envían en orden de inicio;
 * una tarea en Retry retiene el envío de las posteriores. Las unidades
 * pueden terminar desordenadas: cada finalización se asocia por TaskKey y
 * produce un único completed por comando. Al cerrar un comando se libera
 * su reserva del scoreboard, se notifica a la CPU y después se devuelve
 * su crédito a la cola. La reserva sólo se libera cuando la unidad
 * confirma todas sus escrituras; el chaining por rangos no la adelanta,
 * sólo traslada los riesgos habilitados a las lecturas y writebacks.
 *
 * Se inicia como máximo un comando por ciclo, y el cierre de un comando
 * permite iniciar otro a partir del ciclo siguiente.
 *
 * Direcciones comprobadas (fase 3.5-A). La VLSU informa con
 * recvAddressesChecked cuando ninguna dirección activa de un comando de
 * memoria puede fallar por traducción; un rango vacío lo está al iniciar.
 * El sequencer lo notifica a la CPU (addressesChecked) en orden de inicio
 * y antes de su completed. Con la barrera de seguridad, cuando un comando
 * aritmético o una slide escribe el VRF ninguna memoria anterior puede
 * tener ya un fault de traducción: sus efectos son seguros sin retener
 * versiones jóvenes (decisión de la fase 3.5, como CVA6 con Ara).
 *
 * Error de acceso tardío (fase 3.5-C). Un fault de traducción nunca deja
 * detrás comandos con efectos (barrera de seguridad), pero un error de
 * acceso llega después de comprobar las direcciones. Antes de cancelar,
 * finish() termina la simulación con fatal() si algún comando posterior
 * ya tiene efectos o la CPU pudo retirarlo: uno que no es memoria activo,
 * una memoria con sus direcciones comprobadas o uno que ya terminó. El
 * backend comprueba aparte los bloques de instrucciones posteriores que
 * ya llegaron a memoria.
 *
 * Fault de memoria (fase 3.4-B). Al cerrar un comando con MemoryFault, los
 * posteriores no deben tener efectos: Minor los descartará al tomar el
 * trap. Los activos cuya tarea ya aceptó la VLSU los cancela ella; los que
 * aún no la entregaron se cierran aquí (o se entregan marcados como
 * cancelados si su tarea de máscara ya está en MaskUnit, para que la VLSU
 * descarte sus predicados); los que esperan en la cola se cierran sin
 * empezar. Todos terminan con CompletionStatus::Cancelled.
 *
 * Un comando aritmético (fase 3.2-A), slide (3.2-B) o de memoria (3.2-C)
 * enmascarado tiene además una tarea de MaskUnit (MaskTaskId) que reparte
 * los bits de v0 a quien escribe su destino o lee su fuente de store. Se envía
 * antes que la de las lanes del mismo comando y, como todas, en orden de
 * inicio; el comando se cierra cuando llegan ambas finalizaciones. La
 * dependencia de v0 está en el scoreboard como la de cualquier fuente.
 *
 * El propietario conecta los envíos a TaskDistributor, AraVLSU y SlideUnit
 * y llama a wakeup después de dispatch. Una slide no es barrera de
 * memoria: sólo respeta capacidad, aislamiento y dependencias. Las unidades
 * copian la tarea al aceptarla y llaman a recvCompletion sólo después de
 * cerrar accesos y writebacks. Los callbacks pueden responder durante el
 * envío; no destruyen el módulo.
 *
 * El propietario, la cola y los receptores deben sobrevivir al sequencer.
 * La destrucción no sustituye drain ni cancela tareas aceptadas.
 */
class AraSequencer
{
  public:
    using ArithmeticSender =
        std::function<TransferResult(const ArithmeticTask &)>;
    using MemorySender = std::function<TransferResult(const MemoryTask &)>;
    using SlideSender = std::function<TransferResult(const SlideTask &)>;
    using MaskSender = std::function<TransferResult(const MaskTask &)>;
    // Trabajos colectivos (fase 3.6-C), conectados a CollectiveUnit. Ningún
    // comando los crea todavía: makeTask no produce CollectiveTask.
    using CollectiveSender =
        std::function<TransferResult(const CollectiveTask &)>;

    /**
     * Ganchos de los riesgos por rangos. open registra, en orden de inicio,
     * las palabras que leerá y escribirá un comando aritmético o de
     * memoria (fase 3.5-B); close lo da de baja al cerrarlo, descartando lo
     * pendiente si el segundo argumento es true (memoria con fault o
     * cancelada). raw (3.3-A), war (3.3-B) y waw (3.3-B2) indican qué
     * riesgos dejan de bloquear el inicio. Sin ganchos, o sin ningún
     * riesgo habilitado, el comportamiento es el del hito 2.
     * slides (3.6-A) registra también las slides, con los mismos riesgos
     * habilitados; sin él siguen resolviéndose por comando completo.
     */
    struct RangeChaining
    {
        std::function<void(const VectorCommand &)> open;
        std::function<void(CommandKey, bool)> close;
        bool raw = false;
        bool war = false;
        bool waw = false;
        bool slides = false;

        bool
        enabled() const
        {
            return open && close && (raw || war || waw);
        }
    };

    AraSequencer(ClockedObject &owner, CommandQueue &queue,
                 CpuCompletionEndpoint &completion_endpoint,
                 uint32_t vlen_bytes, uint32_t max_active_commands,
                 ArithmeticSender send_arithmetic, MemorySender send_memory,
                 SlideSender send_slide, MaskSender send_mask,
                 CollectiveSender send_collective,
                 RangeChaining range_chaining, bool memory_compute_overlap);

    ~AraSequencer();

    AraSequencer(const AraSequencer &) = delete;
    AraSequencer &operator=(const AraSequencer &) = delete;

    // Programa progreso, nunca ejecuta el comando directamente.
    void wakeup();

    // La unidad puede responder durante la llamada de envío.
    void recvCompletion(const UnitCompletion &completion);

    // La VLSU informa de que las direcciones de un comando de memoria activo
    // ya no pueden fallar por traducción (fase 3.5-A). Sólo registra.
    void recvAddressesChecked(CommandKey command);

    // Sólo describe este módulo, no el drain global de la VPU.
    bool
    isIdle() const
    {
        return active.empty() && !progressEvent.scheduled();
    }

  private:
    using BackendTask =
        std::variant<ArithmeticTask, MemoryTask, SlideTask, CollectiveTask>;

    /** Causas, no excluyentes, por las que la cabeza no puede iniciar. */
    struct StartBlockers
    {
        bool capacity = false;
        bool memoryBarrier = false;
        // Fase 3.5-A: memoria anterior sin direcciones comprobadas.
        bool faultGate = false;
        bool isolation = false;
        HazardSet hazards;

        bool
        any() const
        {
            return capacity || memoryBarrier || faultGate || isolation ||
                   hazards.any();
        }
    };

    /**
     * Espera de la cabeza actual. Se reparte entre las causas vigentes en
     * cada evaluación; el intervalo se cierra al iniciar o cambiar causas
     * y se parte en cada volcado de estadísticas.
     */
    struct HeadWait
    {
        CommandKey command;
        Tick since = 0;
        StartBlockers blockers;
    };

    ModuleStats stats;
    statistics::Scalar arithmeticCommands;
    statistics::Scalar loadCommands;
    statistics::Scalar storeCommands;
    statistics::Scalar slideCommands;
    statistics::Scalar emptyCommands;
    statistics::Scalar maskedCommands;
    statistics::Scalar cancelledCommands;
    statistics::Scalar overlappedStarts;
    statistics::Scalar chainedStarts;
    statistics::Scalar rangeWarStarts;
    statistics::Scalar rangeWawStarts;
    statistics::Scalar multiActiveTicks;
    statistics::Scalar capacityWaitTicks;
    statistics::Scalar memoryBarrierWaitTicks;
    statistics::Scalar faultGateWaitTicks;
    statistics::Scalar addressChecks;
    statistics::Scalar addressCheckTicks;
    statistics::Scalar mixedActiveTicks;
    statistics::Scalar isolationWaitTicks;
    statistics::Scalar hazardWaitTicks;
    statistics::Scalar rawWaitTicks;
    statistics::Scalar warWaitTicks;
    statistics::Scalar wawWaitTicks;
    ClockedObject &owner;
    CommandQueue &queue;
    CpuCompletionEndpoint &completionEndpoint;

    // Mismo VLEN inmutable que recibe CommandQueue.
    const uint32_t vlenBytes;
    const uint32_t maxActiveCommands;
    // Fase 3.5-A: barrera de seguridad de fault en lugar de la de memoria.
    const bool memoryComputeOverlap;

    ArithmeticSender sendArithmetic;
    MemorySender sendMemory;
    SlideSender sendSlide;
    MaskSender sendMask;
    CollectiveSender sendCollective;
    RangeChaining rangeChaining;

    // Comandos iniciados, en orden de inicio (de más antiguo a más joven).
    std::vector<detail::ActiveCommandState> active;
    VectorScoreboard scoreboard;
    std::optional<HeadWait> headWait;
    // Comandos de la cola posteriores a un fault: se cierran sin empezar.
    std::set<CommandKey> cancelQueued;
    Tick lastOccupancyChange = 0;
    EventFunctionWrapper progressEvent;

    void evaluate();
    BackendTask makeTask(const VectorCommand &command) const;
    // Tarea de MaskUnit de un comando enmascarado con rango no vacío;
    // start() fija checkAvailability.
    MaskTask makeMaskTask(const BackendTask &task) const;
    static const UnitTask &taskOf(const detail::ActiveCommandState &state);
    static bool isMemory(const VectorCommand &command);
    // Un comando cuyas lecturas y escrituras pueden esperarse por palabra:
    // los aritméticos (ALU y FPU), desde la fase 3.5-B los de memoria y,
    // con rangeChaining.slides (3.6-A), las slides.
    bool isChainable(const VectorCommand &command) const;
    // El comando se registra en la disponibilidad por palabras.
    bool registersRanges(const VectorCommand &command) const;
    // Riesgos que pueden resolverse por palabras para este comando.
    bool relaxesRaw(const VectorCommand &command) const;
    bool relaxesWar(const VectorCommand &command) const;
    bool relaxesWaw(const VectorCommand &command) const;
    StartBlockers blockersFor(const VectorCommand &command) const;
    void accountHeadWait(const std::optional<VectorCommand> &head,
                         const StartBlockers &blockers);
    // Suma el tramo abierto de la espera de la cabeza y lo reinicia.
    void closeHeadWaitPart();
    void noteOccupancyChange();
    // Ganchos de ModuleStats::setIntervalHooks para volcados y resets.
    void flushOpenIntervals();
    void restartOpenIntervals();
    void start(const VectorCommand &command);
    // Inicia sin efectos un comando de la cola posterior a un fault.
    void startCancelled(const VectorCommand &command);
    // Cancela los posteriores a active[index], que acaba de fallar.
    void cancelYounger(std::size_t index);
    // fatal() si el fault de active[index] no puede ser preciso (3.5-C).
    void checkPreciseFault(std::size_t index) const;
    // Notifica a la CPU, en orden de inicio, las comprobaciones recibidas.
    void notifyAddressChecks();
    bool sendPendingTasks();
    bool finishCompleted();
    void finish(std::size_t index);
};

} // namespace gem5::vector_engine

#endif // __CPU_VECTOR_ENGINE_FRONTEND_ARA_SEQUENCER_HH__
