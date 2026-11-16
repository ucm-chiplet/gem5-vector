#ifndef __CPU_VECTOR_ENGINE_INTERFACE_VECTOR_COMMAND_HH__
#define __CPU_VECTOR_ENGINE_INTERFACE_VECTOR_COMMAND_HH__

#include <cstdint>
#include <optional>
#include <variant>

#include "base/types.hh"
#include "cpu/vector_engine/common/command_key.hh"
#include "cpu/vector_engine/common/fp_types.hh"
#include "cpu/vector_engine/common/vector_reg_ref.hh"
#include "cpu/vector_engine/common/vector_types.hh"
#include "mem/request.hh"

namespace gem5::vector_engine
{

// --------------------------------------------------------------------------
// Tipos de comandos aritméticos.
// --------------------------------------------------------------------------

/**
 * MinorCPU captura aquí el segundo operando que consumirán las lanes.
 * La alternativa distingue registro vectorial, valor escalar o inmediato,
 * sin duplicar esa información en otro campo. El inmediato queda reservado.
 */
using ArithmeticOperand = std::variant<VectorRegRef, RegVal, int64_t>;
using DestinationOperand = std::variant<VectorRegRef, RegIndex>;
/**
 * Operación y operandos que MinorCPU entrega a la VPU ya decodificados.
 * AraSequencer los copia a ArithmeticTask para TaskDistributor y las lanes.
 */
struct ArithmeticCommand
{
    ArithmeticOperation operation = ArithmeticOperation::Invalid;
    ElementWidthMode widthMode = ElementWidthMode::SameWidth;
    ElementSignedness signedness = ElementSignedness::NotApplicable;
    VectorRegRef destination;
    VectorRegRef vectorSource;
    ArithmeticOperand secondOperand;
};

inline bool
operator==(const ArithmeticCommand &lhs, const ArithmeticCommand &rhs)
{
    return lhs.operation == rhs.operation && lhs.widthMode == rhs.widthMode &&
           lhs.signedness == rhs.signedness &&
           lhs.destination == rhs.destination &&
           lhs.vectorSource == rhs.vectorSource &&
           lhs.secondOperand == rhs.secondOperand;
}

inline bool
operator!=(const ArithmeticCommand &lhs, const ArithmeticCommand &rhs)
{
    return !(lhs == rhs);
}

// --------------------------------------------------------------------------
// Formas de direccionamiento de memoria.
// --------------------------------------------------------------------------

/**
 * MinorCPU indica elementos consecutivos en memoria.
 * AraVLSU usa la base y el índice de elemento para obtener cada dirección.
 */
struct UnitStrideAddress
{
};

constexpr bool
operator==(const UnitStrideAddress &, const UnitStrideAddress &)
{
    return true;
}

constexpr bool
operator!=(const UnitStrideAddress &, const UnitStrideAddress &)
{
    return false;
}

/**
 * Separación en bytes entre elementos consecutivos, x[rs2] capturado por
 * CPU (RVV 1.0, edición 20240411, Vector Strided Instructions). Se trata
 * como entero con signo de XLEN bits: puede ser negativa o cero. El ancho
 * de los datos es MemoryCommand::elementWidthBits (EEW de la instrucción).
 * Preparado: admisión reconoce la variante, pero la rechaza hasta el
 * hito 4.
 */
struct StridedAddress
{
    RegVal stride = 0;
};

constexpr bool
operator==(const StridedAddress &lhs, const StridedAddress &rhs)
{
    return lhs.stride == rhs.stride;
}

constexpr bool
operator!=(const StridedAddress &lhs, const StridedAddress &rhs)
{
    return !(lhs == rhs);
}

/**
 * Registro de índices, su ancho y el orden de un acceso indexado (RVV 1.0,
 * edición 20240411, Vector Indexed Instructions). En RVV los datos usan
 * SEW/LMUL y los índices el EEW de la instrucción (indexEewBits), con
 * EMUL = (indexEewBits / SEW) * LMUL; por eso index tiene su propio grupo.
 * Los índices son desplazamientos en bytes sin signo; si indexEewBits
 * supera XLEN se truncan a XLEN. ordering distingue vluxei (Unordered) de
 * vloxei/vsoxei (Ordered).
 * Preparado: admisión rechaza la variante; AraVLSU no ejecuta accesos
 * indexados hasta el hito 5.
 */
struct IndexedAddress
{
    VectorRegRef index;
    MemoryOrdering ordering = MemoryOrdering::NotApplicable;
    uint16_t indexEewBits = 0;
};

constexpr bool
operator==(const IndexedAddress &lhs, const IndexedAddress &rhs)
{
    return lhs.index == rhs.index && lhs.ordering == rhs.ordering &&
           lhs.indexEewBits == rhs.indexEewBits;
}

constexpr bool
operator!=(const IndexedAddress &lhs, const IndexedAddress &rhs)
{
    return !(lhs == rhs);
}

/**
 * Forma de direccionamiento que MinorCPU incluye en MemoryCommand.
 * Admisión sólo admite UnitStrideAddress en la versión inicial.
 */
using MemoryAddressing =
    std::variant<UnitStrideAddress, StridedAddress, IndexedAddress>;

// --------------------------------------------------------------------------
// Comando de memoria.
// --------------------------------------------------------------------------

/**
 * Carga o store descrito por MinorCPU con base escalar ya capturada.
 * AraSequencer lo copia a MemoryTask; AraVLSU usa dataReg como destino de
 * las cargas o fuente de los stores.
 *
 * Esquema de la fase 3.1-D para las familias de los hitos 4 y 5:
 * - elementWidthBits es el EEW de los datos: el de la instrucción en
 *   unit-stride y strided, y SEW en indexed (allí el ancho codificado es
 *   el de los índices, en IndexedAddress::indexEewBits).
 * - fieldCount (NFIELDS, 1--8) describe los segmentados: el campo f usa el
 *   grupo que empieza en dataReg.firstReg + f * dataReg.regCount, y
 *   fieldCount * EMUL no puede superar 8 registros (RVV 1.0, Vector
 *   Load/Store Segment Instructions). Así un comando expresa varios grupos
 *   de destino sin campos nuevos. Admisión exige hoy fieldCount = 1.
 * - faultOnlyFirst describe vle*ff; admisión lo rechaza.
 */
struct MemoryCommand
{
    MemoryDirection direction = MemoryDirection::Invalid;
    VectorRegRef dataReg;
    Addr base = 0;
    MemoryAddressing addressing;
    uint16_t elementWidthBits = 0;
    uint8_t fieldCount = 0;
    bool faultOnlyFirst = false;
};

inline bool
operator==(const MemoryCommand &lhs, const MemoryCommand &rhs)
{
    return lhs.direction == rhs.direction && lhs.dataReg == rhs.dataReg &&
           lhs.base == rhs.base && lhs.addressing == rhs.addressing &&
           lhs.elementWidthBits == rhs.elementWidthBits &&
           lhs.fieldCount == rhs.fieldCount &&
           lhs.faultOnlyFirst == rhs.faultOnlyFirst;
}

inline bool
operator!=(const MemoryCommand &lhs, const MemoryCommand &rhs)
{
    return !(lhs == rhs);
}

// --------------------------------------------------------------------------
// Comando de slide.
// --------------------------------------------------------------------------

/**
 * Slide de un elemento (vslide1up.vx o vslide1down.vx) sin predicación.
 * vectorSource es vs2. scalar es x[rs1] leído una sola vez en CPU y
 * normalizado a SEW con ElementCodec::normalizeScalar: con XLEN < SEW se
 * extiende el signo y con XLEN > SEW se conservan los bits bajos. La VPU
 * sólo usa los SEW bits bajos y no vuelve a leer el registro escalar.
 */
struct SlideCommand
{
    SlideOperation operation = SlideOperation::Invalid;
    VectorRegRef destination;
    VectorRegRef vectorSource;
    RegVal scalar = 0;
};

inline bool
operator==(const SlideCommand &lhs, const SlideCommand &rhs)
{
    return lhs.operation == rhs.operation &&
           lhs.destination == rhs.destination &&
           lhs.vectorSource == rhs.vectorSource && lhs.scalar == rhs.scalar;
}

inline bool
operator!=(const SlideCommand &lhs, const SlideCommand &rhs)
{
    return !(lhs == rhs);
}

// --------------------------------------------------------------------------
// Contenido específico del comando.
// --------------------------------------------------------------------------

/**
 * MinorCPU selecciona una operación aritmética, de memoria o de slide.
 * AraSequencer usa la alternativa para crear la tarea de la unidad adecuada.
 */
using VectorCommandPayload =
    std::variant<ArithmeticCommand, MemoryCommand, SlideCommand>;

// --------------------------------------------------------------------------
// Descriptor compartido entre CPU y VPU.
// --------------------------------------------------------------------------

/**
 * Comando que MinorCPU construye con semántica y operandos ya capturados.
 * CpuVectorInterface lo entrega a admisión; CommandQueue lo conserva y
 * AraSequencer lo transforma en trabajo para las unidades.
 * Se mantiene inmutable durante los reintentos. La VPU no recupera una
 * StaticInst o DynInst a partir de este descriptor ni vuelve a decodificar.
 */
struct VectorCommand
{
    CommandKey command;
    Addr pc = 0;
    VectorConfig config;
    VectorCommandPayload payload;
    RequestorID requestorId = Request::invldRequestorId;
    // Redondeo que usaría un comando FP. Preparar este campo no permite
    // enviar todavía instrucciones FP desde CPU: se habilitarán en fase 6.
    std::optional<FpExecutionContext> fpContext;
};

inline bool
operator==(const VectorCommand &lhs, const VectorCommand &rhs)
{
    return lhs.command == rhs.command && lhs.pc == rhs.pc &&
           lhs.config == rhs.config && lhs.payload == rhs.payload &&
           lhs.requestorId == rhs.requestorId &&
           lhs.fpContext == rhs.fpContext;
}

inline bool
operator!=(const VectorCommand &lhs, const VectorCommand &rhs)
{
    return !(lhs == rhs);
}

} // namespace gem5::vector_engine

#endif // __CPU_VECTOR_ENGINE_INTERFACE_VECTOR_COMMAND_HH__
