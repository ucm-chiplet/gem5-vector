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

#ifndef __CPU_MINOR_VECTOR_STATE_HH__
#define __CPU_MINOR_VECTOR_STATE_HH__

#include <optional>

#include "cpu/minor/dyn_inst.hh"
#include "cpu/minor/vector_types.hh"
#include "cpu/vector_engine/interface/cpu_vector_interface.hh"

namespace gem5::minor
{

/** Execute usa estas fases para seguir el envío y la respuesta de la VPU. */
enum class MinorVectorPhase : uint8_t
{
    ReadyToGrant, // Espera commit y el cierre de stores escalares anteriores.
    WaitGrant,    // Conserva el comando ante una respuesta Stall.
    Dispatched,   // Ha consumido la reserva; espera accepted.
    Accepted,     // Espera la respuesta final del comando.
    Completed,    // Debe procesar el resultado o la excepción.
};

/**
 * Clase de un offload a efectos de ventana, retirada y orden con la memoria
 * escalar. Se deduce una vez del payload decodificado al emitir.
 */
enum class MinorVectorClass : uint8_t
{
    Arithmetic,   // Aritmética entera; sólo produce efectos en el VRF.
    FpArithmetic, // Aritmética FP; además puede devolver fflags.
    Slide,        // Slides; sólo produce efectos en el VRF.
    Load,         // Carga vectorial: lee memoria.
    Store,        // Store vectorial: escribe memoria.
};

/** Devuelve si la clase accede a memoria. */
inline bool
isVectorMemoryClass(MinorVectorClass vector_class)
{
    return vector_class == MinorVectorClass::Load ||
           vector_class == MinorVectorClass::Store;
}

/**
 * Estado que Execute conserva hasta retirar la instrucción o tratar su fallo.
 * Execute es su propietario, no la instrucción a la que apunta inst.
 */
struct MinorVectorState
{
    MinorDynInstPtr inst;
    MinorVectorPhase phase = MinorVectorPhase::ReadyToGrant;
    DecodedVectorOp decoded;
    MinorVectorClass vectorClass = MinorVectorClass::Arithmetic;

    /**
     * Fase 3.5-A: la VPU ha informado addressesChecked, así que el comando
     * de memoria ya no puede terminar con un fault de traducción. Sólo
     * puede activarse en Accepted y antes de Completed.
     */
    bool addressesChecked = false;

    // Execute asocia con esta clave el comando, la reserva y la respuesta.
    std::optional<vector_engine::CommandKey> commandKey;

    // Execute lo captura una vez y puede liberarlo tras recibir accepted.
    std::optional<vector_engine::VectorCommand> command;

    // Execute recibe la reserva y la consume una sola vez al hacer dispatch.
    std::optional<vector_engine::GrantToken> grantToken;

    // Minor la conserva hasta procesar el retiro o la excepción.
    std::optional<vector_engine::VectorCompletion> completion;

    /** Indica si la admisión fue rechazada por la VPU.
     *  Se procesa como excepción arquitectónica en commit en orden de
     *  programa. */
    bool rejected = false;

    /** Motivo de rechazo de admisión devuelto por la VPU si rejected
     *  es true. */
    std::optional<vector_engine::RejectionReason> rejectionReason;

    /** Mensaje de excepción si el rechazo se originó en la CPU
     *  (por ejemplo, mstatus.VS=Off o FS=Off). */
    std::optional<std::string> cpuFaultMessage;

    // Una clave sin reserva no obliga a terminar el intento durante drain.
    bool
    mustComplete() const
    {
        return grantToken.has_value() ||
               phase == MinorVectorPhase::Dispatched ||
               phase == MinorVectorPhase::Accepted ||
               phase == MinorVectorPhase::Completed;
    }
};

/**
 * Seguimiento de un comando cuya instrucción ya se ha retirado, pero que
 * sigue en la VPU (retirada como CVA6 con Ara, fase 3.5).
 *
 * La aritmética y las slides se retiran al ser aceptadas; la memoria, al
 * recibir addressesChecked. La instrucción deja la cola de retirada y la
 * ventana, pero Minor conserva aquí su identidad hasta el completed, para:
 * - aplicar los fflags que llegan después, de forma asíncrona (N3);
 * - ordenar la memoria escalar posterior con la vectorial pendiente;
 * - esperar a los comandos pendientes en drain y en las instrucciones que
 *   sincronizan (lectura de fflags/fcsr, fence, no especulativas).
 * Execute es su propietario. CpuVectorInterface sigue validando el
 * protocolo del mismo CommandKey con su propio estado.
 */
struct MinorRetiredVectorCommand
{
    vector_engine::CommandKey commandKey;
    // Sólo para trazas: la instrucción ya no existe en la pipeline.
    InstSeqNum execSeqNum = 0;
    MinorVectorClass vectorClass = MinorVectorClass::Arithmetic;
};

} // namespace gem5::minor

#endif // __CPU_MINOR_VECTOR_STATE_HH__
