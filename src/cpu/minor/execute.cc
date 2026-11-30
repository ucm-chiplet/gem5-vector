/*
 * Copyright (c) 2013-2014,2018-2020 ARM Limited
 * All rights reserved
 *
 * The license below extends only to copyright in the software and shall
 * not be construed as granting a license to any other intellectual
 * property including but not limited to intellectual property relating
 * to a hardware implementation of the functionality of the software
 * licensed hereunder.  You may use the software subject to the license
 * terms below provided that you ensure that this notice is replicated
 * unmodified and in its entirety in all distributions of the software,
 * modified or unmodified, in source code or in binary form.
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

#include "cpu/minor/execute.hh"

#include <functional>
#include <type_traits>
#include <variant>

#include "config/use_riscv_isa.hh"

#if USE_RISCV_ISA
#include "arch/riscv/faults.hh"
#include "arch/riscv/insts/standard.hh"
#include "arch/riscv/insts/static_inst.hh"
#include "arch/riscv/isa.hh"
#include "arch/riscv/regs/misc.hh"
#include "arch/riscv/utility.hh"
#endif

#include "cpu/minor/cpu.hh"
#include "cpu/minor/exec_context.hh"
#include "cpu/minor/fetch1.hh"
#include "cpu/minor/lsq.hh"
#include "cpu/op_class.hh"
#include "cpu/vector_engine/common/element_codec.hh"
#include "cpu/vector_engine/common/operation_traits.hh"
#include "cpu/vector_engine/interface/vector_command.hh"
#include "debug/Activity.hh"
#include "debug/Branch.hh"
#include "debug/Drain.hh"
#include "debug/ExecFaulting.hh"
#include "debug/MinorExecute.hh"
#include "debug/MinorInterrupt.hh"
#include "debug/MinorMem.hh"
#include "debug/MinorTrace.hh"
#include "debug/PCEvent.hh"

namespace gem5
{

namespace minor
{

/**
 * Clase de un offload según su payload decodificado. La aritmética se
 * separa en entera y FP con los rasgos de la operación, porque sólo la FP
 * puede devolver fflags después de retirarse.
 */
static MinorVectorClass
classifyVectorOffload(const DecodedVectorOp &decoded)
{
    panic_if(!decoded.payload, "VPU offload without a decoded payload");
    const auto &payload = *decoded.payload;
    if (const auto *arith = std::get_if<DecodedArithmeticOp>(&payload)) {
        const auto *traits = vector_engine::operationTraits(arith->operation);
        if (traits && traits->requiresFpContext) {
            return MinorVectorClass::FpArithmetic;
        }
        return MinorVectorClass::Arithmetic;
    }
    if (const auto *memory = std::get_if<DecodedMemoryOp>(&payload)) {
        if (memory->direction == vector_engine::MemoryDirection::Store) {
            return MinorVectorClass::Store;
        }
        return MinorVectorClass::Load;
    }
    return MinorVectorClass::Slide;
}

#if USE_RISCV_ISA
// Decodificador para el campo vlmul
inline vector_engine::VectorLmul
decodeVlmul(int64_t vlmul_bits)
{
    switch (vlmul_bits) {
        case 0:
            return vector_engine::VectorLmul::M1;
        case 1:
            return vector_engine::VectorLmul::M2;
        case 2:
            return vector_engine::VectorLmul::M4;
        case 3:
            return vector_engine::VectorLmul::M8;
        case -3:
            return vector_engine::VectorLmul::Mf8;
        case -2:
            return vector_engine::VectorLmul::Mf4;
        case -1:
            return vector_engine::VectorLmul::Mf2;
        default:
            return vector_engine::VectorLmul::Invalid; // Maneja el caso
                                                       // Reservado
    }
}

/**
 * Lee el valor de un operando escalar entero de la instrucción, en el
 * momento de construir el comando VPU.
 *
 * El ISA de RISC-V de gem5 (src/arch/riscv/isa/operands.isa) representa un
 * operando fuente x0 con un RegId() inválido, no con el registro entero 0,
 * y ThreadContext::getReg() no admite ese identificador. La ISA base fija x0
 * a cero ("register x0 is hardwired with all bits equal to 0") y RVV 1.0
 * (edición 20240411) toma de x[rs1] el escalar de las formas .vx, de
 * vslide1up/vslide1down y la base de la memoria unit-stride; por tanto un
 * operando inválido vale 0. Cualquier otro registro se lee normalmente.
 */
RegVal
readScalarSource(ThreadContext *thread, const StaticInstPtr &static_inst,
                 int source_index)
{
    const RegId &reg = static_inst->srcRegIdx(source_index);
    if (reg.classValue() == InvalidRegClass) {
        return 0;
    }
    return thread->getReg(reg);
}

vector_engine::VectorConfig
Execute::captureVectorConfig(ThreadContext *thread) const
{
    // RISC-V keeps vl and vtype in PCState. The backing misc-register
    // slots read by readMiscRegNoEffect do not follow vsetvli updates.
    const auto &pc = thread->pcState().as<RiscvISA::PCState>();
    const RegVal vtype = pc.vtype();
    vector_engine::VectorConfig config;
    config.vl = pc.vl();
    config.vstart = thread->readMiscRegNoEffect(RiscvISA::MISCREG_VSTART);

    config.sewBits = RiscvISA::vtype_SEW(
        vtype); // vtype_SEW devuelve SEW en bits para VectorConfig.

    config.lmul = decodeVlmul(RiscvISA::vtype_vlmul(vtype));

    config.tailAgnostic = (vtype >> 6) & 1;
    config.maskAgnostic = (vtype >> 7) & 1;
    // Leer vill desde la representación de gem5, también para una CPU RV32.
    config.illegalVtype = pc.vtype().vill;
    return config;
}

vector_engine::VectorCommand
Execute::buildVectorCommand(MinorVectorState &state,
                            ThreadContext *thread) const
{
    vector_engine::VectorCommand command;
    command.command = *state.commandKey;
    command.pc = state.inst->pc->instAddr();
    command.config = captureVectorConfig(thread);
    command.config.masked = state.decoded.masked;
    command.requestorId = cpu.dataRequestorId();

    panic_if(!state.decoded.payload,
             "VPU offload instruction has no decoded payload");

    const uint64_t vtype = thread->pcState().as<RiscvISA::PCState>().vtype();
    // vtype_regs_per_group devuelve la cantidad de registros arquitectónicos
    // contenedores asignados al grupo (1 para fraccionales mf8..mf2, o 1/2/4/8
    // para grupos enteros m1..m8).
    const uint8_t group =
        static_cast<uint8_t>(RiscvISA::vtype_regs_per_group(vtype));

    // Empaqueta el indice del primer registro y el tamaño del grupo en un
    // VectorRegRef.
    const auto make_ref = [group](RegIndex first_reg) {
        return vector_engine::VectorRegRef{static_cast<uint8_t>(first_reg),
                                           group};
    };

    // Obtenemos una referencia limpia al variant (el panic_if previo ya
    // garantizó que existe)
    auto &payload_variant = *state.decoded.payload;

    /**  Usamos punteros explícitos con std::get_if para ver si se
     * trata de una instrucción de memoria o aritmética, y construimos
     * el comando correspondiente.
     */
    if (auto *arith_op = std::get_if<DecodedArithmeticOp>(&payload_variant)) {

        vector_engine::ArithmeticCommand arithmetic;
        arithmetic.operation = arith_op->operation;
        arithmetic.signedness = arith_op->signedness;
        // Por el momento solo puede ser destination vectorial.
        arithmetic.destination = make_ref(arith_op->destination);
        // Siempre vectorSource va a ser vectorial
        arithmetic.vectorSource = make_ref(arith_op->vectorSource);

        //  Por el momento solo puede ser vector o escalar el segundo operando.

        // As secondOperand: ArithmeticOperand = std::variant<VectorRegRef,
        // RegVal, int64_t>;
        bool float_scalar = false;
        if (auto *reg_idx = std::get_if<RegIndex>(&arith_op->secondOperand)) {
            arithmetic.secondOperand = make_ref(*reg_idx);
        } else if (auto *scalar = std::get_if<ScalarOperandRef>(
                       &arith_op->secondOperand)) {
            // Valor del registro escalar: x[rs1], con x0 leído como 0, o
            // los FLEN bits de f[rs1] en las formas .vf.
            arithmetic.secondOperand = readScalarSource(
                thread, state.inst->staticInst, scalar->sourceOperandIndex);
            float_scalar = scalar->floatRegister;
        }

        // Adaptar el escalar una sola vez. Si el envío debe esperar, el
        // comando conserva este valor y no vuelve a leer el registro CPU.
        // Un escalar FP sigue el NaN-boxing de RVV 1.0 (edición 20240411,
        // Vector Floating-Point Instructions): gem5 guarda los registros f
        // con FLEN = 64 bits. Con SEW > FLEN la codificación es reservada;
        // el valor se deja sin adaptar y la admisión rechaza ese ancho.
        constexpr unsigned flen = 64;
        auto *value = std::get_if<RegVal>(&arithmetic.secondOperand);
        if (value && float_scalar) {
            const auto sew = command.config.sewBits;
            if (vector_engine::ElementCodec::validWidth(sew) && sew >= 16 &&
                sew <= flen) {
                *value = vector_engine::ElementCodec::unboxFloatScalar(
                    *value, flen, sew);
            }
        } else if (value && vector_engine::ElementCodec::validWidth(
                                command.config.sewBits)) {
            auto *isa = dynamic_cast<RiscvISA::ISA *>(thread->getIsaPtr());
            panic_if(!isa, "RVV scalar normalization requires RISC-V ISA");
            unsigned xlen = 64;
            if (isa->rvType() == RiscvISA::RV32) {
                xlen = 32;
            }
            *value = vector_engine::ElementCodec::normalizeScalar(
                *value, xlen, command.config.sewBits);
        }
        const auto *traits =
            vector_engine::operationTraits(arithmetic.operation);
        if (traits && traits->requiresFpContext) {
            const auto frm =
                thread->readMiscRegNoEffect(RiscvISA::MISCREG_FRM);
            // Conservar también un modo inválido para que la validación
            // rechace el comando; no sustituirlo por un redondeo por defecto.
            auto rounding = vector_engine::FpRoundingMode::Invalid;
            if (frm <= 4) {
                rounding = static_cast<vector_engine::FpRoundingMode>(frm);
            }
            command.fpContext = vector_engine::FpExecutionContext{rounding};
        }
        command.payload = arithmetic;

    } else if (auto *mem_op = std::get_if<DecodedMemoryOp>(&payload_variant)) {

        vector_engine::MemoryCommand memory;
        memory.direction = mem_op->direction;
        memory.dataReg = make_ref(mem_op->dataReg);
        memory.base = readScalarSource(thread, state.inst->staticInst,
                                       mem_op->base.sourceOperandIndex);
        // -TODO Por el momento solo aceptamos vle y vse que son por definición
        // unit-stride
        memory.addressing = vector_engine::UnitStrideAddress{};
        memory.elementWidthBits = mem_op->elementWidthBits;
        memory.fieldCount = 1;

        command.payload = memory;
    } else if (auto *slide_op =
                   std::get_if<DecodedSlideOp>(&payload_variant)) {
        vector_engine::SlideCommand slide;
        slide.operation = slide_op->operation;
        slide.destination = make_ref(slide_op->destination);
        slide.vectorSource = make_ref(slide_op->vectorSource);
        // Escalar rs1 que se inserta en el extremo; x0 se lee como 0.
        slide.scalar = readScalarSource(thread, state.inst->staticInst,
                                        slide_op->scalar.sourceOperandIndex);

        // Adaptar el escalar una sola vez según RVV 1.0 (edición 20240411,
        // sección 16.3) y ElementCodec::normalizeScalar. Si el envío debe
        // esperar, el comando conserva este valor inmutablemente.
        if (vector_engine::ElementCodec::validWidth(command.config.sewBits)) {
            auto *isa = dynamic_cast<RiscvISA::ISA *>(thread->getIsaPtr());
            panic_if(!isa, "RVV scalar normalization requires RISC-V ISA");
            unsigned xlen = 64;
            if (isa->rvType() == RiscvISA::RV32) {
                xlen = 32;
            }
            slide.scalar = vector_engine::ElementCodec::normalizeScalar(
                slide.scalar, xlen, command.config.sewBits);
        }

        command.payload = slide;
    }

    return command;
}

