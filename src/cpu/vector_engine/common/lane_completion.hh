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

#ifndef __CPU_VECTOR_ENGINE_COMMON_LANE_COMPLETION_HH__
#define __CPU_VECTOR_ENGINE_COMMON_LANE_COMPLETION_HH__

#include <cstdint>

#include "cpu/vector_engine/common/lane_placement.hh"
#include "cpu/vector_engine/common/lane_task.hh"
#include "cpu/vector_engine/common/unit_completion.hh"

namespace gem5::vector_engine
{

/**
 * AraLane responde una sola vez, después de cerrar accesos y writeback.
 * Sólo Success es válido para los fragmentos aritméticos del baseline.
 */
struct LaneCompletion
{
    LaneFragmentKey key;
    UnitCompletionStatus status = UnitCompletionStatus::Success;
    // Publicados después de WriteAck, junto con la finalización del fragmento.
    FpExceptionFlags fpFlags = 0;
};

/**
 * Terminación de la parte de una tarea aritmética que corresponde a un
 * grupo de lanes (fase 3.7-B). El grupo la emite cuando han terminado
 * todos los fragmentos que el distribuidor le anunció para esa tarea, con
 * el estado y la unión de los flags FP de sus lanes. El distribuidor sólo
 * da por terminada la tarea cuando han informado todos los grupos con
 * fragmentos: ningún grupo cierra una instrucción con trabajo en otro.
 *
 * Es el mensaje que cruzaría la frontera de un grupo; con un único grupo
 * se entrega en el mismo instante que la última LaneCompletion.
 */
struct ClusterCompletion
{
    TaskKey task;
    ClusterId cluster = 0;
    // Fragmentos completados por el grupo; igual a los anunciados.
    uint32_t fragments = 0;
    UnitCompletionStatus status = UnitCompletionStatus::Success;
    FpExceptionFlags fpFlags = 0;
};

} // namespace gem5::vector_engine

#endif // __CPU_VECTOR_ENGINE_COMMON_LANE_COMPLETION_HH__
