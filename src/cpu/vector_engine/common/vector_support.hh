// SPDX-License-Identifier: BSD-3-Clause

#ifndef __CPU_VECTOR_ENGINE_COMMON_VECTOR_SUPPORT_HH__
#define __CPU_VECTOR_ENGINE_COMMON_VECTOR_SUPPORT_HH__

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

#include "cpu/vector_engine/common/fp_types.hh"
#include "cpu/vector_engine/common/operation_traits.hh"
#include "cpu/vector_engine/common/unit_task.hh"
#include "cpu/vector_engine/common/vector_types.hh"

namespace gem5::vector_engine
{

struct ArithmeticCommand;
struct MemoryCommand;
struct SlideCommand;
struct VectorCommand;
enum class RejectionReason : uint8_t;

/**
 * Reúne las reglas para decidir si podemos ejecutar un comando. Primero se
 * revisan sus datos y después las capacidades implementadas y habilitadas.
 * La cola decide por separado si queda espacio: estar llena no convierte
 * un comando incorrecto en uno válido que sólo necesita esperar.
 */
class VectorSupport
{
  public:
    inline static constexpr auto elementWidths = IntegerElementWidths;

    static bool supportsElementWidth(uint16_t element_bits);
    static bool supportsElementBytes(uint32_t element_bytes);
    // Configuración RVV admitida, sin mirar la máscara: cada familia
    // decide en checkCommand si acepta vm=0 (fase 3.2).
    static bool supportsConfiguration(const VectorConfig &config);
    static bool supportsIntegerOperation(ArithmeticOperation operation,
                                         uint16_t sew_bits);
    static bool supportsFloatingPointOperation(ArithmeticOperation operation,
                                               uint16_t sew_bits);
    // Capacidades del backend: forma .vv/.vx, ancho y signo según la ficha.
    // Las operaciones FP sólo admiten dos fuentes vectoriales.
    static bool supportsArithmetic(const ArithmeticCommand &arithmetic,
                                   uint16_t sew_bits);
    static bool
    supportsExecution(const ArithmeticCommand &arithmetic, uint16_t sew_bits,
                      const std::optional<FpExecutionContext> &fp_context);
    static bool supportsMemory(const MemoryCommand &memory, uint16_t sew_bits);
    // Slides de un elemento .vx sin predicación en los anchos de su ficha.
    // El solapamiento de grupos se comprueba en checkStructure.
    static bool supportsSlide(const SlideCommand &slide, uint16_t sew_bits);
    /**
     * Elementos de vs2 que lee una slide de un elemento con destino activo
     * [vstart, vl), vstart < vl (RVV 1.0, edición 20240411, Vector Slide
     * Instructions): up lee vs2[i-1] para i en [max(vstart, 1), vl) y down
     * lee vs2[i+1] para i en [vstart, vl-1). El escalar no lee vs2. Puede
     * ser vacío (elementCount == 0), por ejemplo up con vl == 1. Lo usan
     * SlideUnit y el registro de disponibilidad (fase 3.6-A).
     */
    static ElementRange slideSourceElements(SlideOperation operation,
                                            uint32_t vstart, uint32_t vl);

    // Tamaño y máscara para anchos ejecutables por las unidades actuales.
    static uint32_t elementBytes(uint16_t element_bits);
    static uint64_t elementMask(uint16_t element_bits);

    /**
     * Indica si el ancho del elemento (SEW) y el tamaño del grupo (LMUL)
     * caben en el perfil de suma y memoria de ese ELEN. No comprueba la
     * habilitación de la configuración ni la ruta de decode de la CPU.
     */
    static bool inTargetProfile(uint16_t sew_bits, VectorLmul lmul,
                                uint16_t elen_bits = 64);
    /**
     * Número de registros contenedores de un LMUL representable. Los grupos
     * fraccionales usan un nombre completo aunque sólo accedan a una parte.
     * No comprueba alineación, límites arquitectónicos ni soporte activo.
     */
    static uint8_t groupRegisterCount(VectorLmul lmul);
    /**
     * Capacidad efectiva en bytes: LMUL * vlen_bytes, con aritmética de
     * 64 bits. LMUL debe ser representable y VLEN debe ser positivo.
     * Los módulos la comprueban además del tamaño físico del contenedor
     * para impedir que una tarea fraccional acceda a su tail.
     */
    static uint64_t groupBytes(uint32_t vlen_bytes, VectorLmul lmul);
    /**
     * Comprueba que el comando tiene identidad, configuración y operandos
     * coherentes antes de reservar espacio. Devuelve el motivo de rechazo
     * o nullopt si pasa esta revisión. No consulta si hay recursos libres.
     */
    static std::optional<RejectionReason>
    checkStructure(const VectorCommand &command);

    /**
     * Calcula cuántos elementos caben en el grupo de registros (VLMAX).
     * LMUL y SEW deben ser representables; el cálculo no comprueba si esta
     * combinación está implementada ni si se ha habilitado al configurar.
     */
    static uint64_t maxElements(uint32_t vlen_bytes, VectorLmul lmul,
                                uint16_t sew_bits);

    /**
     * Revisa además que los elementos quepan y que la operación esté
     * implementada y habilitada. Se llama incluso cuando la cola está llena.
     * Pasar esta revisión no reserva espacio. Desde CPU se admiten sólo
     * los anchos declarados en offloadWidths de cada ficha: FP32 para las
     * operaciones FP, más FP64 en vfmacc (fase 3.8), y 8/16/32/64 bits para
     * las enteras.
     */
    static std::optional<RejectionReason>
    checkCommand(const VectorCommand &command, uint32_t vlen_bytes,
                 const std::vector<VectorLmul> &supported_lmuls,
                 uint16_t elen_bits = 64);
};

} // namespace gem5::vector_engine

#endif // __CPU_VECTOR_ENGINE_COMMON_VECTOR_SUPPORT_HH__