void
Execute::advanceVectorDispatch(ThreadID thread_id)
{
    ExecuteThreadInfo &ex_info = executeInfo[thread_id];
    if (ex_info.drainState != NotDraining) {
        return;
    }

    auto &states = ex_info.vpuOffloadStates;
    if (states.empty()) {
        return;
    }

    ThreadContext *tc = cpu.getContext(thread_id);
    auto &vector_interface = cpu.getCpuVectorInterface();
    const ContextID context_id = tc->contextId();

    unsigned int num_dispatched_this_cycle = 0;
    const size_t limit =
        std::min(states.size(), static_cast<size_t>(maxActiveVectorOffloads));

    for (size_t i = 0;
         i < limit && num_dispatched_this_cycle < vectorDispatchWidth; ++i) {
        auto &vec_state = states[i];

        /** M3 (fase 3.4): una finalización con fault de cualquier comando
         *  de la ventana detiene el despacho hasta tomar el trap. Lo que se
         *  enviara después no sabría que debe cancelarse; la VPU ya cancela
         *  (Cancelled) los posteriores que tiene. Tras el trap cambia el
         *  flujo y la comprobación de flujo de abajo bloquea el resto. */
        if (vec_state.phase == MinorVectorPhase::Completed &&
            vec_state.completion &&
            vec_state.completion->status !=
                vector_engine::CompletionStatus::Success) {
            break;
        }

        /** Si ya está despachada, aceptada o completada, o fue rechazada,
         *  no hay que despacharla otra vez. */
        if (vec_state.phase == MinorVectorPhase::Dispatched ||
            vec_state.phase == MinorVectorPhase::Accepted ||
            vec_state.phase == MinorVectorPhase::Completed ||
            vec_state.rejected) {
            continue;
        }

        /** Una instrucción de un flujo ya descartado (detrás de un trap)
         *  nunca se envía: sólo sigue viva mientras llega a commit para
         *  descartarse. Las anteriores ya despachadas se protegen del
         *  descarte y se retiran sin efectos al llegar Cancelled. */
        if (vec_state.inst->id.streamSeqNum != ex_info.streamSeqNum) {
            break;
        }

        /** Comprobar permisos arquitectónicos en mstatus (VS y FS) antes
         *  de iniciar la reserva de admisión hacia la VPU.
         *  No contabilizamos como rejected command. */
        if (vec_state.phase == MinorVectorPhase::ReadyToGrant) {
            const auto misa = static_cast<RiscvISA::MISA>(
                tc->readMiscRegNoEffect(RiscvISA::MISCREG_ISA));
            const auto status = static_cast<RiscvISA::STATUS>(
                tc->readMiscRegNoEffect(RiscvISA::MISCREG_STATUS));

            bool illegal = false;
            const char *illegal_msg = nullptr;

            if (!misa.rvv || status.vs == RiscvISA::FPUStatus::OFF) {
                illegal = true;
                illegal_msg = "RVV is disabled or VPU is off";
            } else if (vec_state.decoded.payload) {
                if (const auto *arith = std::get_if<DecodedArithmeticOp>(
                        &*vec_state.decoded.payload)) {
                    const auto *traits =
                        vector_engine::operationTraits(arith->operation);
                    if (traits && traits->requiresFpContext &&
                        status.fs == RiscvISA::FPUStatus::OFF) {
                        illegal = true;
                        illegal_msg = "FPU is off";
                    }
                }
            }

            if (illegal) {
                vec_state.rejected = true;
                vec_state.cpuFaultMessage = illegal_msg;
                vec_state.phase = MinorVectorPhase::Completed;
                break;
            }
        }

        /** Comprobar barreras de concurrencia: */
        if (i > 0) {
            /** Instrucción joven (i > 0): */
            const auto &prev_state = states[i - 1];

            /** Consecutividad estricta en el flujo del programa:
             *  Si el número de secuencia no es estrictamente consecutivo,
             *  existe una instrucción intermedia en inFlightInsts (escalar,
             *  salto, memoria, etc.) que debe ejecutarse y retirarse antes
             *  de que esta instrucción vectorial pueda ser despachada a
             *  la VPU. */
            if (vec_state.inst->id.execSeqNum !=
                prev_state.inst->id.execSeqNum + 1) {
                cpu.stats.vectorBlockedOrder++;
                break;
            }

            /** Clases admitidas en la pareja: sin ventana mixta, sólo
             *  aritmética tras aritmética, como en el hito 2. */
            if (!canDispatchBehind(prev_state, vec_state)) {
                cpu.stats.vectorBlockedStructural++;
                break;
            }

            /** Si la anterior fue rechazada, no se despachan posteriores. */
            if (prev_state.rejected) {
                break;
            }

            /** Instrucciones con vstart != 0 se ejecutan aisladas. */
            if (tc->readMiscRegNoEffect(RiscvISA::MISCREG_VSTART) != 0) {
                cpu.stats.vectorBlockedVstart++;
                break;
            }
        }

        /** M2 (fase 3.4), regla de CVA6: cada despacho de memoria
         *  vectorial, en cabeza o joven, espera a que se vacíe el store
         *  buffer escalar con los stores escalares anteriores. */
        if (isVectorMemoryClass(vec_state.vectorClass) &&
            !lsq.storeBuffer.isDrained()) {
            cpu.stats.vectorBlockedStoreBuffer++;
            break;
        }

        /** Consideramos que se puede pasar de ReadyToGrant a WaitGrant y
         *  de WaitGrant a Dispatched en el mismo ciclo. */
        if (vec_state.phase == MinorVectorPhase::ReadyToGrant) {
            vec_state.commandKey =
                vector_interface.allocateCommandKey(context_id);
            vec_state.command = buildVectorCommand(vec_state, tc);
            vec_state.phase = MinorVectorPhase::WaitGrant;
        }

        if (vec_state.phase == MinorVectorPhase::WaitGrant) {
            panic_if(!vec_state.commandKey || !vec_state.command,
                     "VPU offload is missing its command identity");
            if (!vec_state.grantToken) {
                const auto result =
                    vector_interface.requestGrant(*vec_state.command);
                if (result.status == vector_engine::GrantStatus::Granted) {
                    panic_if(!result.token,
                             "Granted VPU command has no grant token");
                    vec_state.grantToken = result.token;
                } else if (result.status ==
                           vector_engine::GrantStatus::Rejected) {
                    vec_state.rejected = true;
                    vec_state.rejectionReason = result.rejectionReason;
                    vec_state.phase = MinorVectorPhase::Completed;
                    cpu.stats.vectorRejectedCommands++;
                    /** Detener despacho de instrucciones posteriores. */
                    break;
                } else {
                    /** Stall: esperar admisión en ciclos posteriores. */
                    break;
                }
            }

            const auto token = *vec_state.grantToken;
            const auto command = *vec_state.command;
            vec_state.grantToken.reset();
            vec_state.phase = MinorVectorPhase::Dispatched;
            num_dispatched_this_cycle++;
            cpu.stats.vectorOffloadCommands++;

            if (vec_state.decoded.payload) {
                if (const auto *arith = std::get_if<DecodedArithmeticOp>(
                        &*vec_state.decoded.payload)) {
                    const auto *traits =
                        vector_engine::operationTraits(arith->operation);
                    if (traits && traits->requiresFpContext) {
                        cpu.stats.vectorFpuCommands++;
                    } else {
                        cpu.stats.vectorAluCommands++;
                    }
                } else if (std::holds_alternative<DecodedMemoryOp>(
                               *vec_state.decoded.payload)) {
                    cpu.stats.vectorMemCommands++;
                } else if (std::holds_alternative<DecodedSlideOp>(
                               *vec_state.decoded.payload)) {
                    cpu.stats.vectorSlideCommands++;
                }
            }

            vector_interface.dispatch(token, command);
        }
    }

    /** Si hay más instrucciones en espera que exceden la ventana de
     *  capacidad de despacho concurrente, se registra el bloqueo. */
    if (states.size() > maxActiveVectorOffloads) {
        cpu.stats.vectorBlockedCapacity++;
    }
}

#else
vector_engine::VectorConfig
Execute::captureVectorConfig(ThreadContext *thread) const
{
    panic("VPU offload requires RISC-V support");
}

vector_engine::VectorCommand
Execute::buildVectorCommand(MinorVectorState &state,
                            ThreadContext *thread) const
{
    panic("VPU offload requires RISC-V support");
}

void
Execute::advanceVectorDispatch(ThreadID thread_id)
{
    panic("VPU offload requires RISC-V support");
}
#endif

Execute::Execute(const std::string &name_, MinorCPU &cpu_,
                 const BaseMinorCPUParams &params,
                 Latch<ForwardInstData>::Output inp_,
                 Latch<BranchData>::Input out_)
    : Named(name_),
      inp(inp_),
      out(out_),
      cpu(cpu_),
      issueLimit(params.executeIssueLimit),
      memoryIssueLimit(params.executeMemoryIssueLimit),
      commitLimit(params.executeCommitLimit),
      memoryCommitLimit(params.executeMemoryCommitLimit),
      processMoreThanOneInput(params.executeCycleInput),
      fuDescriptions(*params.executeFuncUnits),
      numFuncUnits(fuDescriptions.funcUnits.size()),
      maxActiveVectorOffloads(params.maxActiveVectorOffloads),
      vectorDispatchWidth(params.vectorDispatchWidth),
      vectorMixedWindow(params.vectorMixedWindow),
      maxRetiredVectorOffloads(params.maxRetiredVectorOffloads),
      setTraceTimeOnCommit(params.executeSetTraceTimeOnCommit),
      setTraceTimeOnIssue(params.executeSetTraceTimeOnIssue),
      allowEarlyMemIssue(params.executeAllowEarlyMemoryIssue),
      noCostFUIndex(fuDescriptions.funcUnits.size() + 1),
      lsq(name_ + ".lsq", name_ + ".dcache_port", cpu_, *this,
          params.executeMaxAccessesInMemory, params.executeMemoryWidth,
          params.executeLSQRequestsQueueSize,
          params.executeLSQTransfersQueueSize,
          params.executeLSQStoreBufferSize,
          params.executeLSQMaxStoreBufferStoresPerCycle),
      executeInfo(params.numThreads,
                  ExecuteThreadInfo(params.executeCommitLimit)),
      interruptPriority(0),
      issuePriority(0),
      commitPriority(0),
      issueStats(&cpu_)
{
    if (commitLimit < 1) {
        fatal("%s: executeCommitLimit must be >= 1 (%d)\n", name_,
            commitLimit);
    }

    if (issueLimit < 1) {
        fatal("%s: executeCommitLimit must be >= 1 (%d)\n", name_,
            issueLimit);
    }

    if (memoryIssueLimit < 1) {
        fatal("%s: executeMemoryIssueLimit must be >= 1 (%d)\n", name_,
            memoryIssueLimit);
    }

    if (memoryCommitLimit > commitLimit) {
        fatal("%s: executeMemoryCommitLimit (%d) must be <="
            " executeCommitLimit (%d)\n",
            name_, memoryCommitLimit, commitLimit);
    }

    if (params.executeInputBufferSize < 1) {
        fatal("%s: executeInputBufferSize must be >= 1 (%d)\n", name_,
        params.executeInputBufferSize);
    }

    if (params.executeInputBufferSize < 1) {
        fatal("%s: executeInputBufferSize must be >= 1 (%d)\n", name_,
        params.executeInputBufferSize);
    }

    /* This should be large enough to count all the in-FU instructions
     *  which need to be accounted for in the inFlightInsts
     *  queue */
    unsigned int total_slots = 0;

    /* Make FUPipelines for each MinorFU */
    for (unsigned int i = 0; i < numFuncUnits; i++) {
        std::ostringstream fu_name;
        MinorFU *fu_description = fuDescriptions.funcUnits[i];

        /* Note the total number of instruction slots (for sizing
         *  the inFlightInst queue) and the maximum latency of any FU
         *  (for sizing the activity recorder) */
        total_slots += fu_description->opLat;

        fu_name << name_ << ".fu." << i;

        FUPipeline *fu = new FUPipeline(fu_name.str(), *fu_description, cpu);

        funcUnits.push_back(fu);
    }

    /** Check that there is a functional unit for all operation classes */
    for (int op_class = No_OpClass + 1; op_class < Num_OpClasses; op_class++) {
        bool found_fu = false;
        unsigned int fu_index = 0;

        while (fu_index < numFuncUnits && !found_fu)
        {
            if (funcUnits[fu_index]->provides(
                static_cast<OpClass>(op_class)))
            {
                found_fu = true;
            }
            fu_index++;
        }

        if (!found_fu) {
            warn("No functional unit for OpClass %s\n",
                enums::OpClassStrings[op_class]);
        }
    }

    /* Per-thread structures */
    for (ThreadID tid = 0; tid < params.numThreads; tid++) {
        std::string tid_str = std::to_string(tid);

        /* Input Buffers */
        inputBuffer.push_back(
            InputBuffer<ForwardInstData>(
                name_ + ".inputBuffer" + tid_str, "insts",
                params.executeInputBufferSize));

        const auto &regClasses = cpu.threads[tid]->getIsaPtr()->regClasses();

        /* Scoreboards */
        scoreboard.emplace_back(name_ + ".scoreboard" + tid_str, regClasses);

        /* In-flight instruction records */
        executeInfo[tid].inFlightInsts =  new Queue<QueuedInst,
            ReportTraitsAdaptor<QueuedInst> >(
            name_ + ".inFlightInsts" + tid_str, "insts", total_slots);

        executeInfo[tid].inFUMemInsts = new Queue<QueuedInst,
            ReportTraitsAdaptor<QueuedInst> >(
            name_ + ".inFUMemInsts" + tid_str, "insts", total_slots);
    }
}

const ForwardInstData *
Execute::getInput(ThreadID tid)
{
    /* Get a line from the inputBuffer to work with */
    if (!inputBuffer[tid].empty()) {
        const ForwardInstData &head = inputBuffer[tid].front();

        return (head.isBubble() ? NULL : &(inputBuffer[tid].front()));
    } else {
        return NULL;
    }
}

void
Execute::popInput(ThreadID tid)
{
    if (!inputBuffer[tid].empty())
        inputBuffer[tid].pop();

    executeInfo[tid].inputIndex = 0;
}

void
Execute::tryToBranch(MinorDynInstPtr inst, Fault fault, BranchData &branch)
{
    ThreadContext *thread = cpu.getContext(inst->id.threadId);
    const std::unique_ptr<PCStateBase> pc_before(inst->pc->clone());
    std::unique_ptr<PCStateBase> target(thread->pcState().clone());

    /* Force a branch for SerializeAfter/SquashAfter instructions
     * at the end of micro-op sequence when we're not suspended */
    bool force_branch = thread->status() != ThreadContext::Suspended &&
        !inst->isFault() &&
        inst->isLastOpInInst() &&
        (inst->staticInst->isSerializeAfter() ||
         inst->staticInst->isSquashAfter());

    DPRINTF(Branch, "tryToBranch before: %s after: %s%s\n",
        *pc_before, *target, (force_branch ? " (forcing)" : ""));

    /* Will we change the PC to something other than the next instruction? */
    bool must_branch = *pc_before != *target ||
        fault != NoFault ||
        force_branch;

    /* The reason for the branch data we're about to generate, set below */
    BranchData::Reason reason = BranchData::NoBranch;

    if (fault == NoFault) {
        inst->staticInst->advancePC(*target);
        thread->pcState(*target);

        DPRINTF(Branch, "Advancing current PC from: %s to: %s\n",
            *pc_before, *target);
    }

    if (inst->predictedTaken && !force_branch) {
        /* Predicted to branch */
        if (!must_branch) {
            /* No branch was taken, change stream to get us back to the
             *  intended PC value */
            DPRINTF(Branch, "Predicted a branch from 0x%x to 0x%x but"
                " none happened inst: %s\n",
                inst->pc->instAddr(), inst->predictedTarget->instAddr(),
                *inst);

            reason = BranchData::BadlyPredictedBranch;
        } else if (*inst->predictedTarget == *target) {
            /* Branch prediction got the right target, kill the branch and
             *  carry on.
             *  Note that this information to the branch predictor might get
             *  overwritten by a "real" branch during this cycle */
            DPRINTF(Branch, "Predicted a branch from 0x%x to 0x%x correctly"
                " inst: %s\n",
                inst->pc->instAddr(), inst->predictedTarget->instAddr(),
                *inst);

            reason = BranchData::CorrectlyPredictedBranch;
        } else {
            /* Branch prediction got the wrong target */
            DPRINTF(Branch, "Predicted a branch from 0x%x to 0x%x"
                    " but got the wrong target (actual: 0x%x) inst: %s\n",
                    inst->pc->instAddr(), inst->predictedTarget->instAddr(),
                    target->instAddr(), *inst);

            reason = BranchData::BadlyPredictedBranchTarget;
        }
    } else if (must_branch) {
        /* Unpredicted branch */
        DPRINTF(Branch, "Unpredicted branch from 0x%x to 0x%x inst: %s\n",
            inst->pc->instAddr(), target->instAddr(), *inst);

        reason = BranchData::UnpredictedBranch;
    } else {
        /* No branch at all */
        reason = BranchData::NoBranch;
    }

    updateBranchData(inst->id.threadId, reason, inst, *target, branch);
}

