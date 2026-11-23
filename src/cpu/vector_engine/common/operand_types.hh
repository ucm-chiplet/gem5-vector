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

#ifndef __CPU_VECTOR_ENGINE_COMMON_OPERAND_TYPES_HH__
#define __CPU_VECTOR_ENGINE_COMMON_OPERAND_TYPES_HH__

#include <variant>

#include "base/types.hh"
#include "cpu/vector_engine/common/vector_reg_ref.hh"
#include "cpu/vector_engine/common/vector_types.hh"

namespace gem5::vector_engine
{

/** Para qué usa la operación este dato: fuente, resultado, dirección, etc. */
enum class OperandRole : uint8_t
{
    Source,
    Destination,
    Accumulator,
    Predicate,
    Address,
};

/** Indica si la operación lee el dato, lo escribe o hace ambas cosas. */
enum class OperandAccess : uint8_t
{
    Read,
    Write,
    ReadWrite
};
/** Cómo interpretar los bits; las cargas/stores sólo los copian (RawBits). */
enum class ElementFormat : uint8_t
{
    RawBits,
    Integer,
    IeeeFloat,
    Mask
};

/** Copia de un valor escalar que la CPU ya leyó al crear el comando. */
struct CapturedScalar
{
    uint64_t bits = 0;
};

/**
 * Registro escalar donde guardar un resultado (preparado, sin productor).
 * Lo produce describeOperands para las operaciones que devuelvan un escalar
 * (hitos 4 y 5); el valor llega en ScalarResult.
 */
struct ScalarDestination
{
    RegIndex index = 0;
    ScalarRegisterClass registerClass = ScalarRegisterClass::Integer;
};

/**
 * Descripción de un dato leído o escrito, obtenida a partir del comando.
 * Es el esquema común de fuentes tipadas (fase 3.1-D): cada operando tiene
 * papel, acceso, formato, EEW y EMUL propios, de modo que una familia no
 * queda forzada a dos fuentes vectoriales del mismo tipo.
 *
 * - Grupos vectoriales: eewBits es el ancho del elemento y emul el tamaño
 *   del grupo. Hoy coinciden con SEW/LMUL; widening, narrowing y cargas
 *   indexadas tendrán EEW/EMUL distintos por operando (hitos 4 y 5).
 * - Acumulador (Accumulator/ReadWrite): vd leído y escrito (vmacc,
 *   vfmacc; activo desde la fase 3.1-B).
 * - Predicado (Predicate/Read, formato Mask): v0 con un bit por elemento,
 *   eewBits = 1 y un único registro (emul M1, ver RVV 1.0, Mask Register
 *   Layout). Se declara si el comando es enmascarado; la aritmética lo
 *   admite desde la fase 3.2-A (MaskUnit), las slides desde la 3.2-B y
 *   la memoria unit-stride desde la 3.2-C.
 * - Escalares capturados: sin grupo (emul Invalid); una dirección tampoco
 *   es un elemento vectorial (eewBits = 0).
 * - Destino escalar (ScalarDestination): preparado, sin productor.
 */
struct OperandDescriptor
{
    OperandRole role;
    OperandAccess access;
    ElementFormat format;
    uint16_t eewBits;
    VectorLmul emul;
    std::variant<VectorRegRef, CapturedScalar, ScalarDestination> value;
};

} // namespace gem5::vector_engine

#endif // __CPU_VECTOR_ENGINE_COMMON_OPERAND_TYPES_HH__
