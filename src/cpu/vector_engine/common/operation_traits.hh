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

#ifndef __CPU_VECTOR_ENGINE_COMMON_OPERATION_TRAITS_HH__
#define __CPU_VECTOR_ENGINE_COMMON_OPERATION_TRAITS_HH__

#include <array>
#include <vector>

#include "cpu/vector_engine/common/operand_types.hh"

namespace gem5::vector_engine
{

struct VectorCommand;

// Anchos enteros del backend, compartidos por la ALU y la memoria; no son
// la matriz objetivo SEW x LMUL ni una lista de rutas de decode comprobadas.
inline constexpr std::array<uint16_t, 4> IntegerElementWidths{8, 16, 32, 64};

/**
 * Indica qué tipo de unidad se encarga de una operación enviada por CPU.
 *
 * En OperationTraits es la clase semántica: IntegerAlu significa cálculo
 * entero sin contexto FP. La unidad física de la lane que ejecuta cada
 * fragmento la resuelve laneExecutionUnit(), que puede llevar la
 * multiplicación entera a la FPU sin cambiar su semántica.
 */
enum class ExecutionClass : uint8_t
{
    IntegerAlu,
    FloatingPoint,
    Memory,
    Slide
};

/**
 * Unidad de la lane que ejecuta la multiplicación entera, vmul y vmacc
 * (fase 3.1-C del hito 3).
 *
 * - Alu: en las ALU enteras, como en el hito 2. Es el valor por defecto.
 * - Fpu: en la FPU, con sus contextos, colas, créditos y grupo del árbitro.
 *   Es la organización de Ara, donde toda la familia [VMUL:VSMUL] usa el
 *   simd_mul de la VMFPU y comparte su emisión con el FP (vmfpu.sv).
 */
enum class IntegerMultiplyUnit : uint8_t
{
    Alu,
    Fpu,
};

/** Tabla de anchos de una ficha; un cero deja una posición sin usar. */
using OperationWidths = std::array<uint16_t, IntegerElementWidths.size()>;

/**
 * Ficha de lo que sabe hacer cada operación: unidad, tamaños y fuentes.
 *
 * widths enumera los anchos que el backend sabe calcular. offloadWidths es
 * el subconjunto que admisión acepta en un comando de CPU: así la suma
 * binary16 sigue siendo interna mientras binary32 se admite. Admitir un
 * ancho no garantiza que Minor sepa construir todas sus variantes.
 *
 * requiresSignedness indica si el comando debe elegir Signed o Unsigned
 * (división y resto) o dejar NotApplicable (el resto de operaciones).
 * destinationMayOverlapSource indica si el grupo destino puede coincidir
 * con el de una fuente vectorial. vslide1up lo prohíbe: RVV reserva esa
 * codificación. La unidad que lo admite debe conservar las fuentes que
 * todavía tenga que leer. La ficha no indica si la unidad está libre.
 *
 * readsDestination indica que la operación lee el valor previo de vd como
 * acumulador (vmacc, vfmacc). Entonces vd es a la vez fuente y destino:
 * describeOperands lo declara Accumulator/ReadWrite, el scoreboard lo
 * cuenta como lectura y la lane lo pide con un tercer flujo de lectura.
 */
struct OperationTraits
{
    ExecutionClass execution;
    ElementFormat format;
    OperationWidths widths;
    bool vectorVector;
    bool vectorScalar;
    bool requiresFpContext;
    bool requiresSignedness;
    bool mayMemoryFault;
    OperationWidths offloadWidths;
    bool destinationMayOverlapSource;
    bool readsDestination;

    /** Indica si esta operación admite elementos de ese número de bits. */
    bool supportsWidth(uint16_t bits) const;
    /** Indica si un comando de CPU con ese ancho puede admitirse. */
    bool offloadsWidth(uint16_t bits) const;
    /** Comprueba que el signo del comando corresponde a la operación. */
    bool acceptsSignedness(ElementSignedness signedness) const;
};

/**
 * Indica si la operación pertenece a la multiplicación entera que
 * IntegerMultiplyUnit puede reubicar: vmul y vmacc.
 */
bool isIntegerMultiply(ArithmeticOperation operation);

/**
 * Clase de unidad de la lane que ejecuta una operación aritmética ya
 * admitida: IntegerAlu o FloatingPoint. Parte de la clase de la ficha y
 * sólo cambia la multiplicación entera cuando placement es Fpu. El
 * distribuidor y la lane deben usar la misma placement para que la tarea
 * y sus fragmentos coincidan en la clase.
 */
ExecutionClass laneExecutionUnit(ArithmeticOperation operation,
                                 IntegerMultiplyUnit placement);

/** Busca la ficha de cálculo; devuelve nullptr si no conoce la operación.
 * La ficha es compartida y permanece válida durante toda la simulación. */
const OperationTraits *operationTraits(ArithmeticOperation operation);
/** Busca la ficha de carga/store; devuelve nullptr para otras direcciones.
 */
const OperationTraits *operationTraits(MemoryDirection direction);
/** Busca la ficha de una slide; devuelve nullptr si no la conoce. */
const OperationTraits *operationTraits(SlideOperation operation);

/**
 * Enumera qué lee y qué escribe un comando ya validado. Incluye el ancho
 * de cada elemento (EEW) y el tamaño de su grupo de registros (EMUL).
 * Si el comando es enmascarado, añade v0 como Predicate (formato Mask).
 * Los consumidores no deben suponer que todos los grupos usan SEW/LMUL.
 * La lista se construye a partir del comando y pertenece a quien la pide;
 * no se mantiene una segunda copia que haya que actualizar por separado.
 */
std::vector<OperandDescriptor> describeOperands(const VectorCommand &command);

} // namespace gem5::vector_engine

#endif // __CPU_VECTOR_ENGINE_COMMON_OPERATION_TRAITS_HH__