void
Execute::updateBranchData(
    ThreadID tid,
    BranchData::Reason reason,
    MinorDynInstPtr inst, const PCStateBase &target,
    BranchData &branch)
{
    if (reason != BranchData::NoBranch) {
        /* Bump up the stream sequence number on a real branch*/
        if (BranchData::isStreamChange(reason))
            executeInfo[tid].streamSeqNum++;

        /* Branches (even mis-predictions) don't change the predictionSeqNum,
         *  just the streamSeqNum */
        branch = BranchData(reason, tid,
            executeInfo[tid].streamSeqNum,
            /* Maintaining predictionSeqNum if there's no inst is just a
             * courtesy and looks better on minorview */
            (inst->isBubble() ? executeInfo[tid].lastPredictionSeqNum
                : inst->id.predictionSeqNum),
            target, inst);

        DPRINTF(Branch, "Branch data signalled: %s\n", branch);
    }
}

void
Execute::handleMemResponse(MinorDynInstPtr inst,
    LSQ::LSQRequestPtr response, BranchData &branch, Fault &fault)
{
    ThreadID thread_id = inst->id.threadId;
    ThreadContext *thread = cpu.getContext(thread_id);

    ExecContext context(cpu, *cpu.threads[thread_id], *this, inst);

    PacketPtr packet = response->packet;

    bool is_load = inst->staticInst->isLoad();
    bool is_store = inst->staticInst->isStore();
    bool is_atomic = inst->staticInst->isAtomic();
    bool is_prefetch = inst->staticInst->isDataPrefetch();

    /* If true, the trace's predicate value will be taken from the exec
     *  context predicate, otherwise, it will be set to false */
    bool use_context_predicate = true;

    if (inst->translationFault != NoFault) {
        /* Invoke memory faults. */
        DPRINTF(MinorMem, "Completing fault from DTLB access: %s\n",
            inst->translationFault->name());

        if (inst->staticInst->isPrefetch()) {
            DPRINTF(MinorMem, "Not taking fault on prefetch: %s\n",
                inst->translationFault->name());

            /* Don't assign to fault */
        } else {
            /* Take the fault raised during the TLB/memory access */
            fault = inst->translationFault;

            fault->invoke(thread, inst->staticInst);
        }
    } else if (!packet) {
        DPRINTF(MinorMem, "Completing failed request inst: %s\n",
            *inst);
        use_context_predicate = false;
        if (!context.readMemAccPredicate())
            inst->staticInst->completeAcc(nullptr, &context, inst->traceData);
    } else if (packet->isError()) {
        DPRINTF(MinorMem, "Trying to commit error response: %s\n",
            *inst);

        fatal("Received error response packet for inst: %s\n", *inst);
    } else if (is_store || is_load || is_prefetch || is_atomic) {
        assert(packet);

        DPRINTF(MinorMem, "Memory response inst: %s addr: 0x%x size: %d\n",
            *inst, packet->getAddr(), packet->getSize());

        if (is_load && packet->getSize() > 0) {
            DPRINTF(MinorMem, "Memory data[0]: 0x%x\n",
                static_cast<unsigned int>(packet->getConstPtr<uint8_t>()[0]));
        }

        /* Complete the memory access instruction */
        fault = inst->staticInst->completeAcc(packet, &context,
            inst->traceData);

        if (fault != NoFault) {
            /* Invoke fault created by instruction completion */
            DPRINTF(MinorMem, "Fault in memory completeAcc: %s\n",
                fault->name());
            fault->invoke(thread, inst->staticInst);
        } else {
            /* Stores need to be pushed into the store buffer to finish
             *  them off */
            if (response->needsToBeSentToStoreBuffer())
                lsq.sendStoreToStoreBuffer(response);
        }
    } else {
        fatal("There should only ever be reads, "
            "writes or faults at this point\n");
    }

    lsq.popResponse(response);

    if (inst->traceData) {
        inst->traceData->setPredicate((use_context_predicate ?
            context.readPredicate() : false));
    }

    /* Generate output to account for branches */
    tryToBranch(inst, fault, branch);
}

bool
Execute::isInterrupted(ThreadID thread_id) const
{
    return cpu.checkInterrupts(thread_id);
}

bool
Execute::takeInterrupt(ThreadID thread_id, BranchData &branch)
{
    DPRINTF(MinorInterrupt, "Considering interrupt status from PC: %s\n",
        cpu.getContext(thread_id)->pcState());

    Fault interrupt = cpu.getInterruptController(thread_id)->getInterrupt();

    if (interrupt != NoFault) {
        /* The interrupt *must* set pcState */
        cpu.getInterruptController(thread_id)->updateIntrInfo();
        interrupt->invoke(cpu.getContext(thread_id));

        assert(!lsq.accessesInFlight());

        DPRINTF(MinorInterrupt, "Invoking interrupt: %s to PC: %s\n",
            interrupt->name(), cpu.getContext(thread_id)->pcState());

        /* Assume that an interrupt *must* cause a branch.  Assert this? */

        updateBranchData(thread_id, BranchData::Interrupt,
            MinorDynInst::bubble(), cpu.getContext(thread_id)->pcState(),
            branch);
    }

    return interrupt != NoFault;
}

bool
Execute::executeMemRefInst(MinorDynInstPtr inst, BranchData &branch,
    bool &passed_predicate, Fault &fault)
{
    bool issued = false;

    /* Set to true if the mem op. is issued and sent to the mem system */
    passed_predicate = false;

    if (!lsq.canRequest()) {
        /* Not acting on instruction yet as the memory
         * queues are full */
        issued = false;
    } else {
        ThreadContext *thread = cpu.getContext(inst->id.threadId);
        std::unique_ptr<PCStateBase> old_pc(thread->pcState().clone());

        ExecContext context(cpu, *cpu.threads[inst->id.threadId], *this, inst);

        DPRINTF(MinorExecute, "Initiating memRef inst: %s\n", *inst);

        Fault init_fault = inst->staticInst->initiateAcc(&context,
            inst->traceData);

        if (inst->inLSQ) {
            if (init_fault != NoFault) {
                assert(inst->translationFault != NoFault);
                // Translation faults are dealt with in handleMemResponse()
                init_fault = NoFault;
            } else {
                // If we have a translation fault then it got suppressed  by
                // initateAcc()
                inst->translationFault = NoFault;
            }
        }

        if (init_fault != NoFault) {
            DPRINTF(MinorExecute, "Fault on memory inst: %s"
                " initiateAcc: %s\n", *inst, init_fault->name());
            fault = init_fault;
        } else {
            /* Only set this if the instruction passed its
             * predicate */
            if (!context.readMemAccPredicate()) {
                DPRINTF(MinorMem, "No memory access for inst: %s\n", *inst);
                assert(context.readPredicate());
            }
            passed_predicate = context.readPredicate();

            /* Set predicate in tracing */
            if (inst->traceData)
                inst->traceData->setPredicate(passed_predicate);

            /* If the instruction didn't pass its predicate
             * or it is a predicated vector instruction and the
             * associated predicate register is all-false (and so will not
             * progress from here)  Try to branch to correct and branch
             * mis-prediction. */
            if (!inst->inLSQ) {
                /* Leave it up to commit to handle the fault */
                lsq.pushFailedRequest(inst);
                inst->inLSQ = true;
            }
        }

        /* Restore thread PC */
        thread->pcState(*old_pc);
        issued = true;
    }

    return issued;
}

/** Increment a cyclic buffer index for indices [0, cycle_size-1] */
inline unsigned int
cyclicIndexInc(unsigned int index, unsigned int cycle_size)
{
    unsigned int ret = index + 1;

    if (ret == cycle_size)
        ret = 0;

    return ret;
}

/** Decrement a cyclic buffer index for indices [0, cycle_size-1] */
inline unsigned int
cyclicIndexDec(unsigned int index, unsigned int cycle_size)
{
    int ret = index - 1;

    if (ret < 0)
        ret = cycle_size - 1;

    return ret;
}

unsigned int
Execute::issue(ThreadID thread_id)
{
    const ForwardInstData *insts_in = getInput(thread_id);
    ExecuteThreadInfo &thread = executeInfo[thread_id];

    /* Early termination if we have no instructions */
    if (!insts_in)
        return 0;

    /* Start from the first FU */
    unsigned int fu_index = 0;

    /* Remains true while instructions are still being issued.  If any
     *  instruction fails to issue, this is set to false and we exit issue.
     *  This strictly enforces in-order issue.  For other issue behaviours,
     *  a more complicated test in the outer while loop below is needed. */
    bool issued = true;

    /* Number of insts issues this cycle to check for issueLimit */
    unsigned num_insts_issued = 0;

    /* Number of memory ops issues this cycle to check for memoryIssueLimit */
    unsigned num_mem_insts_issued = 0;

    do {
        MinorDynInstPtr inst = insts_in->insts[thread.inputIndex];
        Fault fault = inst->fault;
        bool discarded = false;
        bool issued_mem_ref = false;

        if (inst->isBubble()) {
            /* Skip */
            issued = true;
        } else if (cpu.getContext(thread_id)->status() ==
            ThreadContext::Suspended)
        {
            DPRINTF(MinorExecute, "Discarding inst: %s from suspended"
                " thread\n", *inst);

            issued = true;
            discarded = true;
        } else if (inst->id.streamSeqNum != thread.streamSeqNum) {
            DPRINTF(MinorExecute, "Discarding inst: %s as its stream"
                " state was unexpected, expected: %d\n",
                *inst, thread.streamSeqNum);
            issued = true;
            discarded = true;
        } else {
            /* Try and issue an instruction into an FU, assume we didn't and
             * fix that in the loop */
            issued = false;

            /* Try FU from 0 each instruction */
            fu_index = 0;

            /* Try and issue a single instruction stepping through the
             *  available FUs */
            do {
                FUPipeline *fu = funcUnits[fu_index];

                DPRINTF(MinorExecute, "Trying to issue inst: %s to FU: %d\n",
                    *inst, fu_index);

                /* Does the examined fu have the OpClass-related capability
                 *  needed to execute this instruction?  Faults can always
                 *  issue to any FU but probably should just 'live' in the
                 *  inFlightInsts queue rather than having an FU. */
                bool fu_is_capable = (!inst->isFault() ?
                    fu->provides(inst->staticInst->opClass()) : true);

                if (inst->isNoCostInst()) {
                    /* Issue free insts. to a fake numbered FU */
                    fu_index = noCostFUIndex;

                    /* And start the countdown on activity to allow
                     *  this instruction to get to the end of its FU */
                    cpu.activityRecorder->activity();

                    /* Mark the destinations for this instruction as
                     *  busy */
                    scoreboard[thread_id].markupInstDests(inst, cpu.curCycle() +
                        Cycles(0), cpu.getContext(thread_id), false);

                    DPRINTF(MinorExecute, "Issuing %s to %d\n", inst->id, noCostFUIndex);
                    inst->fuIndex = noCostFUIndex;
                    inst->extraCommitDelay = Cycles(0);
                    inst->extraCommitDelayExpr = NULL;

                    /* Push the instruction onto the inFlight queue so
                     *  it can be committed in order */
                    QueuedInst fu_inst(inst);
                    thread.inFlightInsts->push(fu_inst);

                    issued = true;

                } else if (inst->decodedVectorOp.executionClass ==
                               VectorExecutionClass::VpuOffload &&
                           cpu.isVectorOffloadEnabled()) {
                    /** As if it's an VPUOfload instruction
                     * it doesn't have to pass through an VPU, thus we don't
                     * have to check whether there is one available.*/

                    /** We check dependencies right here to ensure that the
                     * instruction can be offloaded to the VPU later. */
                    if (!scoreboard[thread_id].canVPUInstOffload(
                            inst, cpu.curCycle(), cpu.getContext(thread_id))) {
                        DPRINTF(MinorExecute,
                                "Instruction %s cannot be offloaded to VPU\n",
                                *inst);
                        break;
                    }

                    fu_index = noCostFUIndex;
                    cpu.activityRecorder->activity();

                    scoreboard[thread_id].markupInstDests(
                        inst, cpu.curCycle() + Cycles(0),
                        cpu.getContext(thread_id), true);

                    inst->fuIndex = noCostFUIndex;
                    inst->extraCommitDelay = Cycles(0);
                    inst->extraCommitDelayExpr = NULL;

                    MinorVectorState vector_state;
                    vector_state.inst = inst;
                    vector_state.decoded = inst->decodedVectorOp;
                    vector_state.vectorClass =
                        classifyVectorOffload(inst->decodedVectorOp);
                    vector_state.phase = MinorVectorPhase::ReadyToGrant;

                    QueuedInst fu_inst(inst);
                    thread.inFlightInsts->push(fu_inst);
                    thread.vpuOffloadStates.push_back(vector_state);

                    issued = true;
                } else if (!fu_is_capable || fu->alreadyPushed()) {
                    /* Skip */
                    if (!fu_is_capable) {
                        DPRINTF(MinorExecute, "Can't issue as FU: %d isn't"
                            " capable\n", fu_index);
                    } else {
                        DPRINTF(MinorExecute, "Can't issue as FU: %d is"
                            " already busy\n", fu_index);
                    }
                } else if (fu->stalled) {
                    DPRINTF(MinorExecute, "Can't issue inst: %s into FU: %d,"
                        " it's stalled\n",
                        *inst, fu_index);
                } else if (!fu->canInsert()) {
                    DPRINTF(MinorExecute, "Can't issue inst: %s to busy FU"
                        " for another: %d cycles\n",
                        *inst, fu->cyclesBeforeInsert());
                } else {
                    MinorFUTiming *timing = (!inst->isFault() ?
                        fu->findTiming(inst->staticInst) : NULL);

                    const std::vector<Cycles> *src_latencies =
                        (timing ? &(timing->srcRegsRelativeLats)
                            : NULL);

                    const std::vector<bool> *cant_forward_from_fu_indices =
                        &(fu->cantForwardFromFUIndices);

                    if (timing && timing->suppress) {
                        DPRINTF(MinorExecute, "Can't issue inst: %s as extra"
                            " decoding is suppressing it\n",
                            *inst);
                    } else if (!scoreboard[thread_id].canInstIssue(inst,
                        src_latencies, cant_forward_from_fu_indices,
                        cpu.curCycle(), cpu.getContext(thread_id)))
                    {
                        DPRINTF(MinorExecute, "Can't issue inst: %s yet\n",
                            *inst);
                    } else {
                        /* Can insert the instruction into this FU */
                        DPRINTF(MinorExecute, "Issuing inst: %s"
                            " into FU %d\n", *inst,
                            fu_index);
                        // Update ALU access stats.
                        if (!inst->isFault()) {
                            auto tid = thread_id;
                            if (inst->staticInst->isInteger()) {
                                cpu.executeStats[tid]->numIntAluAccesses++;
                            }
                            if (inst->staticInst->isFloating()) {
                                cpu.executeStats[tid]->numFpAluAccesses++;
                            }
                            if (inst->staticInst->isVector()) {
                                cpu.executeStats[tid]->numVecAluAccesses++;
                            }
                        }
                        Cycles extra_dest_retire_lat = Cycles(0);
                        TimingExpr *extra_dest_retire_lat_expr = NULL;
                        Cycles extra_assumed_lat = Cycles(0);

                        /* Add the extraCommitDelay and extraAssumeLat to
                         *  the FU pipeline timings */
                        if (timing) {
                            extra_dest_retire_lat =
                                timing->extraCommitLat;
                            extra_dest_retire_lat_expr =
                                timing->extraCommitLatExpr;
                            extra_assumed_lat =
                                timing->extraAssumedLat;
                        }

                        issued_mem_ref = inst->isMemRef();

                        QueuedInst fu_inst(inst);

                        /* Decorate the inst with FU details */
                        inst->fuIndex = fu_index;
                        inst->extraCommitDelay = extra_dest_retire_lat;
                        inst->extraCommitDelayExpr =
                            extra_dest_retire_lat_expr;

                        if (issued_mem_ref) {
                            /* Remember which instruction this memory op
                             *  depends on so that initiateAcc can be called
                             *  early */
                            if (allowEarlyMemIssue) {
                                inst->instToWaitFor =
                                    scoreboard[thread_id].execSeqNumToWaitFor(inst,
                                        cpu.getContext(thread_id));

                                if (lsq.getLastMemBarrier(thread_id) >
                                    inst->instToWaitFor)
                                {
                                    DPRINTF(MinorExecute, "A barrier will"
                                        " cause a delay in mem ref issue of"
                                        " inst: %s until after inst"
                                        " %d(exec)\n", *inst,
                                        lsq.getLastMemBarrier(thread_id));

                                    inst->instToWaitFor =
                                        lsq.getLastMemBarrier(thread_id);
                                } else {
                                    DPRINTF(MinorExecute, "Memory ref inst:"
                                        " %s must wait for inst %d(exec)"
                                        " before issuing\n",
                                        *inst, inst->instToWaitFor);
                                }

                                inst->canEarlyIssue = true;
                            }
                            /* Also queue this instruction in the memory ref
                             *  queue to ensure in-order issue to the LSQ */
                            DPRINTF(MinorExecute, "Pushing mem inst: %s\n",
                                *inst);
                            thread.inFUMemInsts->push(fu_inst);
                        }

                        /* Update the # of insts. issued per OpClass type */
                        if (!inst->isFault()) {
                            auto opclass = inst->staticInst->opClass();
                            issueStats.issuedInstType[thread_id][opclass]++;
                        }

                        /* Issue to FU */
                        fu->push(fu_inst);
                        /* And start the countdown on activity to allow
                         *  this instruction to get to the end of its FU */
                        cpu.activityRecorder->activity();

                        /* Mark the destinations for this instruction as
                         *  busy */
                        scoreboard[thread_id].markupInstDests(inst, cpu.curCycle() +
                            fu->description.opLat +
                            extra_dest_retire_lat +
                            extra_assumed_lat,
                            cpu.getContext(thread_id),
                            issued_mem_ref && extra_assumed_lat == Cycles(0));

                        /* Push the instruction onto the inFlight queue so
                         *  it can be committed in order */
                        thread.inFlightInsts->push(fu_inst);

                        issued = true;
                    }
                }

                fu_index++;
            } while (fu_index != numFuncUnits && !issued);

            if (!issued)
                DPRINTF(MinorExecute, "Didn't issue inst: %s\n", *inst);
        }

        if (issued) {
            /* Generate MinorTrace's MinorInst lines.  Do this at commit
             *  to allow better instruction annotation? */
            if (debug::MinorTrace && !inst->isBubble()) {
                inst->minorTraceInst(*this);
            }

            /* Mark up barriers in the LSQ */
            if (!discarded && inst->isInst() &&
                inst->staticInst->isFullMemBarrier())
            {
                DPRINTF(MinorMem, "Issuing memory barrier inst: %s\n", *inst);
                lsq.issuedMemBarrierInst(inst);
            }

            if (inst->traceData && setTraceTimeOnIssue) {
                inst->traceData->setWhen(curTick());
            }

            if (issued_mem_ref)
                num_mem_insts_issued++;

            if (!discarded && !inst->isBubble()) {
                num_insts_issued++;

                if (num_insts_issued == issueLimit)
                    DPRINTF(MinorExecute, "Reached inst issue limit\n");
            }

            thread.inputIndex++;
            DPRINTF(MinorExecute, "Stepping to next inst inputIndex: %d\n",
                thread.inputIndex);
        }

        /* Got to the end of a line */
        if (thread.inputIndex == insts_in->width()) {
            popInput(thread_id);
            /* Set insts_in to null to force us to leave the surrounding
             *  loop */
            insts_in = NULL;

            if (processMoreThanOneInput) {
                DPRINTF(MinorExecute, "Wrapping\n");
                insts_in = getInput(thread_id);
            }
        }
    } while (insts_in && thread.inputIndex < insts_in->width() &&
        /* We still have instructions */
        fu_index != numFuncUnits && /* Not visited all FUs */
        issued && /* We've not yet failed to issue an instruction */
        num_insts_issued != issueLimit && /* Still allowed to issue */
        num_mem_insts_issued != memoryIssueLimit);

    return num_insts_issued;
}

