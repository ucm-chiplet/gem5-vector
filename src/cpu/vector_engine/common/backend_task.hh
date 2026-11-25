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

#ifndef __CPU_VECTOR_ENGINE_COMMON_BACKEND_TASK_HH__
#define __CPU_VECTOR_ENGINE_COMMON_BACKEND_TASK_HH__

#include <cstdint>
#include <optional>
#include <variant>

#include "cpu/vector_engine/common/fp_types.hh"
#include "cpu/vector_engine/common/operand_types.hh"
#include "cpu/vector_engine/common/unit_task.hh"
#include "cpu/vector_engine/common/vector_reg_ref.hh"
#include "cpu/vector_engine/interface/vector_command.hh"

namespace gem5::vector_engine
{

/**
 * AraSequencer la crea para que TaskDistributor reparta el trabajo aritmético.
 * Conserva el comando ya validado; task.unit debe ser Lanes.
 */
struct ArithmeticTask
{
    UnitTask task;
    VectorConfig config;
    ArithmeticCommand arithmetic;
    ByteRange destinationRange;
    // Redondeo ya elegido por quien crea la tarea; se conserva hasta calcular.
    // Este campo no habilita por sí solo las instrucciones FP desde CPU.
    std::optional<FpExecutionContext> fpContext = std::nullopt;
};

/**
 * AraSequencer la crea para que AraVLSU ejecute la carga o el store.
 * Conserva los metadatos de memoria del comando; task.unit debe ser Vlsu.
 */
struct MemoryTask
{
    UnitTask task;
    VectorConfig config;
    MemoryCommand memory;

