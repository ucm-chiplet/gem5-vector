/* SPDX-License-Identifier: BSD-3-Clause */

#include "cpu/vector_engine/frontend/ara_sequencer.hh"

#include <limits>
#include <utility>

#include "base/logging.hh"
#include "base/trace.hh"
#include "cpu/vector_engine/common/vector_support.hh"
#include "debug/VectorTimeline.hh"

namespace gem5::vector_engine
{

AraSequencer::AraSequencer(ClockedObject &owner, CommandQueue &queue,
                           CpuCompletionEndpoint &completion_endpoint,
                           uint32_t vlen_bytes, uint32_t max_active_commands,
                           ArithmeticSender send_arithmetic,
                           MemorySender send_memory, SlideSender send_slide,
                           MaskSender send_mask,
                           CollectiveSender send_collective,
                           RangeChaining range_chaining,
                           bool memory_compute_overlap)
    : stats(&owner, "sequencer", "commands"),
      arithmeticCommands(&stats, "arithmeticCommands",
                         statistics::units::Count::get(),
                         "Arithmetic commands started"),
      loadCommands(&stats, "loadCommands", statistics::units::Count::get(),
                   "Vector load commands started"),
      storeCommands(&stats, "storeCommands", statistics::units::Count::get(),
                    "Vector store commands started"),
      slideCommands(&stats, "slideCommands", statistics::units::Count::get(),
                    "Vector slide commands started"),
      emptyCommands(&stats, "emptyCommands", statistics::units::Count::get(),
                    "Commands completed without creating a backend task"),
      maskedCommands(&stats, "maskedCommands", statistics::units::Count::get(),
                     "Masked commands started with a mask unit task"),
      cancelledCommands(&stats, "cancelledCommands",
                        statistics::units::Count::get(),
                        "Commands closed without effects after an older "
                        "memory fault"),
      overlappedStarts(&stats, "overlappedStarts",
                       statistics::units::Count::get(),
                       "Commands started while another command was active"),
      chainedStarts(&stats, "chainedStarts", statistics::units::Count::get(),
                    "Commands started with a RAW hazard left to word "
                    "availability (range chaining)"),
      rangeWarStarts(&stats, "rangeWarStarts", statistics::units::Count::get(),
                     "Commands started with a WAR hazard left to word "
                     "availability (range WAR)"),
      rangeWawStarts(&stats, "rangeWawStarts", statistics::units::Count::get(),
                     "Commands started with a WAW hazard left to word "
                     "availability (range WAW)"),
      multiActiveTicks(&stats, "multiActiveTicks",
                       statistics::units::Tick::get(),
                       "Ticks with two or more active commands; open "
                       "intervals are split at each dump"),
      capacityWaitTicks(&stats, "capacityWaitTicks",
                        statistics::units::Tick::get(),
                        "Ticks the queue head waited for an active slot"),
      memoryBarrierWaitTicks(&stats, "memoryBarrierWaitTicks",
                             statistics::units::Tick::get(),
                             "Ticks the queue head waited at a memory "
                             "barrier"),
      faultGateWaitTicks(&stats, "faultGateWaitTicks",
                         statistics::units::Tick::get(),
                         "Ticks the queue head waited for an older memory "
                         "command to check its addresses (phase 3.5-A)"),
      addressChecks(&stats, "addressChecks", statistics::units::Count::get(),
                    "Memory commands whose addresses were checked free of "
                    "translation faults"),
      addressCheckTicks(&stats, "addressCheckTicks",
                        statistics::units::Tick::get(),
                        "Ticks from memory command start to its address "
                        "check, summed over addressChecks"),
      mixedActiveTicks(&stats, "mixedActiveTicks",
                       statistics::units::Tick::get(),
                       "Ticks with memory and non-memory commands active at "
                       "once; open intervals are split at each dump"),
      isolationWaitTicks(&stats, "isolationWaitTicks",
                         statistics::units::Tick::get(),
                         "Ticks the queue head waited for nonzero-vstart "
                         "isolation"),
      hazardWaitTicks(&stats, "hazardWaitTicks",
                      statistics::units::Tick::get(),
                      "Ticks the queue head waited on any RAW/WAR/WAW "
                      "hazard; each interval counted once"),
      rawWaitTicks(&stats, "rawWaitTicks", statistics::units::Tick::get(),
                   "Ticks the queue head waited on a RAW hazard; overlaps "
                   "WAR/WAW, do not add"),
      warWaitTicks(&stats, "warWaitTicks", statistics::units::Tick::get(),
                   "Ticks the queue head waited on a WAR hazard; overlaps "
                   "RAW/WAW, do not add"),
      wawWaitTicks(&stats, "wawWaitTicks", statistics::units::Tick::get(),
                   "Ticks the queue head waited on a WAW hazard; overlaps "
                   "RAW/WAR, do not add"),
      owner(owner),
      queue(queue),
      completionEndpoint(completion_endpoint),
      vlenBytes(vlen_bytes),
      maxActiveCommands(max_active_commands),
      memoryComputeOverlap(memory_compute_overlap),
      sendArithmetic(std::move(send_arithmetic)),
      sendMemory(std::move(send_memory)),
      sendSlide(std::move(send_slide)),
      sendMask(std::move(send_mask)),
      sendCollective(std::move(send_collective)),
      rangeChaining(std::move(range_chaining)),
      progressEvent([this] { evaluate(); }, owner.name() + ".ara_sequencer")
{
    fatal_if(vlenBytes == 0, "AraSequencer requires nonzero VLEN");
    fatal_if(maxActiveCommands == 0,
             "AraSequencer requires at least one active command");
    fatal_if(!sendArithmetic || !sendMemory || !sendSlide || !sendMask ||
                 !sendCollective,
             "AraSequencer requires all task senders");
    fatal_if(static_cast<bool>(rangeChaining.open) !=
                 static_cast<bool>(rangeChaining.close),
             "Range chaining requires both open and close hooks");
    active.reserve(maxActiveCommands);
    // Las esperas de la cabeza y la ocupación son intervalos propios del
    // secuenciador; sin estos ganchos, un volcado perdería el tramo abierto
    // y un reset dejaría entrar tiempo previo en la región medida.
    stats.setIntervalHooks([this] { flushOpenIntervals(); },
                           [this] { restartOpenIntervals(); });
}

AraSequencer::~AraSequencer()
{
    if (progressEvent.scheduled()) {
        owner.deschedule(progressEvent);
    }
}

void
AraSequencer::wakeup()
{
    if (progressEvent.scheduled()) {
        return;
    }

    // Hay algo que examinar si queda una cabeza por iniciar, una tarea por
    // enviar o una finalización por entregar. Las tareas aceptadas sin
    // respuesta progresan en su unidad y no requieren evaluación propia.
    bool needs_progress = !queue.empty();
    for (const auto &state : active) {
        if (state.completed() || (state.task && !state.taskAccepted) ||
            (state.maskTask && !state.maskAccepted) ||
            (state.addressesChecked && !state.checkNotified)) {
            needs_progress = true;
        }
    }

    if (needs_progress) {
        owner.schedule(progressEvent, owner.clockEdge(Cycles(1)));
    }
}

const UnitTask &
AraSequencer::taskOf(const detail::ActiveCommandState &state)
{
    panic_if(!state.task, "Active command has no backend task");

    return std::visit(
        [](const auto &task) -> const UnitTask & { return task.task; },
        *state.task);
}

bool
AraSequencer::isMemory(const VectorCommand &command)
{
    return std::holds_alternative<MemoryCommand>(command.payload);
}

bool
AraSequencer::isChainable(const VectorCommand &command) const
{
    // La VLSU espera por palabra como las lanes (fase 3.5-B), y SlideUnit
    // también si se habilita (fase 3.6-A); si no, las slides se resuelven
    // por comando completo.
    if (std::holds_alternative<SlideCommand>(command.payload)) {
        return rangeChaining.slides;
    }
    return std::holds_alternative<ArithmeticCommand>(command.payload) ||
           isMemory(command);
}

bool
AraSequencer::registersRanges(const VectorCommand &command) const
{
    return rangeChaining.enabled() && isChainable(command);
}

bool
AraSequencer::relaxesRaw(const VectorCommand &command) const
{
    return registersRanges(command) && rangeChaining.raw;
}

bool
AraSequencer::relaxesWar(const VectorCommand &command) const
{
    return registersRanges(command) && rangeChaining.war;
}

bool
AraSequencer::relaxesWaw(const VectorCommand &command) const
{
    return registersRanges(command) && rangeChaining.waw;
}

AraSequencer::BackendTask
AraSequencer::makeTask(const VectorCommand &command) const
{
    const auto &config = command.config;

    // Precondición: comando validado estructuralmente y admitido.
    panic_if(!command.command.valid() ||
                 !VectorSupport::supportsConfiguration(config),
             "Invalid admitted configuration");

    panic_if(config.vstart >= config.vl,
             "Cannot create a task for an empty range");

    panic_if(config.vl > std::numeric_limits<uint32_t>::max() ||
                 config.vstart > std::numeric_limits<uint32_t>::max(),
             "Task element range is not representable");
    const ElementRange elements{
        static_cast<uint32_t>(config.vstart),
        static_cast<uint32_t>(config.vl - config.vstart)};

    // Calcular antes en 64 bits: ByteRange usa campos de 32 bits.
    const auto element_bytes = VectorSupport::elementBytes(config.sewBits);
    const uint64_t offset = uint64_t{elements.firstElement} * element_bytes;
    const uint64_t size = uint64_t{elements.elementCount} * element_bytes;
    const uint64_t end = offset + size;

    panic_if(end > std::numeric_limits<uint32_t>::max(),
             "Task byte range is not representable");

    const auto effective_bytes =
        VectorSupport::groupBytes(vlenBytes, config.lmul);
    panic_if(end > effective_bytes, "Task exceeds effective LMUL capacity");

    const ByteRange range{static_cast<uint32_t>(offset),
                          static_cast<uint32_t>(size)};

    const auto expected_regs = VectorSupport::groupRegisterCount(config.lmul);

    const auto check_register = [&](const VectorRegRef &reg) {
        panic_if(!reg.naturallyAligned() || reg.regCount != expected_regs ||
                     end > uint64_t{vlenBytes} * reg.regCount,
                 "Task range does not fit its register group");
    };

    // Una sola tarea por comando: cero es único dentro de CommandKey.
    const TaskKey key{command.command, TaskId{0}};

    // Comprobar todos los registros que lee o escribe la operación. El
    // escalar y la dirección ya capturados no son grupos del VRF. La
    // máscara no usa el grupo del comando: es v0, un único registro con
    // un bit por elemento, que siempre cabe en él.
    for (const auto &operand : describeOperands(command)) {
        const auto *reg = std::get_if<VectorRegRef>(&operand.value);
        if (!reg) {
            continue;
        }
        if (operand.role == OperandRole::Predicate) {
            panic_if(reg->firstReg != 0 || reg->regCount != 1,
                     "Mask operand must be v0");
            continue;
        }
        check_register(*reg);
    }

    if (const auto *arithmetic =
            std::get_if<ArithmeticCommand>(&command.payload)) {
        return ArithmeticTask{UnitTask{key, VectorUnitClass::Lanes, elements},
                              config, *arithmetic, range, command.fpContext};
    }

    if (const auto *slide = std::get_if<SlideCommand>(&command.payload)) {
        // El rango es el de destino; SlideUnit deriva el de fuente.
        return SlideTask{UnitTask{key, VectorUnitClass::Slide, elements},
                         config, *slide, range};
    }

    const auto &memory = std::get<MemoryCommand>(command.payload);

    return MemoryTask{UnitTask{key, VectorUnitClass::Vlsu, elements},
                      config,
                      memory,
                      range,
                      command.pc,
                      command.requestorId};
}

MaskTask
AraSequencer::makeMaskTask(const BackendTask &task) const
{
    // Aritmética (3.2-A), slides (3.2-B) y memoria unit-stride (3.2-C)
    // admiten vm=0. El grupo controlado por la máscara usa SEW en las tres;
    // en memoria es el registro de datos, destino o fuente de un store.
    MaskTask mask;
    const UnitTask *unit = nullptr;
    if (const auto *arithmetic = std::get_if<ArithmeticTask>(&task)) {
        unit = &arithmetic->task;
        mask.config = arithmetic->config;
        mask.destination = arithmetic->arithmetic.destination;
        mask.destinationRange = arithmetic->destinationRange;
        mask.consumer = VectorUnitClass::Lanes;
    } else if (const auto *slide = std::get_if<SlideTask>(&task)) {
        unit = &slide->task;
        mask.config = slide->config;
        mask.destination = slide->slide.destination;
        mask.destinationRange = slide->destinationRange;
        mask.consumer = VectorUnitClass::Slide;
    } else if (const auto *memory = std::get_if<MemoryTask>(&task)) {
        unit = &memory->task;
        mask.config = memory->config;
        mask.destination = memory->memory.dataReg;
        mask.destinationRange = memory->dataRange;
        mask.consumer = VectorUnitClass::Vlsu;
    }
    panic_if(!unit || !mask.config.masked,
             "Mask task for a command without predication support");
    mask.task = UnitTask{TaskKey{unit->key.command, MaskTaskId},
                         VectorUnitClass::Mask, unit->elements};
    mask.destinationEewBits = mask.config.sewBits;
    return mask;
}

AraSequencer::StartBlockers
AraSequencer::blockersFor(const VectorCommand &command) const
{
    StartBlockers blockers;

    blockers.capacity = active.size() >= maxActiveCommands;

    // Sin memory_compute_overlap, la memoria actúa como barrera frente a lo
    // que no es memoria (diseño, sección 7.1): una carga o un store no se
    // solapa con aritmética ni con slides. Varias instrucciones de memoria,
    // cargas (3.4-B) o stores (3.4-C), pueden estar activas a la vez: la
    // VLSU limita cuántas acepta y el backend ordena sus accesos que se
    // solapan en memoria.
    // Con memory_compute_overlap (fase 3.5-A) sólo queda la barrera de
    // seguridad de fault: lo que no es memoria espera a que toda memoria
    // anterior tenga sus direcciones comprobadas. Así no escribe el VRF
    // mientras una instrucción anterior aún puede fallar por traducción.
    // Las dependencias de registros entre memoria y lo demás siguen en el
    // scoreboard, por comando completo.
    // Un comando con vstart != 0 reanuda una instrucción interrumpida y se
    // ejecuta aislado (sección 7). Las reglas se aplican en los dos
    // sentidos: al comando que quiere iniciar y a los ya activos.
    const bool memory = isMemory(command);
    for (const auto &state : active) {
        const bool older_memory = isMemory(state.command);
        if (!memoryComputeOverlap) {
            if (memory != older_memory) {
                blockers.memoryBarrier = true;
            }
        } else if (!memory && older_memory && !state.addressesChecked) {
            blockers.faultGate = true;
        }
        if (state.command.config.vstart != 0) {
            blockers.isolation = true;
        }
    }
    if (!active.empty() && command.config.vstart != 0) {
        blockers.isolation = true;
    }

    blockers.hazards = scoreboard.hazards(VectorScoreboard::footprint(command),
                                          relaxesRaw(command),
                                          relaxesWar(command),
                                          relaxesWaw(command));

    return blockers;
}

void
AraSequencer::accountHeadWait(const std::optional<VectorCommand> &head,
                              const StartBlockers &blockers)
{
    // Cerrar el intervalo anterior con las causas que estaban vigentes.
    if (headWait) {
        closeHeadWaitPart();
        headWait.reset();
    }

    // Abrir uno nuevo si la cabeza sigue bloqueada.
    if (head && blockers.any()) {
        headWait = HeadWait{head->command, curTick(), blockers};
    }
}

void
AraSequencer::closeHeadWaitPart()
{
    // Suma a cada causa vigente el tramo [since, curTick()) y lo reinicia
    // en curTick(). La espera puede seguir abierta: accountHeadWait la
    // cierra al cambiar de causas y flushOpenIntervals al volcar.
    // Las causas no son excluyentes; sumar contadores distintos no da el
    // tiempo total de espera.
    const Tick elapsed = curTick() - headWait->since;
    const auto &current = headWait->blockers;
    if (current.capacity) {
        capacityWaitTicks += elapsed;
    }
    if (current.memoryBarrier) {
        memoryBarrierWaitTicks += elapsed;
    }
    if (current.faultGate) {
        faultGateWaitTicks += elapsed;
    }
    if (current.isolation) {
        isolationWaitTicks += elapsed;
    }
    // hazardWaitTicks cuenta el intervalo una vez aunque haya varios
    // tipos de dependencia; los tres siguientes lo repiten por tipo.
    if (current.hazards.any()) {
        hazardWaitTicks += elapsed;
    }
    if (current.hazards.raw) {
        rawWaitTicks += elapsed;
    }
    if (current.hazards.war) {
        warWaitTicks += elapsed;
    }
    if (current.hazards.waw) {
        wawWaitTicks += elapsed;
    }
    headWait->since = curTick();
}

void
AraSequencer::noteOccupancyChange()
{
    // Se llama antes de cambiar active.size() y antes de cada volcado de
    // estadísticas: suma el tramo con dos o más comandos activos hasta
    // curTick() y empieza el siguiente ahí.
    const Tick elapsed = curTick() - lastOccupancyChange;
    if (active.size() >= 2) {
        multiActiveTicks += elapsed;
    }
    bool any_memory = false;
    bool any_other = false;
    for (const auto &state : active) {
        if (isMemory(state.command)) {
            any_memory = true;
        } else {
            any_other = true;
        }
    }
    if (any_memory && any_other) {
        mixedActiveTicks += elapsed;
    }
    lastOccupancyChange = curTick();
}

void
AraSequencer::flushOpenIntervals()
{
    // Antes de un volcado: cada periodo cuenta el tramo abierto que le
    // corresponde y el resto se cuenta en el siguiente.
    if (headWait) {
        closeHeadWaitPart();
    }
    noteOccupancyChange();
}

void
AraSequencer::restartOpenIntervals()
{
    // Tras un reset: el tiempo anterior pertenece al periodo descartado.
    if (headWait) {
        headWait->since = curTick();
    }
    lastOccupancyChange = curTick();
}

void
AraSequencer::start(const VectorCommand &command)
{
    if (std::holds_alternative<ArithmeticCommand>(command.payload)) {
        ++arithmeticCommands;
    } else if (std::holds_alternative<SlideCommand>(command.payload)) {
        ++slideCommands;
    } else if (std::get<MemoryCommand>(command.payload).direction ==
               MemoryDirection::Load) {
        ++loadCommands;
    } else {
        ++storeCommands;
    }
    if (!active.empty()) {
        ++overlappedStarts;
    }

    uint64_t count = 0;
    if (command.config.vl > command.config.vstart) {
        count = command.config.vl - command.config.vstart;
    }
    stats.accept(count, uint64_t{count} * VectorSupport::elementBytes(
                                              command.config.sewBits));

    // AraSequencer no es un SimObject: se usa el logger sin name().
    if (GEM5_UNLIKELY(TRACING_ON && ::gem5::debug::VectorTimeline)) {
        ::gem5::trace::getDebugLogger()->dprintf_flag(
            ::gem5::curTick(), "vectorEngine.sequencer", "VectorTimeline",
            "start cmd=%llu\n", command.command.commandId);
    }

    // La reserva se toma antes de crear la tarea: desde este punto los
    // comandos posteriores ven sus registros como ocupados.
    const auto footprint = VectorScoreboard::footprint(command);
    const auto relaxed = scoreboard.hazards(footprint, relaxesRaw(command),
                                            relaxesWar(command),
                                            relaxesWaw(command));
    if (relaxed.chainedRaw) {
        ++chainedStarts;
    }
    if (relaxed.rangeWar) {
        ++rangeWarStarts;
    }
    if (relaxed.rangeWaw) {
        ++rangeWawStarts;
    }
    scoreboard.reserve(command.command, footprint,
                       registersRanges(command));
    queue.markStarted(command.command);

    noteOccupancyChange();
    active.emplace_back();
    auto &state = active.back();
    state.command = command;
    state.startedAt = curTick();

    // Registrar las palabras antes de enviar la tarea: un comando posterior
    // sólo puede iniciar después y verá este como anterior.
    if (registersRanges(command)) {
        rangeChaining.open(command);
        state.rangesOpen = true;
    }

    if (command.config.vstart >= command.config.vl) {
        // Rango vacío: no hay accesos ni paquetes. Se cierra en la próxima
        // evaluación con una finalización sintética, sin tarea de unidad.
        ++emptyCommands;
        state.completion.emplace();
        // Una memoria sin elementos no accede a ninguna dirección: no puede
        // fallar y se notifica a la CPU antes de su completed.
        if (isMemory(command)) {
            state.addressesChecked = true;
        }
        return;
    }

    state.task = makeTask(command);
    if (auto *memory = std::get_if<MemoryTask>(&*state.task)) {
        memory->checkAvailability = registersRanges(command);
    } else if (auto *slide = std::get_if<SlideTask>(&*state.task)) {
        slide->checkAvailability = registersRanges(command);
    }
    if (command.config.masked) {
        state.maskTask = makeMaskTask(*state.task);
        // Sólo un comando registrado espera v0 por palabra en MaskUnit.
        state.maskTask->checkAvailability = registersRanges(command);
        ++maskedCommands;
    }
}

void
AraSequencer::startCancelled(const VectorCommand &command)
{
    cancelQueued.erase(command.command);
    queue.markStarted(command.command);
    noteOccupancyChange();
    active.emplace_back();
    auto &state = active.back();
    state.command = command;
    state.cancelled = true;
    // No reservó registros: no hay nada que liberar en el scoreboard.
    state.reserved = false;
    state.completion =
        UnitCompletion{TaskKey{command.command, TaskId{0}},
                       UnitCompletionStatus::Cancelled, std::nullopt};
}

void
AraSequencer::cancelYounger(std::size_t index)
{
    // Los activos posteriores son memoria: la barrera de memoria, o la de
    // seguridad de fault (3.5-A), no deja iniciar otra cosa detrás de una
    // memoria sin direcciones comprobadas. Ninguno puede tener efectos: la
    // VLSU traduce en orden y no traduce nada posterior a un fault.
    for (std::size_t i = index + 1; i < active.size(); ++i) {
        auto &state = active[i];
        panic_if(!isMemory(state.command),
                 "Non-memory command active after a memory fault");
        if (state.completion || state.cancelled) {
            continue;
        }
        state.cancelled = true;
        if (state.task && state.taskAccepted) {
            // La VLSU ya lo tiene: lo cancela ella y responde Cancelled.
            continue;
        }
        if (state.maskTask && state.maskAccepted) {
            // MaskUnit enviará sus predicados: la VLSU debe recibir la tarea
            // para descartarlos, sin acceder a memoria ni al VRF.
            std::get<MemoryTask>(*state.task).cancelled = true;
            continue;
        }
        // Nada entregado todavía: se cierra aquí, sin tareas.
        state.task.reset();
        state.maskTask.reset();
        state.completion =
            UnitCompletion{TaskKey{state.command.command, TaskId{0}},
                           UnitCompletionStatus::Cancelled, std::nullopt};
    }
    // Los que aún esperan en la cola se cerrarán sin empezar.
    for (const auto &key : queue.pendingKeys()) {
        cancelQueued.insert(key);
    }
}

void
AraSequencer::notifyAddressChecks()
{
    // En orden de inicio. El callback no modifica active.
    for (auto &state : active) {
        if (state.addressesChecked && !state.checkNotified) {
            state.checkNotified = true;
            completionEndpoint.addressesChecked(state.command.command);
        }
    }
}

void
AraSequencer::checkPreciseFault(std::size_t index) const
{
    // RVV 1.0 (edición 20240411, «Precise vector traps»): ninguna
    // instrucción posterior puede haber modificado el estado. Con la
    // barrera de seguridad sólo un error de acceso (isError) llega aquí con
    // posteriores en esta situación; un fault de traducción nunca.
    const auto &faulted = active[index];
    const auto address = faulted.completion->fault->address.value_or(0);
    fatal_if(faulted.youngerFinished,
             "Vector memory fault at %#x after a younger vector command "
             "completed: imprecise, not supported",
             address);
    for (std::size_t i = index + 1; i < active.size(); ++i) {
        const auto &younger = active[i];
        if (younger.cancelled) {
            continue;
        }
        // Lo que no es memoria pudo escribir el VRF; una memoria con sus
        // direcciones comprobadas pudo ser retirada por la CPU.
        fatal_if(!isMemory(younger.command) || younger.addressesChecked,
                 "Vector memory fault at %#x after a younger vector command "
                 "had effects or was reported safe: imprecise, not "
                 "supported",
                 address);
    }
}

bool
AraSequencer::sendPendingTasks()
{
    // Enviar en orden de inicio. Una tarea más antigua en Retry retiene a
    // las posteriores para que cada unidad las reciba en orden.
    for (std::size_t i = 0; i < active.size(); ++i) {
        // La tarea de máscara va antes que la de las lanes del mismo
        // comando: así MaskUnit recibe las tareas en orden de inicio y
        // puede empezar a leer v0 mientras las lanes leen sus operandos.
        if (active[i].maskTask && !active[i].maskAccepted) {
            active[i].maskAccepted = true;
            const auto result = sendMask(*active[i].maskTask);
            if (result == TransferResult::Retry) {
                ++stats.retries;
                panic_if(active[i].maskCompletion.has_value(),
                         "Mask unit completed a task that it rejected");
                active[i].maskAccepted = false;
                return false;
            }
            panic_if(result != TransferResult::Accepted,
                     "Invalid mask task transfer result");
        }
        if (!active[i].task || active[i].taskAccepted) {
            continue;
        }

        // Reservar recepción antes de llamar a una unidad: puede responder
        // sincrónicamente. recvCompletion guarda la respuesta, no retira.
        // Se accede por índice porque el vector no cambia durante el envío.
        active[i].taskAccepted = true;

        TransferResult result;
        if (const auto *arithmetic =
                std::get_if<ArithmeticTask>(&*active[i].task)) {
            result = sendArithmetic(*arithmetic);
        } else if (const auto *slide =
                       std::get_if<SlideTask>(&*active[i].task)) {
            result = sendSlide(*slide);
        } else if (const auto *collective =
                       std::get_if<CollectiveTask>(&*active[i].task)) {
            result = sendCollective(*collective);
        } else {
            result = sendMemory(std::get<MemoryTask>(*active[i].task));
        }

        switch (result) {
            case TransferResult::Accepted:
                break;

            case TransferResult::Retry:
                ++stats.retries;
                panic_if(active[i].completion.has_value(),
                         "A unit completed a task that it rejected");
                active[i].taskAccepted = false;
                return false;

            default:
                panic("Invalid task transfer result");
        }
    }
    return true;
}

bool
AraSequencer::finishCompleted()
{
    bool finished = false;
    std::size_t i = 0;
    while (i < active.size()) {
        if (active[i].completed()) {
            // finish() elimina la entrada; el índice ya apunta a la siguiente.
            finish(i);
            finished = true;
        } else {
            ++i;
        }
    }
    return finished;
}

void
AraSequencer::evaluate()
{
    // 0. Notificar a la CPU las direcciones comprobadas, siempre antes de
    //    la finalización del mismo comando.
    notifyAddressChecks();

    // 1. Entregar las finalizaciones recibidas, en cualquier orden.
    const bool finished = finishCompleted();

    // 2. Iniciar la cabeza si nada lo impide. Un cierre en este ciclo deja
    //    libres sus recursos a partir del siguiente, como en la entrega
    //    serie anterior; se inicia como máximo un comando por ciclo.
    bool started = false;
    const auto head = queue.front();
    StartBlockers blockers;
    if (head && !finished) {
        if (cancelQueued.count(head->command)) {
            // Posterior a un fault: se cierra sin efectos ni bloqueos.
            startCancelled(*head);
            started = true;
        } else {
            blockers = blockersFor(*head);
            if (!blockers.any()) {
                start(*head);
                started = true;
            }
        }
    }
    // Si hubo cierres, la cabeza no se evaluó y su espera sigue abierta con
    // las causas anteriores hasta la próxima evaluación.
    if (!finished) {
        accountHeadWait(head, blockers);
    }

    // 3. Enviar las tareas pendientes, también la del comando recién
    //    iniciado. Una finalización síncrona sólo se registra aquí.
    const bool all_sent = sendPendingTasks();

    // Reevaluar si hubo progreso o un Retry. Una cabeza bloqueada sin
    // cambios no se sondea: la despertará una finalización o un dispatch.
    if (finished || started || !all_sent) {
        wakeup();
    }
}

void
AraSequencer::recvCompletion(const UnitCompletion &completion)
{
    detail::ActiveCommandState *found = nullptr;
    for (auto &state : active) {
        if (state.command.command == completion.key.command) {
            found = &state;
            break;
        }
    }
    // Finalización de MaskUnit: sólo Success, sin flags ni fault. Puede
    // llegar antes de que las lanes acepten su tarea: los predicados
    // esperan en la cola de cada lane a sus fragmentos.
    if (completion.key.taskId == MaskTaskId) {
        panic_if(!found || !found->maskTask || !found->maskAccepted ||
                     completion.key != found->maskTask->task.key ||
                     found->maskCompletion.has_value() ||
                     completion.status != UnitCompletionStatus::Success ||
                     completion.fault || completion.fpFlags,
                 "Unexpected mask unit completion");
        found->maskCompletion = completion;
        wakeup();
        return;
    }

    panic_if(!found || !found->task || !found->taskAccepted,
             "Completion without an issued task");

    const auto &task = taskOf(*found);

    panic_if(!validFpFlags(completion.fpFlags) ||
                 (!found->command.fpContext && completion.fpFlags),
             "Unexpected unit floating-point effects");

    panic_if(completion.key != task.key,
             "Completion does not match active TaskKey");

    panic_if(found->completion.has_value(), "Duplicate task completion");

    // Sólo un trabajo colectivo con destino escalar devuelve un valor
    // (fase 3.6-C), y sólo con Success.
    panic_if(completion.scalarValue &&
                 (task.unit != VectorUnitClass::Collective ||
                  completion.status != UnitCompletionStatus::Success),
             "Unexpected scalar value in a unit completion");

    switch (completion.status) {
        case UnitCompletionStatus::Success:
            panic_if(completion.fault.has_value(),
                     "Successful completion contains a fault");
            break;

        case UnitCompletionStatus::Cancelled:
            // Sólo la VLSU cancela, tras un fault de una tarea anterior. Su
            // respuesta puede llegar antes de que aquí se cierre ese fault.
            panic_if(task.unit != VectorUnitClass::Vlsu || completion.fault ||
                         completion.fpFlags,
                     "Unexpected cancelled task");
            found->cancelled = true;
            break;

        case UnitCompletionStatus::MemoryFault: {
            panic_if(task.unit != VectorUnitClass::Vlsu,
                     "Arithmetic task reported a memory fault");

            panic_if(!completion.fault, "Memory fault lacks FaultInfo");

            const auto &fault = *completion.fault;

            panic_if(fault.fault == NoFault || !fault.address.has_value() ||
                         !fault.elementIndex.has_value(),
                     "Incomplete memory fault information");

            const auto index = *fault.elementIndex;

            panic_if(index < task.elements.firstElement ||
                         index >= task.elements.end(),
                     "Fault element is outside the active task");
            break;
        }

        default:
            panic("Invalid unit completion status");
    }

    found->completion = completion;
    wakeup();
}

void
AraSequencer::recvAddressesChecked(CommandKey command)
{
    detail::ActiveCommandState *found = nullptr;
    for (auto &state : active) {
        if (state.command.command == command) {
            found = &state;
            break;
        }
    }
    // La VLSU informa una vez, antes de su finalización, y nunca de una
    // tarea con fault o cancelada.
    panic_if(!found || !isMemory(found->command) || !found->taskAccepted ||
                 found->addressesChecked || found->completion ||
                 found->cancelled,
             "Unexpected memory address check");
    found->addressesChecked = true;
    ++addressChecks;
    addressCheckTicks += curTick() - found->startedAt;
    wakeup();
}

void
AraSequencer::finish(std::size_t index)
{
    panic_if(index >= active.size() || !active[index].completed(),
             "Cannot finish a command without completion");

    const auto &state = active[index];
    if (state.task) {
        panic_if(!state.taskAccepted, "Cannot finish before task completion");
    } else {
        panic_if(!state.cancelled &&
                     state.command.config.vstart < state.command.config.vl,
                 "Nonempty command has no task");
    }

    VectorCompletion completion;
    completion.command = state.command.command;
    completion.status = CompletionStatus::Success;
    completion.finalVstart = 0;
    completion.fpFlags = state.completion->fpFlags;

    // Fase 3.5-A: una memoria con éxito ya notificó sus direcciones.
    panic_if(isMemory(state.command) &&
                 state.completion->status == UnitCompletionStatus::Success &&
                 !state.checkNotified,
             "Memory command completed before its address check");

    bool fault = false;
    if (state.completion->status == UnitCompletionStatus::MemoryFault) {
        // Antes de notificar: un fault que ya no puede ser preciso termina
        // la simulación en lugar de llegar a la CPU.
        checkPreciseFault(index);
        completion.status = CompletionStatus::MemoryFault;
        completion.fault = state.completion->fault;
        completion.finalVstart = *completion.fault->elementIndex;
        fault = true;
    } else if (state.completion->status == UnitCompletionStatus::Cancelled) {
        panic_if(!state.cancelled, "Cancelled task of a live command");
        completion.status = CompletionStatus::Cancelled;
        ++cancelledCommands;
    } else if (state.completion->scalarValue) {
        // Ruta del retorno escalar (3.2-D): el comando declara su registro
        // destino como ScalarDestination; la unidad entrega el valor ya
        // adaptado. CpuVectorInterface lo rechaza hasta que Minor publique
        // el registro al retirar (tarea N4).
        std::optional<ScalarDestination> destination;
        for (const auto &operand : describeOperands(state.command)) {
            if (const auto *scalar =
                    std::get_if<ScalarDestination>(&operand.value)) {
                destination = *scalar;
            }
        }
        panic_if(!destination, "Scalar result for a command without rd");
        completion.scalarResult =
            ScalarResult{destination->index, destination->registerClass,
                         *state.completion->scalarValue};
    }

    // La unidad ya confirmó todos sus writebacks: los registros quedan
    // libres para los comandos posteriores, y sus palabras ya no tienen
    // lecturas ni escrituras pendientes. Un cancelado en cola no reservó.
    if (state.reserved) {
        scoreboard.release(completion.command);
    }
    if (state.rangesOpen) {
        // Una memoria con fault o cancelada no publicará el resto de sus
        // palabras; sólo podrían esperarlas comandos posteriores, que se
        // cancelan sin tocar el VRF (fase 3.5-B).
        rangeChaining.close(completion.command,
                            completion.status != CompletionStatus::Success);
    }

    // Notificar antes de liberar el crédito: durante la llamada la CPU debe
    // seguir viendo este comando como pendiente. Después se permite avanzar.
    // El callback no modifica active, de modo que index sigue siendo válido.
    completionEndpoint.completed(completion);
    stats.complete(completion.status != CompletionStatus::Success);
    queue.release(completion.command);

    noteOccupancyChange();
    // Un comando que termina con efectos impide que un fault posterior de
    // los anteriores aún activos sea preciso (fase 3.5-C).
    if (completion.status != CompletionStatus::Cancelled) {
        for (std::size_t i = 0; i < index; ++i) {
            active[i].youngerFinished = true;
        }
    }
    // Tras un fault, nada posterior puede tener efectos (fase 3.4-B). Se
    // marca antes de eliminar la entrada: los índices siguen siendo válidos.
    if (fault) {
        cancelYounger(index);
    }
    active.erase(active.begin() + index);
}

} // namespace gem5::vector_engine