bool
Execute::tryPCEvents(ThreadID thread_id)
{
    ThreadContext *thread = cpu.getContext(thread_id);
    unsigned int num_pc_event_checks = 0;

    /* Handle PC events on instructions */
    Addr oldPC;
    do {
        oldPC = thread->pcState().instAddr();
        cpu.threads[thread_id]->pcEventQueue.service(oldPC, thread);
        num_pc_event_checks++;
    } while (oldPC != thread->pcState().instAddr());

    if (num_pc_event_checks > 1) {
        DPRINTF(PCEvent, "Acting on PC Event to PC: %s\n",
            thread->pcState());
    }

    return num_pc_event_checks > 1;
}

void
Execute::doInstCommitAccounting(MinorDynInstPtr inst)
{
    assert(!inst->isFault());
    bool is_nop = inst->staticInst->isNop();
    const ThreadID tid = inst->id.threadId;
    MinorThread *thread = cpu.threads[tid];
    const bool in_user_mode = thread->getIsaPtr()->inUserMode();

    /* Increment the many and various inst and op counts in the
     *  thread and system */
    if (!inst->staticInst->isMicroop() || inst->staticInst->isLastMicroop())
    {
        thread->numInst++;
        thread->threadStats.numInsts++;
        cpu.commitStats[tid]->numInsts++;
        cpu.executeStats[tid]->numInsts++;
        cpu.baseStats.numInsts++;
        if (in_user_mode) {
            cpu.commitStats[tid]->numUserInsts++;
        }

        if (!is_nop) {
            cpu.commitStats[inst->id.threadId]->numInstsNotNOP++;
        }

        /* N8 (fase 3.5): instrucciones escalares retiradas mientras la VPU
         *  sigue con comandos ya retirados (progreso escalar útil). */
        if (inst->decodedVectorOp.executionClass !=
                VectorExecutionClass::VpuOffload &&
            !executeInfo[tid].retiredVpuCommands.empty()) {
            cpu.stats.vectorScalarOverlapInsts++;
        }

        /* Act on events related to instruction counts */
        thread->comInstEventQueue.serviceEvents(thread->numInst);
    }

    thread->numOp++;
    thread->threadStats.numOps++;
    if (!is_nop) {
        cpu.commitStats[tid]->numOpsNotNOP++;
    }

    if (inst->staticInst->isMemRef()) {
        cpu.executeStats[tid]->numMemRefs++;
        cpu.commitStats[tid]->numMemRefs++;
        thread->threadStats.numMemRefs++;
    }
    if (inst->staticInst->isLoad()) {
        cpu.executeStats[tid]->numLoadInsts++;
        cpu.commitStats[tid]->numLoadInsts++;
    }

    if (inst->staticInst->isStore() || inst->staticInst->isAtomic()) {
        cpu.commitStats[tid]->numStoreInsts++;
    }
    if (inst->staticInst->isInteger()) {
        cpu.commitStats[tid]->numIntInsts++;
    }

    if (inst->staticInst->isFloating()) {
        cpu.commitStats[tid]->numFpInsts++;
    }

    if (inst->staticInst->isVector()) {
        cpu.commitStats[tid]->numVecInsts++;
    }
    if (inst->staticInst->isControl()) {
        cpu.executeStats[tid]->numBranches++;
    }
    if (inst->staticInst->isCall() || inst->staticInst->isReturn()) {
        cpu.commitStats[tid]->numCallsReturns++;
    }
    if (inst->staticInst->isCall()) {
        cpu.commitStats[tid]->functionCalls++;
    }

    cpu.commitStats[tid]->numOps++;
    cpu.commitStats[tid]
        ->committedInstType[inst->staticInst->opClass()]++;
    cpu.commitStats[tid]->updateComCtrlStats(inst->staticInst);
    if (in_user_mode) {
        cpu.commitStats[tid]->numUserOps++;
    }

    /* Set the CP SeqNum to the numOps commit number */
    if (inst->traceData)
        inst->traceData->setCPSeq(thread->numOp);

    cpu.probeInstCommit(inst->staticInst, inst->pc->instAddr());
}

void
Execute::accepted(vector_engine::CommandKey command)
{
    for (auto &thread_info : executeInfo) {
        for (auto &state : thread_info.vpuOffloadStates) {
            if (state.commandKey == command) {
                panic_if(state.phase != MinorVectorPhase::Dispatched,
                         "MinorCPU received an unexpected VPU acceptance");
                state.phase = MinorVectorPhase::Accepted;

                state.command.reset();

                /** Con la retirada al aceptar (fase 3.5), la aritmética y
                 *  las slides pueden retirarse ya. Hoy accepted llega
                 *  dentro de dispatch(), desde commit; despertar Execute
                 *  cubre también una aceptación posterior. */
                if (maxRetiredVectorOffloads > 0) {
                    cpu.wakeupOnEvent(Pipeline::ExecuteStageId);
                }
                return;
            }
        }
    }

    panic("MinorCPU received acceptance for an unknown VPU command");
}

void
Execute::addressesChecked(vector_engine::CommandKey command)
{
    /** Fase 3.5-A: llega una vez, sólo para memoria, después de accepted
     *  y antes de completed. La instrucción sigue en la ventana: la
     *  memoria no se retira antes de este evento. */
    for (auto &thread_info : executeInfo) {
        for (auto &state : thread_info.vpuOffloadStates) {
            if (state.commandKey == command) {
                panic_if(state.phase != MinorVectorPhase::Accepted ||
                             !isVectorMemoryClass(state.vectorClass) ||
                             state.addressesChecked,
                         "MinorCPU received an unexpected VPU address "
                         "check");
                state.addressesChecked = true;
                if (maxRetiredVectorOffloads > 0) {
                    cpu.wakeupOnEvent(Pipeline::ExecuteStageId);
                }
                return;
            }
        }
    }

    panic("MinorCPU received an address check for an unknown VPU command");
}

void
Execute::completed(const vector_engine::VectorCompletion &completion)
{
    for (auto &thread_info : executeInfo) {
        for (auto &state : thread_info.vpuOffloadStates) {
            if (state.commandKey == completion.command) {
                panic_if(state.phase != MinorVectorPhase::Accepted,
                         "MinorCPU received an unexpected VPU completion");
                state.completion = completion;
                state.phase = MinorVectorPhase::Completed;

                cpu.wakeupOnEvent(Pipeline::ExecuteStageId);
                return;
            }
        }
    }

    /** Comando cuya instrucción ya se retiró (fase 3.5). */
    for (ThreadID tid = 0; tid < executeInfo.size(); ++tid) {
        auto &retired_commands = executeInfo[tid].retiredVpuCommands;
        for (auto it = retired_commands.begin();
             it != retired_commands.end(); ++it) {
            if (it->commandKey != completion.command) {
                continue;
            }
            completeRetiredVectorCommand(tid, *it, completion);
            retired_commands.erase(it);

            /** Puede desbloquear una instrucción que sincroniza con los
             *  comandos retirados o una memoria escalar retenida. */
            cpu.wakeupOnEvent(Pipeline::ExecuteStageId);
            return;
        }
    }

    panic("MinorCPU received completion for an unknown VPU command");
}

void
Execute::completeRetiredVectorCommand(
    ThreadID thread_id, const MinorRetiredVectorCommand &retired,
    const vector_engine::VectorCompletion &completion)
{
#if USE_RISCV_ISA
    switch (completion.status) {
        case vector_engine::CompletionStatus::Success: {
            /** N3: los flags FP llegan después de la retirada, como en
             *  Ara. Se acumulan en fflags; FS ya se marcó Dirty al retirar
             *  la instrucción FP, y quien lee o escribe fflags/fcsr ha
             *  esperado a este completed. */
            if (completion.fpFlags) {
                ThreadContext *thread = cpu.getContext(thread_id);
                const auto flags =
                    thread->readMiscReg(RiscvISA::MISCREG_FFLAGS);
                thread->setMiscReg(RiscvISA::MISCREG_FFLAGS,
                                   flags | completion.fpFlags);
                cpu.stats.vectorFpExceptions++;
            }
            break;
        }

        case vector_engine::CompletionStatus::MemoryFault: {
            /** N9 (contrato de la 3.5-C): un error de acceso tardío de una
             *  memoria ya retirada en addressesChecked no puede volverse
             *  preciso. Es fatal, como un error de acceso escalar en
             *  Execute::handleMemResponse. */
            Addr vaddr = ~Addr(0);
            std::string fault_name = "unknown";
            if (completion.fault) {
                vaddr = completion.fault->address.value_or(~Addr(0));
                if (completion.fault->fault) {
                    fault_name = completion.fault->fault->name();
                }
            }
            fatal("Late vector memory access error after retirement: %s "
                  "vaddr=%#x [ctx:%d, cmd:%lu, execSeqNum:%lu]\n",
                  fault_name, vaddr, retired.commandKey.contextId,
                  retired.commandKey.commandId, retired.execSeqNum);
            break;
        }

        default:
            /** Un comando retirado es anterior a toda memoria sin
             *  comprobar, así que la VPU no lo cancela; y una aritmética o
             *  slide aceptada no puede fallar. */
            panic("Retired VPU command [ctx:%d, cmd:%lu] completed with "
                  "an unexpected status %d\n",
                  retired.commandKey.contextId, retired.commandKey.commandId,
                  static_cast<int>(completion.status));
            break;
    }
#else
    panic("VPU offload requires RISC-V support");
#endif
}