    // AraVLSU usa este rango como destino de carga o fuente de store.
    // El desplazamiento es relativo al principio del grupo de registros.
    ByteRange dataRange;
    Addr pc = 0;
    RequestorID requestorId = Request::invldRequestorId;
    // El sequencer la cancela tras un fault de un comando anterior, pero
    // su tarea de máscara ya está en MaskUnit (fase 3.4-B): la VLSU no
    // accede a memoria ni al VRF; sólo recibe y descarta sus predicados
    // y termina con Cancelled.
    bool cancelled = false;
    // Fase 3.5-B: el comando está registrado en la disponibilidad por
    // palabras. La VLSU espera cada palabra antes de leerla (store) o de
    // escribirla (carga), y libera la de los elementos que no tocará.
    bool checkAvailability = false;
};

/**
 * AraSequencer la crea para que SlideUnit ejecute una slide de un elemento.
 * task.elements es el rango activo de destino [vstart, vl); destinationRange
 * son sus bytes. Las fuentes no reutilizan ese rango: SlideUnit las deriva
 * del desplazamiento; por ejemplo, up con vstart > 0 lee vs2[vstart-1].
 * task.unit debe ser Slide.
 */
struct SlideTask
{
    UnitTask task;
    VectorConfig config;
    SlideCommand slide;
    ByteRange destinationRange;
    // Fase 3.6-A: el comando está registrado en la disponibilidad por
    // palabras. SlideUnit lee cada palabra fuente cuando ningún comando
    // anterior tiene pendiente su escritura (RAW) y escribe cada palabra
    // destino cuando ninguno tiene pendiente su lectura ni su escritura
    // (WAR y WAW).
    bool checkAvailability = false;
};

/**
 * AraSequencer la crea, junto a la tarea de la unidad, para un comando
 * enmascarado (fase 3.2). MaskUnit lee los bits [vstart, vl) de v0 y envía
 * los bits de los elementos de cada palabra de destinationRange a quien la
 * escribe. task.key usa MaskTaskId dentro del mismo CommandKey; task.unit
 * es Mask. destination y destinationRange son el grupo y los bytes que
 * escribe la operación enmascarada, con EEW destinationEewBits.
 *
 * consumer indica quién usa los predicados: Lanes (aritmética, 3.2-A),
 * por la red a la cola de cada lane; Slide (3.2-B) o Vlsu (3.2-C), por un
 * canal directo, como la SLDU y la VLSU de Ara reciben la máscara de la
 * MASKU. En memoria, destination es el grupo de datos (destino de una
 * carga o fuente de un store).
 *
 * checkAvailability indica que el comando está registrado en la
 * disponibilidad por palabras: MaskUnit espera entonces cada palabra de v0
 * que escriba un comando anterior. Si no lo está, el scoreboard ya ha
 * esperado a los productores de v0 completos.
 */
struct MaskTask
{
    UnitTask task;
    VectorConfig config;
    VectorRegRef destination;
    ByteRange destinationRange;
    uint16_t destinationEewBits = 0;
    VectorUnitClass consumer = VectorUnitClass::Invalid;
    bool checkAvailability = false;
};

/**
 * Operación con la que un trabajo colectivo combina dos valores (fase
 * 3.6-C). Es una descripción semántica, no un opcode: cada familia RVV que
 * active un trabajo colectivo elige la suya. Las enteras (vredsum,
 * vredmin[u], vredmax[u], RVV 1.0, edición 20240411, Vector Single-Width
 * Integer Reduction Instructions) ya tienen su combinación. Las FP y las
 * de máscara (vcpop.m, vfirst.m) están representadas, pero la unidad las
 * rechaza hasta que su fase las active (hitos 4 y 5).
 */
enum class CollectiveOperation : uint8_t
{
    Invalid,
    IntegerSum,
    IntegerMin,
    IntegerMinUnsigned,
    IntegerMax,
    IntegerMaxUnsigned,
    FloatSum,
    FloatMin,
    FloatMax,
    MaskPopCount,
    MaskFirstIndex,
};

/**
 * Orden que la operación exige al combinar. Unordered admite cualquier
 * agrupación (árbol, anillo, dos niveles). Sequential exige el orden de
 * los elementos, como vfredosum.vs; en Ara se recorre elemento a elemento
 * (OSUM_REDUCTION) y no puede usar parciales por lane. Se representa para
 * no cerrar el contrato; la unidad aún no lo ejecuta.
 */
enum class CollectiveOrder : uint8_t
{
    Unordered,
    Sequential,
};

/**
 * Trabajo colectivo (fase 3.6-C): reúne los elementos activos [vstart, vl)
 * del grupo source en un valor, combinado con la semilla seed[0] si la
 * hay, y lo escribe en el elemento 0 de un grupo vectorial (reducciones,
 * vd[0]) o lo devuelve como resultado escalar (vcpop.m, vfirst.m, por la
 * ruta de la 3.2-D). Todos los elementos usan SEW (config.sewBits);
 * widening y EEW por operando llegarán con sus familias.
 *
 * AraSequencer la creará cuando un comando lo requiera; en la 3.6-C
 * ningún comando lo hace todavía. task.unit debe ser Collective.
 * checkAvailability tiene el mismo sentido que en las demás tareas: el
 * comando está registrado en la disponibilidad por palabras.
 */
struct CollectiveTask
{
    UnitTask task;
    VectorConfig config;
    CollectiveOperation operation = CollectiveOperation::Invalid;
    CollectiveOrder order = CollectiveOrder::Unordered;
    VectorRegRef source;
    // Grupo cuyo elemento 0 es la semilla (vs1 en las reducciones).
    std::optional<VectorRegRef> seed;
    // Elemento 0 de un grupo vectorial o registro escalar de la CPU.
    std::variant<VectorRegRef, ScalarDestination> destination;
    bool checkAvailability = false;
};

// La tarea de la unidad usa TaskId 0 y la de máscara este valor.
inline constexpr TaskId MaskTaskId = 1;

// AraSequencer crea una tarea para [vstart, vl) en la versión inicial.
// El rango comienza en firstElement * elementBytes(SEW) y ocupa
// elementCount * elementBytes(SEW) bytes. Si vstart >= vl, no crea tareas.

} // namespace gem5::vector_engine

#endif // __CPU_VECTOR_ENGINE_COMMON_BACKEND_TASK_HH__
