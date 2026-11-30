/*
 * Copyright (c) 2012-2014 ARM Limited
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

#include "cpu/minor/stats.hh"

namespace gem5
{

namespace minor
{

MinorStats::MinorStats(BaseCPU *base_cpu, bool vector_offload)
    : statistics::Group(base_cpu),
      ADD_STAT(quiesceCycles, statistics::units::Cycle::get(),
               "Total number of cycles that CPU has spent quiesced or waiting "
               "for an interrupt"),
      ADD_STAT(vectorWaitGrantCycles, statistics::units::Cycle::get(),
               "Cycles with a vector instruction waiting for VPU grant "
               "(WaitGrant), counted by intervals including idle cycles"),
      ADD_STAT(
          vectorWaitCompletionCycles, statistics::units::Cycle::get(),
          "Cycles with a vector command in the VPU (Dispatched/Accepted), "
          "counted by intervals including idle cycles"),
      ADD_STAT(vectorRetainedCompletionCycles, statistics::units::Cycle::get(),
               "Cycles with a young completed vector instruction held for "
               "in-order retirement, counted by intervals"),
      ADD_STAT(vectorOffloadCommands, statistics::units::Count::get(),
               "Total vector offload commands dispatched to the VPU"),
      ADD_STAT(vectorMultiActiveCycles, statistics::units::Cycle::get(),
               "Cycles with two or more commands in the VPU (dispatched, not "
               "completed; includes queued and retired ones, not only "
               "executing)"),
      ADD_STAT(vectorActiveCommandsDistribution,
               statistics::units::Cycle::get(),
               "Cycles by number of commands in the VPU (dispatched, not "
               "completed; includes queued and retired ones); last bucket "
               "is 7 or more"),
      ADD_STAT(vectorBlockedCapacity, statistics::units::Count::get(),
               "Execute evaluations with more vector instructions than the "
               "dispatch window"),
      ADD_STAT(vectorBlockedOrder, statistics::units::Count::get(),
               "Execute evaluations where young dispatch stopped: not "
               "consecutive in program order"),
      ADD_STAT(vectorBlockedStructural, statistics::units::Count::get(),
               "Execute evaluations where young dispatch stopped: class "
               "pair not allowed by the window (arithmetic only unless "
               "vectorMixedWindow)"),
      ADD_STAT(vectorBlockedVstart, statistics::units::Count::get(),
               "Execute evaluations where young dispatch stopped: non-zero "
               "vstart"),
      ADD_STAT(
          vectorRejectedCommands, statistics::units::Count::get(),
          "Total vector commands rejected by CPU permissions or VPU grant"),
      ADD_STAT(vectorAluCommands, statistics::units::Count::get(),
               "Total integer arithmetic commands dispatched to VPU"),
      ADD_STAT(vectorFpuCommands, statistics::units::Count::get(),
               "Total floating-point arithmetic commands dispatched to VPU"),
      ADD_STAT(vectorMemCommands, statistics::units::Count::get(),
               "Total memory commands dispatched to VPU"),
      ADD_STAT(vectorSlideCommands, statistics::units::Count::get(),
               "Total slide commands dispatched to VPU"),
      ADD_STAT(vectorFpExceptions, statistics::units::Count::get(),
               "Total vector floating-point commands producing IEEE 754 "
               "flags"),
      ADD_STAT(storeBufferSyncWaits, statistics::units::Count::get(),
               "Execute evaluations where a non-speculative instruction "
               "waited for the scalar store buffer to drain"),
      ADD_STAT(vectorBlockedStoreBuffer, statistics::units::Count::get(),
               "Execute evaluations where a vector memory command waited "
               "for the scalar store buffer to drain"),
      ADD_STAT(vectorCancelledCommands, statistics::units::Count::get(),
               "Vector instructions retired as Cancelled after a trap"),
      ADD_STAT(vectorRetiredOnAccept, statistics::units::Count::get(),
               "Vector arithmetic and slides retired on acceptance"),
      ADD_STAT(vectorRetiredOnAddressCheck, statistics::units::Count::get(),
               "Vector memory instructions retired once their addresses "
               "were checked"),
      ADD_STAT(vectorRetiredTrackerFull, statistics::units::Count::get(),
               "Execute evaluations where the head could retire before "
               "completion but the retired-command tracking was full"),
      ADD_STAT(vectorRetiredPendingCycles, statistics::units::Cycle::get(),
               "Cycles with a retired vector command still in the VPU, "
               "counted by intervals"),
      ADD_STAT(vectorScalarSyncWaits, statistics::units::Count::get(),
               "Execute evaluations where a scalar instruction waited for "
               "retired vector commands (fflags/fcsr, fence or "
               "non-speculative)"),
      ADD_STAT(vectorScalarMemoryWaits, statistics::units::Count::get(),
               "Execute evaluations where a scalar memory access waited for "
               "older pending vector memory"),
      ADD_STAT(vectorScalarOverlapInsts, statistics::units::Count::get(),
               "Scalar instructions retired while retired vector commands "
               "were still in the VPU")
{
    quiesceCycles.prereq(quiesceCycles);
    storeBufferSyncWaits.prereq(storeBufferSyncWaits);
    vectorActiveCommandsDistribution.init(8).flags(statistics::pdf |
                                                   statistics::total);

    // Con offload, las métricas vectoriales se escriben aunque valgan cero:
    // un cero es un resultado, no una ausencia. Sin offload se ocultan
    // mientras valgan cero, para no añadir líneas a las simulaciones de
    // Minor que no usan la VPU.
    if (!vector_offload) {
        vectorWaitGrantCycles.prereq(vectorWaitGrantCycles);
        vectorWaitCompletionCycles.prereq(vectorWaitCompletionCycles);
        vectorRetainedCompletionCycles.prereq(vectorRetainedCompletionCycles);
        vectorOffloadCommands.prereq(vectorOffloadCommands);
        vectorMultiActiveCycles.prereq(vectorMultiActiveCycles);
        vectorActiveCommandsDistribution.prereq(vectorOffloadCommands);
        vectorBlockedCapacity.prereq(vectorBlockedCapacity);
        vectorBlockedOrder.prereq(vectorBlockedOrder);
        vectorBlockedStructural.prereq(vectorBlockedStructural);
        vectorBlockedVstart.prereq(vectorBlockedVstart);
        vectorRejectedCommands.prereq(vectorRejectedCommands);
        vectorAluCommands.prereq(vectorAluCommands);
        vectorFpuCommands.prereq(vectorFpuCommands);
        vectorMemCommands.prereq(vectorMemCommands);
        vectorSlideCommands.prereq(vectorSlideCommands);
        vectorFpExceptions.prereq(vectorFpExceptions);
        vectorBlockedStoreBuffer.prereq(vectorBlockedStoreBuffer);
        vectorCancelledCommands.prereq(vectorCancelledCommands);
        vectorRetiredOnAccept.prereq(vectorRetiredOnAccept);
        vectorRetiredOnAddressCheck.prereq(vectorRetiredOnAddressCheck);
        vectorRetiredTrackerFull.prereq(vectorRetiredTrackerFull);
        vectorRetiredPendingCycles.prereq(vectorRetiredPendingCycles);
        vectorScalarSyncWaits.prereq(vectorScalarSyncWaits);
        vectorScalarMemoryWaits.prereq(vectorScalarMemoryWaits);
        vectorScalarOverlapInsts.prereq(vectorScalarOverlapInsts);
    }
}

} // namespace minor
} // namespace gem5