bool
Execute::commitInst(MinorDynInstPtr inst, bool early_memory_issue,
    BranchData &branch, Fault &fault, bool &committed,
    bool &completed_mem_issue)
{
    ThreadID thread_id = inst->id.threadId;
    ThreadContext *thread = cpu.getContext(thread_id);

    bool completed_inst = true;
    fault = NoFault;

    /* Is the thread for this instruction suspended?  In that case, just
     *  stall as long as there are no pending interrupts */
    if (thread->status() == ThreadContext::Suspended &&
        !isInterrupted(thread_id))
    {
        panic("We should never hit the case where we try to commit from a "
              "suspended thread as the streamSeqNum should not match");
    } else if (inst->isFault()) {
        ExecContext context(cpu, *cpu.threads[thread_id], *this, inst);

        DPRINTF(MinorExecute, "Fault inst reached Execute: %s\n",
            inst->fault->name());

        fault = inst->fault;
        // Decode faults may retain an instruction for ISA diagnostics.
        inst->fault->invoke(thread, inst->staticInst);

        tryToBranch(inst, fault, branch);

#if USE_RISCV_ISA
    } else if (inst->decodedVectorOp.executionClass ==
                   VectorExecutionClass::VpuOffload &&
               cpu.isVectorOffloadEnabled()) {
        /*
         * 2. Intercepción VPU Offload.
         * Todas las instrucciones vectoriales (vadd, vle, vse...) entran aquí.
         * Evitamos que las de memoria caigan al LSQ escalar y que vayan a
         * tc->execute().
         */
        DPRINTF(MinorExecute, "Trying to commit VPU Offload inst: %s\n",
                *inst);

        completed_inst = false;

        ExecuteThreadInfo &ex_info = executeInfo[thread_id];

        /** Comprobamos que la instrucción que se retira coincide con la
         *  que se encuentra en cabeza de vpuOffloadStates. */
        assert(!ex_info.vpuOffloadStates.empty() &&
               ex_info.vpuOffloadStates.front().inst->id.execSeqNum ==
                   inst->id.execSeqNum);

        MinorVectorState *vec_state = &ex_info.vpuOffloadStates.front();

        /** Intentar avanzar el despacho de la ventana vectorial concurrente
         *  hacia la VPU. */
        if (!vec_state->rejected) {
            advanceVectorDispatch(thread_id);
        }

        /** Si la instrucción fue rechazada por la CPU o por la VPU,
         *  procesamos la excepción arquitectónica aquí en su punto de
         *  retiro en orden de programa. */
        if (vec_state->rejected) {
            const auto *riscv_inst =
                dynamic_cast<const RiscvISA::RiscvStaticInst *>(
                    inst->staticInst.get());
            fatal_if(!riscv_inst, "VPU offload requires a RISC-V instruction");

            std::string fault_msg;
            if (vec_state->cpuFaultMessage) {
                fault_msg = *vec_state->cpuFaultMessage;
                DPRINTF(MinorExecute,
                        "CPU aborted vector offload: %s, inst: %s\n",
                        fault_msg.c_str(), *inst);
            } else {
                const char *reason_str = "Unknown";
                if (vec_state->rejectionReason) {
                    switch (*vec_state->rejectionReason) {
                        case vector_engine::RejectionReason::InvalidIdentity:
                            reason_str = "InvalidIdentity";
                            break;
                        case vector_engine::RejectionReason::
                            InvalidVectorConfig:
                            reason_str = "InvalidVectorConfig";
                            break;
                        case vector_engine::RejectionReason::
                            InvalidRegisterGroup:
                            reason_str = "InvalidRegisterGroup";
                            break;
                        case vector_engine::RejectionReason::InvalidPayload:
                            reason_str = "InvalidPayload";
                            break;
                        case vector_engine::RejectionReason::
                            UnsupportedOperation:
                            reason_str = "UnsupportedOperation";
                            break;
                        case vector_engine::RejectionReason::
                            UnsupportedConfiguration:
                            reason_str = "UnsupportedConfiguration";
                            break;
                        case vector_engine::RejectionReason::DuplicateCommand:
                            reason_str = "DuplicateCommand";
                            break;
                        default:
                            break;
                    }
                }

                DPRINTF(MinorExecute,
                        "VPU rejected vector command: reason=%s, inst: %s\n",
                        reason_str, *inst);

                fault_msg = "VPU rejected vector command";
                if (vec_state->rejectionReason) {
                    fault_msg += " (";
                    fault_msg += reason_str;
                    fault_msg += ")";
                }
            }

            fault = std::make_shared<RiscvISA::IllegalInstFault>(
                fault_msg, riscv_inst->machInst);
            fault->invoke(thread, inst->staticInst);
            tryToBranch(inst, fault, branch);
            completed_inst = true;
            committed = false;
            return completed_inst;
        }

        /** Si aún no ha completado (está en Dispatched o Accepted), se
         *  retira ya si su clase lo permite (fase 3.5, como CVA6 con Ara);
         *  si no, se espera de forma asíncrona al callback completed(). */
        if (vec_state->phase != MinorVectorPhase::Completed) {
            bool tracker_full = false;
            if (!canRetireVectorBeforeCompletion(*vec_state, &tracker_full)) {
                if (tracker_full) {
                    cpu.stats.vectorRetiredTrackerFull++;
                }
                return completed_inst;
            }

            const auto *riscv_inst =
                dynamic_cast<const RiscvISA::RiscvStaticInst *>(
                    inst->staticInst.get());
            fatal_if(!riscv_inst, "VPU offload requires a RISC-V instruction");

            /** Efectos de una instrucción que ya no puede fallar: RVV pone
             *  vstart a cero al terminar toda instrucción vectorial, y el
             *  estado VS (y FS, si es FP) pasa a Dirty. Los fflags llegan
             *  después con completed(); las instrucciones que los leen o
             *  escriben esperan (mustWaitForRetiredVectorCommands). */
            thread->setMiscReg(RiscvISA::MISCREG_VSTART, 0);
            ExecContext context(cpu, *cpu.threads[thread_id], *this, inst);
            RiscvISA::updateVPUStatus(&context, riscv_inst->machInst,
                                      /* set_dirty */ true,
                                      /* check_vill */ false);
            if (vec_state->vectorClass == MinorVectorClass::FpArithmetic) {
                RiscvISA::updateFPUStatus(&context, riscv_inst->machInst,
                                          /* set_dirty */ true);
            }

            /** El comando sigue en la VPU: Minor conserva su identidad
             *  hasta el completed. La entrada de la ventana se borra al
             *  sacar la instrucción de inFlightInsts. */
            MinorRetiredVectorCommand retired;
            retired.commandKey = *vec_state->commandKey;
            retired.execSeqNum = inst->id.execSeqNum;
            retired.vectorClass = vec_state->vectorClass;
            ex_info.retiredVpuCommands.push_back(retired);

            if (isVectorMemoryClass(vec_state->vectorClass)) {
                cpu.stats.vectorRetiredOnAddressCheck++;
            } else {
                cpu.stats.vectorRetiredOnAccept++;
            }
            DPRINTF(MinorExecute,
                    "Retiring VPU offload before completion "
                    "[ctx:%d, cmd:%lu]: %s\n",
                    retired.commandKey.contextId,
                    retired.commandKey.commandId, *inst);

            completed_inst = true;
            committed = true;
            return completed_inst;
        } else {
            /** Fase Completed: aplicar efectos arquitectónicos CPU
             *  y retirar. M4 (fase 3.4): fflags y vstart sólo se escriben
             *  con Success o MemoryFault. Un Cancelled llega detrás del
             *  trap de una instrucción anterior y no debe tocar vstart. */
            const auto status = vec_state->completion->status;
            if (status == vector_engine::CompletionStatus::Success ||
                status == vector_engine::CompletionStatus::MemoryFault) {
                if (vec_state->completion->fpFlags) {
                    const auto flags =
                        thread->readMiscReg(RiscvISA::MISCREG_FFLAGS);
                    thread->setMiscReg(RiscvISA::MISCREG_FFLAGS,
                                       flags |
                                           vec_state->completion->fpFlags);
                    cpu.stats.vectorFpExceptions++;
                }
                thread->setMiscReg(RiscvISA::MISCREG_VSTART,
                                   vec_state->completion->finalVstart);
            }

            ExecContext context(cpu, *cpu.threads[thread_id], *this, inst);

            switch (status) {
                case vector_engine::CompletionStatus::Success: {
                    const auto *riscv_inst =
                        dynamic_cast<const RiscvISA::RiscvStaticInst *>(
                            inst->staticInst.get());
                    fatal_if(!riscv_inst,
                             "VPU offload requires a RISC-V instruction");

                    // Actualizar mstatus.vs = DIRTY utilizando la función
                    // nativa de la ISA de gem5.
                    RiscvISA::updateVPUStatus(&context, riscv_inst->machInst,
                                              /* set_dirty */ true,
                                              /* check_vill */ false);

                    // Si produjo flags de coma flotante o fue una operación
                    // FP, actualizar mstatus.fs = DIRTY.
                    if (vec_state->completion->fpFlags ||
                        (vec_state->decoded.payload &&
                         std::holds_alternative<DecodedArithmeticOp>(
                             *vec_state->decoded.payload) &&
                         vector_engine::operationTraits(
                             std::get<DecodedArithmeticOp>(
                                 *vec_state->decoded.payload)
                                 .operation)
                             ->requiresFpContext)) {
                        RiscvISA::updateFPUStatus(&context,
                                                  riscv_inst->machInst,
                                                  /* set_dirty */ true);
                    }
                    break;
                }

                case vector_engine::CompletionStatus::MemoryFault: {
                    panic_if(!vec_state->completion->fault,
                             "VPU MemoryFault completion without fault info");
                    const auto &info = *vec_state->completion->fault;
                    fault = info.fault;
                    // vstart ya se ha escrito arriba con finalVstart; se lee
                    // de vuelta para registrar el estado arquitectónico con
                    // el que se invoca el fault. Sin dirección o índice, la
                    // traza muestra -1.
                    const Addr vaddr = info.address.value_or(~Addr(0));
                    int element = -1;
                    if (info.elementIndex) {
                        element = static_cast<int>(*info.elementIndex);
                    }
                    const auto vstart = thread->readMiscRegNoEffect(
                        RiscvISA::MISCREG_VSTART);
                    DPRINTF(MinorExecute,
                            "VPU Offload returned a memory fault: %s "
                            "vaddr=%#x element=%d vstart=%d\n",
                            fault->name(), vaddr, element,
                            static_cast<int>(vstart));
                    fault->invoke(thread, inst->staticInst);
                    break;
                }

                case vector_engine::CompletionStatus::IllegalInstruction: {
                    const auto *riscv_inst =
                        dynamic_cast<const RiscvISA::RiscvStaticInst *>(
                            inst->staticInst.get());
                    fatal_if(!riscv_inst,
                             "VPU offload requires a RISC-V instruction");
                    DPRINTF(MinorExecute,
                            "VPU Offload reported IllegalInstruction: %s\n",
                            *inst);
                    fault = std::make_shared<RiscvISA::IllegalInstFault>(
                        "VPU reported illegal instruction during execution",
                        riscv_inst->machInst);
                    fault->invoke(thread, inst->staticInst);
                    break;
                }

                case vector_engine::CompletionStatus::Cancelled:
                    DPRINTF(MinorExecute,
                            "VPU Offload instruction was cancelled: %s\n",
                            *inst);
                    cpu.stats.vectorCancelledCommands++;
                    break;

                case vector_engine::CompletionStatus::InternalError:
                default:
                    panic("VPU reported InternalError for command "
                          "[ctx:%d, cmd:%lu] (inst: %s)\n",
                          vec_state->completion->command.contextId,
                          vec_state->completion->command.commandId, *inst);
                    break;
            }

            tryToBranch(inst, fault, branch);
            completed_inst = true;
            committed = (fault == NoFault &&
                         vec_state->completion->status ==
                             vector_engine::CompletionStatus::Success);
            return completed_inst;
        }

#endif
    } else if (inst->isInst() && mustWaitForScalarStores(inst)) {
        /* La instrucción puede leer memoria de forma funcional (llamada
         *  emulada en SE, m5op): espera a que los stores escalares ya
         *  retirados salgan del store buffer. lsq.step() lo sigue vaciando
         *  y needsToTick() mantiene Execute activo mientras tanto. */
        DPRINTF(MinorExecute, "Waiting for the store buffer to drain: %s\n",
                *inst);
        cpu.stats.storeBufferSyncWaits++;
        completed_inst = false;
    } else if (inst->isInst() && mustWaitForRetiredVectorCommands(inst)) {
        /* Fase 3.5: la instrucción sincroniza con comandos vectoriales
         *  ya retirados que siguen en la VPU. Su completed() despierta
         *  Execute para reintentarlo. */
        DPRINTF(MinorExecute, "Waiting for retired VPU commands: %s\n",
                *inst);
        cpu.stats.vectorScalarSyncWaits++;
        completed_inst = false;
    } else if (inst->staticInst->isMemRef()) {
        if (hasPendingVpuMemoryConflict(inst)) {
            DPRINTF(MinorMem, "Waiting for older vector memory: %s\n",
                    *inst);
            cpu.stats.vectorScalarMemoryWaits++;
            return false;
        }
        /* Memory accesses are executed in two parts:
         *  executeMemRefInst -- calculates the EA and issues the access
         *      to memory.  This is done here.
         *  handleMemResponse -- handles the response packet, done by
         *      Execute::commit
         *
         *  While the memory access is in its FU, the EA is being
         *  calculated.  At the end of the FU, when it is ready to
         *  'commit' (in this function), the access is presented to the
         *  memory queues.  When a response comes back from memory,
         *  Execute::commit will commit it.
         */
        bool predicate_passed = false;
        bool completed_mem_inst = executeMemRefInst(inst, branch,
            predicate_passed, fault);

        if (completed_mem_inst && fault != NoFault) {
            if (early_memory_issue) {
                DPRINTF(MinorExecute, "Fault in early executing inst: %s\n",
                    fault->name());
                /* Don't execute the fault, just stall the instruction
                 *  until it gets to the head of inFlightInsts */
                inst->canEarlyIssue = false;
                /* Not completed as we'll come here again to pick up
                 * the fault when we get to the end of the FU */
                completed_inst = false;
            } else {
                DPRINTF(MinorExecute, "Fault in execute: %s\n",
                    fault->name());
                fault->invoke(thread, inst->staticInst);

                tryToBranch(inst, fault, branch);
                completed_inst = true;
            }
        } else {
            completed_inst = completed_mem_inst;
        }
        completed_mem_issue = completed_inst;
    } else if (inst->isInst() && inst->staticInst->isFullMemBarrier() &&
               !lsq.canPushIntoStoreBuffer()) {
        DPRINTF(MinorExecute, "Can't commit data barrier inst: %s yet as"
            " there isn't space in the store buffer\n", *inst);

        completed_inst = false;
    } else if (inst->isInst() && inst->staticInst->isQuiesce() &&
               !branch.isBubble()) {
        /* This instruction can suspend, need to be able to communicate
         * backwards, so no other branches may evaluate this cycle*/
        completed_inst = false;
    } else {
        ExecContext context(cpu, *cpu.threads[thread_id], *this, inst);

        DPRINTF(MinorExecute, "Committing inst: %s\n", *inst);

        fault = inst->staticInst->execute(&context,
            inst->traceData);

        /* Set the predicate for tracing and dump */
        if (inst->traceData)
            inst->traceData->setPredicate(context.readPredicate());

        committed = true;

        if (fault != NoFault) {
            if (inst->traceData) {
                if (debug::ExecFaulting) {
                    inst->traceData->setFaulting(true);
                } else {
                    delete inst->traceData;
                    inst->traceData = NULL;
                }
            }

            DPRINTF(MinorExecute, "Fault in execute of inst: %s fault: %s\n",
                *inst, fault->name());
            fault->invoke(thread, inst->staticInst);
        }

        tryToBranch(inst, fault, branch);
    }

    if (completed_inst) {
        /* Keep a copy of this instruction's predictionSeqNum just in case
         * we need to issue a branch without an instruction (such as an
         * interrupt) */
        executeInfo[thread_id].lastPredictionSeqNum = inst->id.predictionSeqNum;

        /* Check to see if this instruction suspended the current thread. */
        if (!inst->isFault() &&
            thread->status() == ThreadContext::Suspended &&
            branch.isBubble() && /* It didn't branch too */
            !isInterrupted(thread_id)) /* Don't suspend if we have
                interrupts */
        {
            auto &resume_pc = cpu.getContext(thread_id)->pcState();

            assert(resume_pc.microPC() == 0);

            DPRINTF(MinorInterrupt, "Suspending thread: %d from Execute"
                " inst: %s\n", thread_id, *inst);

            cpu.fetchStats[thread_id]->numFetchSuspends++;

            updateBranchData(thread_id, BranchData::SuspendThread, inst,
                resume_pc, branch);
        }
    }

    return completed_inst;
}

