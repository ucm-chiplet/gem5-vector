#ifndef __CPU_VECTOR_ENGINE_INTERFACE_VECTOR_COMPLETION_HH__
#define __CPU_VECTOR_ENGINE_INTERFACE_VECTOR_COMPLETION_HH__

#include <cstdint>
#include <optional>

#include "base/types.hh"
#include "cpu/vector_engine/common/command_key.hh"
#include "cpu/vector_engine/common/fp_types.hh"
#include "cpu/vector_engine/common/vector_types.hh"

namespace gem5::vector_engine
{

/**
 * Resultado que AraSequencer comunica a MinorCPU al cerrar un comando.
 * La versión inicial sólo emite Success o MemoryFault como respuesta normal.
 */
enum class CompletionStatus : uint8_t
{
    Success,
    MemoryFault,
    IllegalInstruction,
    InternalError,
    Cancelled,
};

/**
 * Resultado escalar de un comando VPU hacia MinorCPU (contrato de la fase
 * 3.1-D; preparado, sin productor). vsetvli se resuelve en CPU y no lo usa.
 *
 * Contrato previsto:
 * - Viaja en la única VectorCompletion del comando, identificada por su
 *   CommandKey; no hay mensajes escalares sueltos ni por fragmento.
 * - destination y registerClass repiten el registro que Minor decodificó;
 *   la VPU no los elige. value lleva XLEN bits (x) o FLEN bits ya
 *   NaN-boxed (f), listos para escribirse sin otra adaptación.
 * - Minor escribe el registro al retirar la instrucción, en el mismo punto
 *   seguro en que aplica fpFlags. Hasta entonces las instrucciones que leen
 *   ese registro esperan: una instrucción con resultado escalar no puede
 *   retirarse al ser aceptada (decisión del 13 de noviembre de 2026).
 * - Con fault o cancelación no hay resultado escalar.
 * CpuVectorInterface::completed rechaza todavía este campo hasta que una
 * operación lo produzca (hitos 4 y 5).
 */
struct ScalarResult
{
    RegIndex destination = 0;
    ScalarRegisterClass registerClass = ScalarRegisterClass::Integer;
    RegVal value = 0;
};

/**
 * Causa y posición del fallo que memoria comunica a AraVLSU.
 * AraSequencer las propaga en la finalización para que MinorCPU las procese.
 * En MemoryFault son obligatorios fault distinto de NoFault, address e índice.
 */
struct FaultInfo
{
    Fault fault = NoFault;
    std::optional<Addr> address;
    std::optional<uint32_t> elementIndex;
};

/**
 * AraSequencer la crea al terminar un comando aceptado por la VPU.
 * CpuVectorInterface la devuelve a MinorCPU, que retira o trata la excepción.
 * Success no lleva fault ni resultado escalar y deja finalVstart en cero.
 * MemoryFault exige causa, dirección virtual e índice del elemento;
 * finalVstart debe coincidir con ese índice y scalarResult queda ausente.
 * Los demás estados no son finalizaciones normales de la versión inicial.
 */
struct VectorCompletion
{
    CommandKey command;
    CompletionStatus status = CompletionStatus::InternalError;
    std::optional<ScalarResult> scalarResult;
    uint32_t finalVstart = 0;
    std::optional<FaultInfo> fault;
    // Reúne los indicadores FP de los elementos ejecutados. Minor los aplica
    // al retirar la instrucción, después de recibir esta notificación.
    FpExceptionFlags fpFlags = 0;
};

} // namespace gem5::vector_engine

#endif // __CPU_VECTOR_ENGINE_INTERFACE_VECTOR_COMPLETION_HH__