void
Execute::commit(ThreadID thread_id, bool only_commit_microops, bool discard,
    BranchData &branch)
{
    Fault fault = NoFault;
    Cycles now = cpu.curCycle();
    ExecuteThreadInfo &ex_info = executeInfo[thread_id];

    /**
     * Try and execute as many instructions from the end of FU pipelines as
     *  possible.  This *doesn't* include actually advancing the pipelines.
     *
     * We do this by looping on the front of the inFlightInsts queue for as
     *  long as we can find the desired instruction at the end of the
     *  functional unit it was issued to without seeing a branch or a fault.
     *  In this function, these terms are used:
     *      complete -- The instruction has finished its passage through
     *          its functional unit and its fate has been decided
     *          (committed, discarded, issued to the memory system)
     *      commit -- The instruction is complete(d), not discarded and has
     *          its effects applied to the CPU state
     *      discard(ed) -- The instruction is complete but not committed
     *          as its streamSeqNum disagrees with the current
     *          Execute::streamSeqNum
     *
     *  Commits are also possible from two other places:
     *
     *  1) Responses returning from the LSQ
     *  2) Mem ops issued to the LSQ ('committed' from the FUs) earlier
     *      than their position in the inFlightInsts queue, but after all
     *      their dependencies are resolved.
     */

    /* Has an instruction been completed?  Once this becomes false, we stop
     *  trying to complete instructions. */
    bool completed_inst = true;

    /* Number of insts committed this cycle to check against commitLimit */
    unsigned int num_insts_committed = 0;

    /* Number of memory access instructions committed to check against
     *  memCommitLimit */
    unsigned int num_mem_refs_committed = 0;

    if (only_commit_microops && !ex_info.inFlightInsts->empty()) {
        DPRINTF(MinorInterrupt, "Only commit microops %s %d\n",
            *(ex_info.inFlightInsts->front().inst),
            ex_info.lastCommitWasEndOfMacroop);
    }

    while (!ex_info.inFlightInsts->empty() && /* Some more instructions to process */
        !branch.isStreamChange() && /* No real branch */
        fault == NoFault && /* No faults */
        completed_inst && /* Still finding instructions to execute */
        num_insts_committed != commitLimit /* Not reached commit limit */
        )
    {
        if (only_commit_microops) {
            DPRINTF(MinorInterrupt, "Committing tail of insts before"
                " interrupt: %s\n",
                *(ex_info.inFlightInsts->front().inst));
        }

        QueuedInst *head_inflight_inst = &(ex_info.inFlightInsts->front());
        /** To keep track of the VPUOffload instructions that are being
         * committed */
        if (head_inflight_inst->inst->decodedVectorOp.executionClass ==
                VectorExecutionClass::VpuOffload &&
            cpu.isVectorOffloadEnabled()) {

            DPRINTF(MinorExecute, "Trying to commit VPU Offload inst: %s\n",
                    *(head_inflight_inst->inst));
        }

        InstSeqNum head_exec_seq_num =
            head_inflight_inst->inst->id.execSeqNum;

        /* The instruction we actually process if completed_inst
         *  remains true to the end of the loop body.
         *  Start by considering the the head of the in flight insts queue */
        MinorDynInstPtr inst = head_inflight_inst->inst;

        bool committed_inst = false;
        bool discard_inst = false;
        bool completed_mem_ref = false;
        bool issued_mem_ref = false;
        bool early_memory_issue = false;

        /* Must set this again to go around the loop */
        completed_inst = false;

        /* If we're just completing a macroop before an interrupt or drain,
         *  can we stil commit another microop (rather than a memory response)
         *  without crosing into the next full instruction? */
        bool can_commit_insts =
            !ex_info.inFlightInsts->empty() &&
            (!(only_commit_microops && ex_info.lastCommitWasEndOfMacroop) ||
             mustCompleteVpuOffload(thread_id));

        /* Can we find a mem response for this inst */
        LSQ::LSQRequestPtr mem_response =
            (inst->inLSQ ? lsq.findResponse(inst) : NULL);

        DPRINTF(MinorExecute, "Trying to commit canCommitInsts: %d\n",
            can_commit_insts);

        /* Test for PC events after every instruction */
        if (isInbetweenInsts(thread_id) && tryPCEvents(thread_id)) {
            ThreadContext *thread = cpu.getContext(thread_id);

            /* Branch as there was a change in PC */
            updateBranchData(thread_id, BranchData::UnpredictedBranch,
                MinorDynInst::bubble(), thread->pcState(), branch);
        } else if (mem_response &&
            num_mem_refs_committed < memoryCommitLimit)
        {
            /* Try to commit from the memory responses next */
            discard_inst = inst->id.streamSeqNum !=
                           ex_info.streamSeqNum || discard;

            DPRINTF(MinorExecute, "Trying to commit mem response: %s\n",
                *inst);

            /* Complete or discard the response */
            if (discard_inst) {
                DPRINTF(MinorExecute, "Discarding mem inst: %s as its"
                    " stream state was unexpected, expected: %d\n",
                    *inst, ex_info.streamSeqNum);

                lsq.popResponse(mem_response);
            } else {
                handleMemResponse(inst, mem_response, branch, fault);
                committed_inst = true;
            }

            completed_mem_ref = true;
            completed_inst = true;
        } else if (can_commit_insts) {
            /* If true, this instruction will, subject to timing tweaks,
             *  be considered for completion.  try_to_commit flattens
             *  the `if' tree a bit and allows other tests for inst
             *  commit to be inserted here. */
            bool try_to_commit = false;

            /* Try and issue memory ops early if they:
             *  - Can push a request into the LSQ
             *  - Have reached the end of their FUs
             *  - Have had all their dependencies satisfied
             *  - Are from the right stream
             *
             *  For any other case, leave it to the normal instruction
             *  issue below to handle them.
             */
            if (!only_commit_microops && !ex_info.inFUMemInsts->empty() &&
                lsq.canRequest()) {
                DPRINTF(MinorExecute, "Trying to commit from mem FUs\n");

                const MinorDynInstPtr head_mem_ref_inst =
                    ex_info.inFUMemInsts->front().inst;
                FUPipeline *fu = funcUnits[head_mem_ref_inst->fuIndex];
                const MinorDynInstPtr &fu_inst = fu->front().inst;

                /* Use this, possibly out of order, inst as the one
                 *  to 'commit'/send to the LSQ */
                if (!fu_inst->isBubble() && !fu_inst->inLSQ &&
                    fu_inst->canEarlyIssue &&
                    ex_info.streamSeqNum == fu_inst->id.streamSeqNum &&
                    head_exec_seq_num > fu_inst->instToWaitFor &&
                    !hasPendingVpuMemoryConflict(fu_inst)) {
                    DPRINTF(MinorExecute, "Issuing mem ref early"
                        " inst: %s instToWaitFor: %d\n",
                        *(fu_inst), fu_inst->instToWaitFor);

                    inst = fu_inst;
                    try_to_commit = true;
                    early_memory_issue = true;
                    completed_inst = true;
                }
            }

            /* Try and commit FU-less insts. Including VPU offload instructions
             */
            bool sendToVPU = inst->decodedVectorOp.executionClass ==
                                 VectorExecutionClass::VpuOffload &&
                             cpu.isVectorOffloadEnabled();

            if (!completed_inst && (inst->isNoCostInst() || sendToVPU)) {
                DPRINTF(MinorExecute, "Committing no cost inst: %s", *inst);

                try_to_commit = true;
                completed_inst = true;
            }

            /* Try to issue from the ends of FUs and the inFlightInsts
             *  queue */
            if (!completed_inst && !inst->inLSQ) {
                DPRINTF(MinorExecute, "Trying to commit from FUs\n");

                /* Try to commit from a functional unit */
                /* Is the head inst of the expected inst's FU actually the
                 *  expected inst? */
                QueuedInst &fu_inst =
                    funcUnits[inst->fuIndex]->front();
                InstSeqNum fu_inst_seq_num = fu_inst.inst->id.execSeqNum;

                if (fu_inst.inst->isBubble()) {
                    /* No instruction ready */
                    completed_inst = false;
                } else if (fu_inst_seq_num != head_exec_seq_num) {
                    /* Past instruction: we must have already executed it
                     * in the same cycle and so the head inst isn't
                     * actually at the end of its pipeline
                     * Future instruction: handled above and only for
                     * mem refs on their way to the LSQ */
                } else if (fu_inst.inst->id == inst->id)  {
                    /* All instructions can be committed if they have the
                     *  right execSeqNum and there are no in-flight
                     *  mem insts before us */
                    try_to_commit = true;
                    completed_inst = true;
                }
            }

            if (try_to_commit) {
                discard_inst = inst->id.streamSeqNum !=
                    ex_info.streamSeqNum || discard;

                /** Para evitar que instrucciones vectoriales que ya han sido
                 *  enviadas a la VPU sean descartadas. */
                if (discard_inst &&
                    inst->decodedVectorOp.executionClass ==
                        VectorExecutionClass::VpuOffload &&
                    cpu.isVectorOffloadEnabled()) {
                    for (const auto &vec_state : ex_info.vpuOffloadStates) {
                        if (vec_state.inst->id == inst->id) {
                            /** Sólo una reserva o un dispatch impiden
                             *  el descarte de la instrucción. */
                            if (vec_state.mustComplete()) {
                                DPRINTF(MinorExecute,
                                        "Protecting VPU inst from discard: "
                                        "%s\n",
                                        *inst);
                                discard_inst = false;
                            }
                            break;
                        }
                    }
                }
                /* Is this instruction discardable as its streamSeqNum
                 *  doesn't match? */
                if (!discard_inst) {
                    /* Try to commit or discard a non-memory instruction.
                     *  Memory ops are actually 'committed' from this FUs
                     *  and 'issued' into the memory system so we need to
                     *  account for them later (commit_was_mem_issue gets
                     *  set) */
                    if (inst->extraCommitDelayExpr) {
                        DPRINTF(MinorExecute, "Evaluating expression for"
                            " extra commit delay inst: %s\n", *inst);

                        ThreadContext *thread = cpu.getContext(thread_id);

                        TimingExprEvalContext context(inst->staticInst,
                            thread, NULL);

                        uint64_t extra_delay = inst->extraCommitDelayExpr->
                            eval(context);

                        DPRINTF(MinorExecute, "Extra commit delay expr"
                            " result: %d\n", extra_delay);

                        if (extra_delay < 128) {
                            inst->extraCommitDelay += Cycles(extra_delay);
                        } else {
                            DPRINTF(MinorExecute, "Extra commit delay was"
                                " very long: %d\n", extra_delay);
                        }
                        inst->extraCommitDelayExpr = NULL;
                    }

                    /* Move the extraCommitDelay from the instruction
                     *  into the minimumCommitCycle */
                    if (inst->extraCommitDelay != Cycles(0)) {
                        inst->minimumCommitCycle = cpu.curCycle() +
                            inst->extraCommitDelay;
                        inst->extraCommitDelay = Cycles(0);
                    }

                    /* @todo Think about making lastMemBarrier be
                     *  MAX_UINT_64 to avoid using 0 as a marker value */
                    if (!inst->isFault() && inst->isMemRef() &&
                        lsq.getLastMemBarrier(thread_id) <
                            inst->id.execSeqNum &&
                        lsq.getLastMemBarrier(thread_id) != 0)
                    {
                        DPRINTF(MinorExecute, "Not committing inst: %s yet"
                            " as there are incomplete barriers in flight\n",
                            *inst);
                        completed_inst = false;
                    } else if (inst->minimumCommitCycle > now) {
                        DPRINTF(MinorExecute, "Not committing inst: %s yet"
                            " as it wants to be stalled for %d more cycles\n",
                            *inst, inst->minimumCommitCycle - now);
                        completed_inst = false;
                    } else {
                        completed_inst = commitInst(inst,
                            early_memory_issue, branch, fault,
                            committed_inst, issued_mem_ref);
                    }
                } else {
                    /* Discard instruction */
                    completed_inst = true;
                }

                if (completed_inst) {
                    /* Allow the pipeline to advance.  If the FU head
                     *  instruction wasn't the inFlightInsts head
                     *  but had already been committed, it would have
                     *  unstalled the pipeline before here */
                    if (inst->fuIndex != noCostFUIndex) {
                        DPRINTF(MinorExecute, "Unstalling %d for inst %s\n", inst->fuIndex, inst->id);
                        funcUnits[inst->fuIndex]->stalled = false;
                    }
                }
            }
        } else {
            DPRINTF(MinorExecute, "No instructions to commit\n");
            completed_inst = false;
        }

        /* All discardable instructions must also be 'completed' by now */
        assert(!(discard_inst && !completed_inst));

        /* Instruction committed but was discarded due to streamSeqNum
         *  mismatch */
        if (discard_inst) {
            DPRINTF(MinorExecute, "Discarding inst: %s as its stream"
                " state was unexpected, expected: %d\n",
                *inst, ex_info.streamSeqNum);

            if (fault == NoFault) {
                cpu.executeStats[thread_id]->numDiscardedOps++;
            }
        }

        /* Mark the mem inst as being in the LSQ */
        if (issued_mem_ref) {
            inst->fuIndex = 0;
            inst->inLSQ = true;
        }

        /* Pop issued (to LSQ) and discarded mem refs from the inFUMemInsts
         *  as they've *definitely* exited the FUs */
        if (completed_inst && inst->isMemRef()) {
            /* The MemRef could have been discarded from the FU or the memory
             *  queue, so just check an FU instruction */
            if (!ex_info.inFUMemInsts->empty() &&
                ex_info.inFUMemInsts->front().inst == inst)
            {
                ex_info.inFUMemInsts->pop();
            }
        }

        if (completed_inst && !(issued_mem_ref && fault == NoFault)) {
            /* Note that this includes discarded insts */
            DPRINTF(MinorExecute, "Completed inst: %s\n", *inst);

            /* Got to the end of a full instruction? */
            ex_info.lastCommitWasEndOfMacroop = inst->isFault() ||
                inst->isLastOpInInst();

            /* lastPredictionSeqNum is kept as a convenience to prevent its
             *  value from changing too much on the minorview display */
            ex_info.lastPredictionSeqNum = inst->id.predictionSeqNum;

            /* Finished with the inst, remove it from the inst queue and
             *  clear its dependencies */
            ex_info.inFlightInsts->pop();

            /* Remove its state too from the VPUO. states queue.*/
            if (inst->decodedVectorOp.executionClass ==
                VectorExecutionClass::VpuOffload) {
                auto &states = ex_info.vpuOffloadStates;
                assert(!states.empty());
                assert(states.front().inst->id == inst->id);
                states.pop_front();
            }

            /* Complete barriers in the LSQ/move to store buffer */
            if (inst->isInst() && inst->staticInst->isFullMemBarrier()) {
                DPRINTF(MinorMem, "Completing memory barrier"
                    " inst: %s committed: %d\n", *inst, committed_inst);
                lsq.completeMemBarrierInst(inst, committed_inst);
            }

            bool is_vpu_offload = inst->decodedVectorOp.executionClass ==
                                      VectorExecutionClass::VpuOffload &&
                                  cpu.isVectorOffloadEnabled();
            scoreboard[thread_id].clearInstDests(inst, inst->isMemRef() ||
                                                           is_vpu_offload);
        }

        /* Handle per-cycle instruction counting */
        if (committed_inst) {
            bool is_no_cost_inst = inst->isNoCostInst();

            /* Don't show no cost instructions as having taken a commit
             *  slot */
            if (debug::MinorTrace && !is_no_cost_inst)
                ex_info.instsBeingCommitted.insts[num_insts_committed] = inst;

            if (!is_no_cost_inst)
                num_insts_committed++;

            if (num_insts_committed == commitLimit)
                DPRINTF(MinorExecute, "Reached inst commit limit\n");

            /* Re-set the time of the instruction if that's required for
             * tracing */
            if (inst->traceData) {
                if (setTraceTimeOnCommit)
                    inst->traceData->setWhen(curTick());
                inst->traceData->dump();
            }

            if (completed_mem_ref)
                num_mem_refs_committed++;

            if (num_mem_refs_committed == memoryCommitLimit)
                DPRINTF(MinorExecute, "Reached mem ref commit limit\n");

            if (fault == NoFault) {
                doInstCommitAccounting(inst);
            }
        }
    }
}

bool
Execute::mustCompleteVpuOffload(ThreadID thread_id) const
{
    const auto &states = executeInfo[thread_id].vpuOffloadStates;
    for (const auto &state : states) {
        if (state.mustComplete()) {
            return true;
        }
    }
    return false;
}

bool
Execute::hasPendingVpuMemoryConflict(MinorDynInstPtr inst) const
{
    /* Un store escalar, un AMO o un SC escribe memoria: debe esperar a los
     *  loads y stores vectoriales anteriores. Un load escalar (también LR)
     *  sólo a los stores. Hasta la fase 3.5 la parte de loads se cumplía
     *  porque la memoria vectorial se retiraba en completed; con la
     *  retirada en addressesChecked hay que comprobarla expresamente. */
    const bool writes_memory =
        inst->staticInst->isStore() || inst->staticInst->isAtomic();
    auto conflicts = [writes_memory](MinorVectorClass vector_class) {
        if (vector_class == MinorVectorClass::Store) {
            return true;
        }
        return writes_memory && vector_class == MinorVectorClass::Load;
    };

    const auto &info = executeInfo[inst->id.threadId];

    /* Los comandos retirados son todos anteriores a inst. */
    for (const auto &retired : info.retiredVpuCommands) {
        if (conflicts(retired.vectorClass)) {
            return true;
        }
    }

    for (const auto &state : info.vpuOffloadStates) {
        if (state.inst->id.execSeqNum >= inst->id.execSeqNum) {
            break;
        }
        if (conflicts(state.vectorClass)) {
            return true;
        }
    }
    return false;
}

bool
Execute::mustWaitForScalarStores(MinorDynInstPtr inst) const
{
    const StaticInstPtr &static_inst = inst->staticInst;
    if (!static_inst->isNonSpeculative()) {
        return false;
    }
#if USE_RISCV_ISA
    /* Los CSR también son no especulativos en gem5, pero no leen memoria:
     *  no necesitan esperar al store buffer. */
    if (dynamic_cast<const RiscvISA::CSROp *>(static_inst.get())) {
        return false;
    }
#endif
    return !lsq.storeBuffer.isDrained();
}

bool
Execute::mustWaitForRetiredVectorCommands(MinorDynInstPtr inst) const
{
    const auto &retired_commands =
        executeInfo[inst->id.threadId].retiredVpuCommands;
    if (retired_commands.empty()) {
        return false;
    }

    const StaticInstPtr &static_inst = inst->staticInst;

    auto any_retired = [&retired_commands](auto predicate) {
        for (const auto &retired : retired_commands) {
            if (predicate(retired.vectorClass)) {
                return true;
            }
        }
        return false;
    };

#if USE_RISCV_ISA
    /* Accesos a CSR (todos son no especulativos en gem5). Sólo fflags y
     *  fcsr dependen de comandos retirados: los flags de un comando FP
     *  llegan con su completed. Leer antes daría un valor incompleto, y
     *  escribir antes dejaría que esos flags se acumularan sobre el valor
     *  nuevo. frm, vl, vtype y vstart no esperan: cada comando capturó su
     *  configuración al despacharse, y uno retirado ya no cambia vstart. */
    if (dynamic_cast<const RiscvISA::CSROp *>(static_inst.get())) {
        const auto *riscv_inst =
            static_cast<const RiscvISA::RiscvStaticInst *>(static_inst.get());
        const uint64_t csr = riscv_inst->machInst.funct12;
        if (csr == RiscvISA::CSR_FFLAGS || csr == RiscvISA::CSR_FCSR) {
            return any_retired([](MinorVectorClass vector_class) {
                return vector_class == MinorVectorClass::FpArithmetic;
            });
        }
        return false;
    }
#endif

    /* ecall, ebreak, retornos de trap y m5ops: pueden observar memoria de
     *  forma funcional (emulación de llamadas en SE), cambiar de contexto,
     *  terminar la simulación o delimitar la región medida. Esperan a que
     *  la VPU termine todo lo retirado. */
    if (static_inst->isNonSpeculative()) {
        return true;
    }

    /* fence: ordena también la memoria vectorial, que puede seguir en
     *  vuelo tras retirarse en addressesChecked. */
    if (static_inst->isReadBarrier() || static_inst->isWriteBarrier()) {
        return any_retired(isVectorMemoryClass);
    }

    return false;
}

bool
Execute::canRetireVectorBeforeCompletion(const MinorVectorState &state,
                                         bool *tracker_full) const
{
    if (tracker_full) {
        *tracker_full = false;
    }
    const auto &info = executeInfo[state.inst->id.threadId];

    /* Sin capacidad de seguimiento, se retira en completed (hito 2). */
    if (maxRetiredVectorOffloads == 0) {
        return false;
    }

    /* Una instrucción protegida del descarte tras un trap anterior debe
     *  esperar su Cancelled y retirarse sin efectos. */
    if (state.inst->id.streamSeqNum != info.streamSeqNum ||
        state.rejected || state.phase != MinorVectorPhase::Accepted) {
        return false;
    }

    /* Aritmética y slides: aceptadas, ya no pueden fallar. Memoria: sólo
     *  cuando ninguna de sus direcciones puede fallar por traducción. */
    if (isVectorMemoryClass(state.vectorClass) && !state.addressesChecked) {
        return false;
    }

    /* Sin sitio, la instrucción espera su completed y se retira como en
     *  el hito 2: el seguimiento es un recurso finito. */
    if (info.retiredVpuCommands.size() >= maxRetiredVectorOffloads) {
        if (tracker_full) {
            *tracker_full = true;
        }
        return false;
    }
    return true;
}

bool
Execute::canDispatchBehind(const MinorVectorState &previous,
                           const MinorVectorState &current) const
{
    /* Con la ventana mixta, cualquier pareja consecutiva: memoria tras
     *  memoria (3.4), memoria con aritmética o slide (3.5) y slides con
     *  aritmética o con otra slide (3.6). La VPU ordena la memoria, aplica
     *  la barrera de seguridad de fault y serializa las slides. */
    if (vectorMixedWindow) {
        return true;
    }

    auto is_arithmetic = [](MinorVectorClass vector_class) {
        return vector_class == MinorVectorClass::Arithmetic ||
               vector_class == MinorVectorClass::FpArithmetic;
    };
    return is_arithmetic(previous.vectorClass) &&
           is_arithmetic(current.vectorClass);
}

bool
Execute::isInbetweenInsts(ThreadID thread_id) const
{
    return executeInfo[thread_id].lastCommitWasEndOfMacroop &&
           !lsq.accessesInFlight() && !mustCompleteVpuOffload(thread_id);
}

void
Execute::sampleVectorWaits()
{
#if USE_RISCV_ISA
    if (!cpu.isVectorOffloadEnabled()) {
        return;
    }

    // Atribuir los ciclos transcurridos al estado de la evaluación
    // anterior, que se mantuvo hasta ahora salvo por callbacks de la VPU.
    const Cycles now = cpu.curCycle();
    if (vectorSampleValid && now > lastVectorSampleCycle) {
        const Cycles elapsed = now - lastVectorSampleCycle;
        const auto &previous = lastVectorSample;
        if (previous.waitGrant) {
            cpu.stats.vectorWaitGrantCycles += elapsed;
        }
        if (previous.inVpu) {
            cpu.stats.vectorWaitCompletionCycles += elapsed;
        }
        if (previous.retainedCompletion) {
            cpu.stats.vectorRetainedCompletionCycles += elapsed;
        }
        if (previous.retiredCount > 0) {
            cpu.stats.vectorRetiredPendingCycles += elapsed;
        }
        if (previous.inVpuCount >= 2) {
            cpu.stats.vectorMultiActiveCycles += elapsed;
        }
        // La última posición agrupa siete o más comandos en la VPU.
        const unsigned int dist_index = std::min(previous.inVpuCount, 7U);
        cpu.stats.vectorActiveCommandsDistribution[dist_index] += elapsed;
    }

    // Observar el estado actual de la ventana de cada hilo.
    VectorWaitSample sample;
    for (const auto &info : executeInfo) {
        /* Los comandos retirados siguen en la VPU: cuentan en la ocupación,
         *  pero no como espera de Minor. */
        sample.retiredCount += info.retiredVpuCommands.size();
        sample.inVpuCount += info.retiredVpuCommands.size();
        for (size_t i = 0;
             i < info.vpuOffloadStates.size() && i < maxActiveVectorOffloads;
             ++i) {
            const auto &st = info.vpuOffloadStates[i];
            if (st.phase == MinorVectorPhase::WaitGrant) {
                sample.waitGrant = true;
            } else if (st.phase == MinorVectorPhase::Dispatched ||
                       st.phase == MinorVectorPhase::Accepted) {
                sample.inVpu = true;
                sample.inVpuCount++;
            } else if (st.phase == MinorVectorPhase::Completed && i > 0) {
                sample.retainedCompletion = true;
            }
        }
    }
    lastVectorSample = sample;
    lastVectorSampleCycle = now;
    vectorSampleValid = true;
#endif
}

void
Execute::evaluate()
{
    sampleVectorWaits();

    if (!inp.outputWire->isBubble())
        inputBuffer[inp.outputWire->threadId].setTail(*inp.outputWire);

    BranchData &branch = *out.inputWire;

    unsigned int num_issued = 0;

    /* Do all the cycle-wise activities for dcachePort here to potentially
     *  free up input spaces in the LSQ's requests queue */
    lsq.step();

    /* Check interrupts first.  Will halt commit if interrupt found */
    bool interrupted = false;
    ThreadID interrupt_tid = checkInterrupts(branch, interrupted);

    if (interrupt_tid != InvalidThreadID) {
        /* Signalling an interrupt this cycle, not issuing/committing from
         * any other threads */
    } else if (!branch.isBubble()) {
        /* It's important that this is here to carry Fetch1 wakeups to Fetch1
         *  without overwriting them */
        DPRINTF(MinorInterrupt, "Execute skipping a cycle to allow old"
            " branch to complete\n");
    } else {
        ThreadID commit_tid = getCommittingThread();

        if (commit_tid != InvalidThreadID) {
            ExecuteThreadInfo& commit_info = executeInfo[commit_tid];

            DPRINTF(MinorExecute, "Attempting to commit [tid:%d]\n",
                    commit_tid);
            /* commit can set stalled flags observable to issue and so *must* be
             *  called first */
            if (commit_info.drainState != NotDraining) {
                if (commit_info.drainState == DrainCurrentInst) {
                    /* Commit only micro-ops, don't kill anything else */
                    commit(commit_tid, true, false, branch);

                    if (isInbetweenInsts(commit_tid))
                        setDrainState(commit_tid, DrainHaltFetch);

                    /* Discard any generated branch */
                    branch = BranchData::bubble();
                } else if (commit_info.drainState == DrainAllInsts) {
                    /* Kill all instructions */
                    while (getInput(commit_tid))
                        popInput(commit_tid);
                    commit(commit_tid, false, true, branch);
                }
            } else {
                /* Commit micro-ops only if interrupted.  Otherwise, commit
                 *  anything you like */
                DPRINTF(MinorExecute, "Committing micro-ops for interrupt[tid:%d]\n",
                        commit_tid);
                bool only_commit_microops = interrupted &&
                                            hasInterrupt(commit_tid);
                commit(commit_tid, only_commit_microops, false, branch);
            }

            /* Halt fetch, but don't do it until we have the current instruction in
             *  the bag */
            if (commit_info.drainState == DrainHaltFetch) {
                updateBranchData(commit_tid, BranchData::HaltFetch,
                        MinorDynInst::bubble(),
                        cpu.getContext(commit_tid)->pcState(), branch);

                cpu.wakeupOnEvent(Pipeline::ExecuteStageId);
                setDrainState(commit_tid, DrainAllInsts);
            }
        }
        ThreadID issue_tid = getIssuingThread();
        /* This will issue merrily even when interrupted in the sure and
         *  certain knowledge that the interrupt with change the stream */
        if (issue_tid != InvalidThreadID) {
            DPRINTF(MinorExecute, "Attempting to issue [tid:%d]\n",
                    issue_tid);
            num_issued = issue(issue_tid);
        }

    }

    /* Run logic to step functional units + decide if we are active on the next
     * clock cycle */
    std::vector<MinorDynInstPtr> next_issuable_insts;
    bool can_issue_next = false;

    for (ThreadID tid = 0; tid < cpu.numThreads; tid++) {
        /* Find the next issuable instruction for each thread and see if it can
           be issued */
        if (getInput(tid)) {
            unsigned int input_index = executeInfo[tid].inputIndex;
            MinorDynInstPtr inst = getInput(tid)->insts[input_index];
            if (inst->isFault()) {
                can_issue_next = true;
            } else if (!inst->isBubble()) {
                next_issuable_insts.push_back(inst);
            }
        }
    }

    bool becoming_stalled = true;

    /* Advance the pipelines and note whether they still need to be
     * advanced */
    for (unsigned int i = 0; i < numFuncUnits; i++) {
        FUPipeline *fu = funcUnits[i];
        fu->advance();

        /* If we need to tick again, the pipeline will have been left or set
         * to be unstalled */
        if (fu->occupancy !=0 && !fu->stalled)
            becoming_stalled = false;

        /* Could we possibly issue the next instruction from any thread?
         * This is quite an expensive test and is only used to determine
         * if the CPU should remain active, only run it if we aren't sure
         * we are active next cycle yet */
        for (auto inst : next_issuable_insts) {
            if (!fu->stalled && fu->provides(inst->staticInst->opClass()) &&
                scoreboard[inst->id.threadId].canInstIssue(inst,
                    NULL, NULL, cpu.curCycle() + Cycles(1),
                    cpu.getContext(inst->id.threadId))) {
                can_issue_next = true;
                break;
            }
        }
    }

    bool head_inst_might_commit = false;

    /* Could the head in flight insts be committed */
    for (auto const &info : executeInfo) {
        if (!info.inFlightInsts->empty()) {
            const QueuedInst &head_inst = info.inFlightInsts->front();

            if (head_inst.inst->isNoCostInst()) {
                head_inst_might_commit = true;
            } else if (head_inst.inst->decodedVectorOp.executionClass ==
                           VectorExecutionClass::VpuOffload &&
                       cpu.isVectorOffloadEnabled()) {

                ThreadID thread_id = head_inst.inst->id.threadId;
                const auto &states = executeInfo[thread_id].vpuOffloadStates;
                assert(!states.empty());
                /* También puede retirarse ya si su clase lo permite antes
                 *  del completed (fase 3.5). */
                if (states.front().phase == MinorVectorPhase::Completed ||
                    states.front().rejected ||
                    canRetireVectorBeforeCompletion(states.front())) {
                    head_inst_might_commit = true;
                } else {
                    for (const auto &st : states) {
                        if (st.phase == MinorVectorPhase::ReadyToGrant ||
                            st.phase == MinorVectorPhase::WaitGrant) {
                            head_inst_might_commit = true;
                            break;
                        }
                    }
                }

            } else {
                FUPipeline *fu = funcUnits[head_inst.inst->fuIndex];
                if ((fu->stalled &&
                     fu->front().inst->id == head_inst.inst->id) ||
                     lsq.findResponse(head_inst.inst))
                {
                    head_inst_might_commit = true;
                    break;
                }
            }
        }
    }

    DPRINTF(Activity, "Need to tick num issued insts: %s%s%s%s%s%s\n",
       (num_issued != 0 ? " (issued some insts)" : ""),
       (becoming_stalled ? "(becoming stalled)" : "(not becoming stalled)"),
       (can_issue_next ? " (can issued next inst)" : ""),
       (head_inst_might_commit ? "(head inst might commit)" : ""),
       (lsq.needsToTick() ? " (LSQ needs to tick)" : ""),
       (interrupted ? " (interrupted)" : ""));

    bool need_to_tick =
       num_issued != 0 || /* Issued some insts this cycle */
       !becoming_stalled || /* Some FU pipelines can still move */
       can_issue_next || /* Can still issue a new inst */
       head_inst_might_commit || /* Could possible commit the next inst */
       lsq.needsToTick() || /* Must step the dcache port */
       interrupted; /* There are pending interrupts */

    if (!need_to_tick) {
        DPRINTF(Activity, "The next cycle might be skippable as there are no"
            " advanceable FUs\n");
    }

    /* Wake up if we need to tick again */
    if (need_to_tick)
        cpu.wakeupOnEvent(Pipeline::ExecuteStageId);

    /* Note activity of following buffer */
    if (!branch.isBubble())
        cpu.activityRecorder->activity();

    /* Make sure the input (if any left) is pushed */
    if (!inp.outputWire->isBubble())
        inputBuffer[inp.outputWire->threadId].pushTail();
}

ThreadID
Execute::checkInterrupts(BranchData& branch, bool& interrupted)
{
    ThreadID tid = interruptPriority;
    /* Evaluate interrupts in round-robin based upon service */
    do {
        /* Has an interrupt been signalled?  This may not be acted on
         *  straighaway so this is different from took_interrupt */
        bool thread_interrupted = false;

        if (FullSystem && cpu.getInterruptController(tid)) {
            /* This is here because it seems that after drainResume the
             * interrupt controller isn't always set */
            thread_interrupted = executeInfo[tid].drainState == NotDraining &&
                isInterrupted(tid);
            interrupted = interrupted || thread_interrupted;
        } else {
            DPRINTF(MinorInterrupt, "No interrupt controller\n");
        }
        DPRINTF(MinorInterrupt, "[tid:%d] thread_interrupted?=%d isInbetweenInsts?=%d\n",
                tid, thread_interrupted, isInbetweenInsts(tid));
        /* Act on interrupts */
        if (thread_interrupted && isInbetweenInsts(tid)) {
            if (takeInterrupt(tid, branch)) {
                interruptPriority = tid;
                return tid;
            }
        } else {
            tid = (tid + 1) % cpu.numThreads;
        }
    } while (tid != interruptPriority);

    return InvalidThreadID;
}

bool
Execute::hasInterrupt(ThreadID thread_id)
{
    if (FullSystem && cpu.getInterruptController(thread_id)) {
        return executeInfo[thread_id].drainState == NotDraining &&
               isInterrupted(thread_id);
    }

    return false;
}

void
Execute::minorTrace() const
{
    std::ostringstream insts;
    std::ostringstream stalled;

    executeInfo[0].instsBeingCommitted.reportData(insts);
    lsq.minorTrace();
    inputBuffer[0].minorTrace();
    scoreboard[0].minorTrace();

    /* Report functional unit stalling in one string */
    unsigned int i = 0;
    while (i < numFuncUnits)
    {
        stalled << (funcUnits[i]->stalled ? '1' : 'E');
        i++;
        if (i != numFuncUnits)
            stalled << ',';
    }

    minor::minorTrace("insts=%s inputIndex=%d streamSeqNum=%d"
        " stalled=%s drainState=%d isInbetweenInsts=%d\n",
        insts.str(), executeInfo[0].inputIndex, executeInfo[0].streamSeqNum,
        stalled.str(), executeInfo[0].drainState, isInbetweenInsts(0));

    std::for_each(funcUnits.begin(), funcUnits.end(),
        std::mem_fn(&FUPipeline::minorTrace));

    executeInfo[0].inFlightInsts->minorTrace();
    executeInfo[0].inFUMemInsts->minorTrace();
}

inline ThreadID
Execute::getCommittingThread()
{
    std::vector<ThreadID> priority_list;

    switch (cpu.threadPolicy) {
      case enums::SingleThreaded:
          return 0;
      case enums::RoundRobin:
          priority_list = cpu.roundRobinPriority(commitPriority);
          break;
      case enums::Random:
          priority_list = cpu.randomPriority();
          break;
      default:
          panic("Invalid thread policy");
    }

    for (auto tid : priority_list) {
        ExecuteThreadInfo &ex_info = executeInfo[tid];
        bool can_commit_insts = !ex_info.inFlightInsts->empty();
        if (can_commit_insts) {
            QueuedInst *head_inflight_inst = &(ex_info.inFlightInsts->front());
            MinorDynInstPtr inst = head_inflight_inst->inst;

            can_commit_insts = can_commit_insts &&
                (!inst->inLSQ || (lsq.findResponse(inst) != NULL));

            if (!inst->inLSQ) {
                bool can_transfer_mem_inst = false;
                if (!ex_info.inFUMemInsts->empty() && lsq.canRequest()) {
                    const MinorDynInstPtr head_mem_ref_inst =
                        ex_info.inFUMemInsts->front().inst;
                    FUPipeline *fu = funcUnits[head_mem_ref_inst->fuIndex];
                    const MinorDynInstPtr &fu_inst = fu->front().inst;
                    can_transfer_mem_inst =
                        !fu_inst->isBubble() &&
                         fu_inst->id.threadId == tid &&
                         !fu_inst->inLSQ &&
                         fu_inst->canEarlyIssue &&
                         inst->id.execSeqNum > fu_inst->instToWaitFor;
                }

                bool can_execute_fu_inst = inst->fuIndex == noCostFUIndex;
                if (can_commit_insts && !can_transfer_mem_inst &&
                        inst->fuIndex != noCostFUIndex)
                {
                    QueuedInst& fu_inst = funcUnits[inst->fuIndex]->front();
                    can_execute_fu_inst = !fu_inst.inst->isBubble() &&
                        fu_inst.inst->id == inst->id;
                }

                can_commit_insts = can_commit_insts &&
                    (can_transfer_mem_inst || can_execute_fu_inst);
            }
        }


        if (can_commit_insts) {
            commitPriority = tid;
            return tid;
        }
    }

    return InvalidThreadID;
}

inline ThreadID
Execute::getIssuingThread()
{
    std::vector<ThreadID> priority_list;

    switch (cpu.threadPolicy) {
      case enums::SingleThreaded:
          return 0;
      case enums::RoundRobin:
          priority_list = cpu.roundRobinPriority(issuePriority);
          break;
      case enums::Random:
          priority_list = cpu.randomPriority();
          break;
      default:
          panic("Invalid thread scheduling policy.");
    }

    for (auto tid : priority_list) {
        if (getInput(tid)) {
            issuePriority = tid;
            return tid;
        }
    }

    return InvalidThreadID;
}

void
Execute::drainResume()
{
    DPRINTF(Drain, "MinorExecute drainResume\n");

    for (ThreadID tid = 0; tid < cpu.numThreads; tid++) {
        setDrainState(tid, NotDraining);
    }

    cpu.wakeupOnEvent(Pipeline::ExecuteStageId);
}

std::ostream &operator <<(std::ostream &os, Execute::DrainState state)
{
    switch (state)
    {
        case Execute::NotDraining:
          os << "NotDraining";
          break;
        case Execute::DrainCurrentInst:
          os << "DrainCurrentInst";
          break;
        case Execute::DrainHaltFetch:
          os << "DrainHaltFetch";
          break;
        case Execute::DrainAllInsts:
          os << "DrainAllInsts";
          break;
        default:
          os << "Drain-" << static_cast<int>(state);
          break;
    }

    return os;
}

void
Execute::setDrainState(ThreadID thread_id, DrainState state)
{
    DPRINTF(Drain, "setDrainState[%d]: %s\n", thread_id, state);
    executeInfo[thread_id].drainState = state;
}

unsigned int
Execute::drain()
{
    DPRINTF(Drain, "MinorExecute drain\n");

    for (ThreadID tid = 0; tid < cpu.numThreads; tid++) {
        if (executeInfo[tid].drainState == NotDraining) {
            cpu.wakeupOnEvent(Pipeline::ExecuteStageId);

            /* Go to DrainCurrentInst if we're between microops
             * or waiting on an unbufferable memory operation.
             * Otherwise we can go straight to DrainHaltFetch
             */
            if (isInbetweenInsts(tid))
                setDrainState(tid, DrainHaltFetch);
            else
                setDrainState(tid, DrainCurrentInst);
        }
    }
    return (isDrained() ? 0 : 1);
}

bool
Execute::isDrained()
{
    if (!lsq.isDrained())
        return false;

    for (ThreadID tid = 0; tid < cpu.numThreads; tid++) {
        if (!inputBuffer[tid].empty() ||
            !executeInfo[tid].inFlightInsts->empty() ||
            !executeInfo[tid].vpuOffloadStates.empty() ||
            /* N7: un comando retirado sigue en la VPU hasta su completed,
             *  que llega aunque Execute esté drenando. */
            !executeInfo[tid].retiredVpuCommands.empty()) {

            return false;
        }
    }

    return true;
}

Execute::~Execute()
{
    for (unsigned int i = 0; i < numFuncUnits; i++)
        delete funcUnits[i];

    for (ThreadID tid = 0; tid < cpu.numThreads; tid++) {
        delete executeInfo[tid].inFlightInsts;
    }
}

bool
Execute::instIsRightStream(MinorDynInstPtr inst)
{
    return inst->id.streamSeqNum == executeInfo[inst->id.threadId].streamSeqNum;
}

bool
Execute::instIsHeadInst(MinorDynInstPtr inst)
{
    bool ret = false;

    if (!executeInfo[inst->id.threadId].inFlightInsts->empty())
        ret = executeInfo[inst->id.threadId].inFlightInsts->front().inst->id == inst->id;

    return ret;
}

MinorCPU::MinorCPUPort &
Execute::getDcachePort()
{
    return lsq.getDcachePort();
}

Execute::IssueStats::IssueStats(MinorCPU *cpu)
    : statistics::Group(cpu),
      ADD_STAT(issuedInstType, statistics::units::Count::get(),
               "Number of instructions issued per FU type, per thread")
{
    issuedInstType.init(cpu->numThreads, enums::Num_OpClass)
        .flags(statistics::total | statistics::pdf | statistics::dist);
    issuedInstType.ysubnames(enums::OpClassStrings);
}

} // namespace minor
} // namespace gem5
