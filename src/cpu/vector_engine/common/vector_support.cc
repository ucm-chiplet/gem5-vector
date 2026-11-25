// SPDX-License-Identifier: BSD-3-Clause

#include "cpu/vector_engine/common/vector_support.hh"

#include <algorithm>
#include <limits>

#include "base/logging.hh"
#include "cpu/vector_engine/common/element_codec.hh"
#include "cpu/vector_engine/interface/cpu_vector_interface.hh"

namespace gem5::vector_engine
{

bool
VectorSupport::supportsElementWidth(uint16_t element_bits)
{
    return std::find(elementWidths.begin(), elementWidths.end(),
                     element_bits) != elementWidths.end();
}

bool
VectorSupport::supportsElementBytes(uint32_t element_bytes)
{
    return std::any_of(
        elementWidths.begin(), elementWidths.end(),
        [element_bytes](uint16_t bits) { return bits / 8 == element_bytes; });
}

bool
VectorSupport::supportsConfiguration(const VectorConfig &config)
{
    return !config.illegalVtype && isValid(config.lmul) &&
           supportsElementWidth(config.sewBits);
}

bool
VectorSupport::supportsIntegerOperation(ArithmeticOperation operation,
                                        uint16_t sew_bits)
{
    const auto *traits = operationTraits(operation);
    return traits && traits->execution == ExecutionClass::IntegerAlu &&
           traits->supportsWidth(sew_bits);
}

bool
VectorSupport::supportsFloatingPointOperation(ArithmeticOperation operation,
                                              uint16_t sew_bits)
{
    const auto *traits = operationTraits(operation);
    return traits && traits->execution == ExecutionClass::FloatingPoint &&
           traits->supportsWidth(sew_bits);
}

bool
VectorSupport::supportsArithmetic(const ArithmeticCommand &arithmetic,
                                  uint16_t sew_bits)
{
    if (arithmetic.widthMode != ElementWidthMode::SameWidth) {
        return false;
    }
    const bool vector_source =
        std::holds_alternative<VectorRegRef>(arithmetic.secondOperand);
    const auto *traits = operationTraits(arithmetic.operation);
    // La ficha decide si el comando debe declarar el signo (división y
    // resto) o dejarlo como NotApplicable (el resto de operaciones).
    return traits && traits->supportsWidth(sew_bits) &&
           traits->acceptsSignedness(arithmetic.signedness) &&
           ((vector_source && traits->vectorVector) ||
            (std::holds_alternative<RegVal>(arithmetic.secondOperand) &&
             traits->vectorScalar));
}

bool
VectorSupport::supportsExecution(
    const ArithmeticCommand &arithmetic, uint16_t sew_bits,
    const std::optional<FpExecutionContext> &fp_context)
{
    if (!supportsArithmetic(arithmetic, sew_bits)) {
        return false;
    }
    if (supportsIntegerOperation(arithmetic.operation, sew_bits)) {
        return !fp_context;
    }
    return fp_context && isValid(fp_context->roundingMode);
}

bool
VectorSupport::supportsMemory(const MemoryCommand &memory, uint16_t sew_bits)
{
    // Sólo EEW=SEW: EMUL=LMUL y todos los rangos usan el mismo ancho.
    const auto *traits = operationTraits(memory.direction);
    return traits && traits->supportsWidth(sew_bits) &&
           std::holds_alternative<UnitStrideAddress>(memory.addressing) &&
           memory.elementWidthBits == sew_bits && memory.fieldCount == 1 &&
           !memory.faultOnlyFirst;
}

bool
VectorSupport::supportsSlide(const SlideCommand &slide, uint16_t sew_bits)
{
    const auto *traits = operationTraits(slide.operation);
    return traits && traits->execution == ExecutionClass::Slide &&
           traits->vectorScalar && traits->supportsWidth(sew_bits);
}

ElementRange
VectorSupport::slideSourceElements(SlideOperation operation, uint32_t vstart,
                                   uint32_t vl)
{
    panic_if(vstart >= vl, "Slide source range of an empty element range");
    // Down: vs2[vstart+1 .. vl-1]. vl <= VLMAX, así que no sale del grupo.
    uint32_t first = vstart + 1;
    uint32_t end = vl;
    if (operation == SlideOperation::Slide1Up) {
        // Up: vs2[max(vstart, 1)-1 .. vl-2]; el destino 0 es el escalar.
        first = std::max<uint32_t>(vstart, 1) - 1;
        end = vl - 1;
    } else {
        panic_if(operation != SlideOperation::Slide1Down,
                 "Source range of an unknown slide operation");
    }
    if (end <= first) {
        return ElementRange{first, 0};
    }
    return ElementRange{first, end - first};
}

uint32_t
VectorSupport::elementBytes(uint16_t element_bits)
{
    panic_if(!supportsElementWidth(element_bits),
             "Unsupported vector element width");
    return element_bits / 8;
}

uint64_t
VectorSupport::elementMask(uint16_t element_bits)
{
    panic_if(!supportsElementWidth(element_bits),
             "Unsupported vector element width");
    return ElementCodec::mask(element_bits);
}

bool
VectorSupport::inTargetProfile(uint16_t sew_bits, VectorLmul lmul,
                               uint16_t elen_bits)
{
    if (!ElementCodec::validWidth(sew_bits) || !isValid(lmul) ||
        !ElementCodec::validWidth(elen_bits) || sew_bits > elen_bits) {
        return false;
    }
    const int exponent = static_cast<int>(lmul);
    if (exponent >= 0) {
        return true;
    }
    // Con un grupo fraccional, reducir también el máximo ancho admitido.
    return sew_bits <= (elen_bits >> -exponent);
}

uint8_t
VectorSupport::groupRegisterCount(VectorLmul lmul)
{
    panic_if(!isValid(lmul), "Invalid LMUL for a register group");
    if (lmul > VectorLmul::M1) {
        return 1U << static_cast<int>(lmul);
    }
    return 1;
}

uint64_t
VectorSupport::groupBytes(uint32_t vlen_bytes, VectorLmul lmul)
{
    panic_if(!vlen_bytes || !isValid(lmul),
             "Invalid VLEN or LMUL for an effective register group");
    const int exponent = static_cast<int>(lmul);
    if (exponent >= 0) {
        return uint64_t{vlen_bytes} << exponent;
    }
    return uint64_t{vlen_bytes} >> -exponent;
}

std::optional<RejectionReason>
VectorSupport::checkStructure(const VectorCommand &command)
{
    // Sin identidad o configuración coherente no podemos seguir el comando.
    if (!command.command.valid()) {
        return RejectionReason::InvalidIdentity;
    }
    const auto &config = command.config;
    if (config.illegalVtype || !isValid(config.lmul) ||
        !ElementCodec::validWidth(config.sewBits) ||
        config.vl > std::numeric_limits<uint32_t>::max() ||
        config.vstart > std::numeric_limits<uint32_t>::max()) {
        return RejectionReason::InvalidVectorConfig;
    }
    if (command.payload.valueless_by_exception() ||
        command.requestorId == Request::invldRequestorId) {
        return RejectionReason::InvalidPayload;
    }
    // Un grupo fraccional sigue usando un nombre de registro. Los grupos
    // mayores que m1 ocupan 2, 4 u 8 registros consecutivos.
    const auto expected_regs = groupRegisterCount(config.lmul);
    const auto check_reg = [&](const VectorRegRef &reg) {
        return reg.naturallyAligned() && reg.regCount == expected_regs;
    };
    if (const auto *arithmetic =
            std::get_if<ArithmeticCommand>(&command.payload)) {
        // Las operaciones con anchos distintos tendrían otras reglas de
        // grupos. Rechazarlas antes de aplicar las del perfil actual.
        if (arithmetic->widthMode != ElementWidthMode::SameWidth) {
            return RejectionReason::UnsupportedOperation;
        }
        // Un signo que no corresponde a la operación conocida es un
        // descriptor mal formado, no una combinación pendiente de soporte.
        if (const auto *traits = operationTraits(arithmetic->operation);
            traits && !traits->acceptsSignedness(arithmetic->signedness)) {
            return RejectionReason::InvalidPayload;
        }
        if (!check_reg(arithmetic->destination) ||
            !check_reg(arithmetic->vectorSource)) {
            return RejectionReason::InvalidRegisterGroup;
        }
        // RVV 1.0 (edición 20240411, Vector Masking): el destino de una
        // instrucción enmascarada no puede solapar v0 salvo que escriba
        // una máscara o el escalar de una reducción; la codificación está
        // reservada. Ninguna operación admitida escribe una máscara, así
        // que un grupo destino que empieza en v0 se rechaza y Minor eleva
        // una instrucción ilegal. Los grupos están alineados: sólo el que
        // empieza en v0 lo contiene.
        if (config.masked && arithmetic->destination.firstReg == 0) {
            return RejectionReason::InvalidRegisterGroup;
        }
        if (const auto *reg =
                std::get_if<VectorRegRef>(&arithmetic->secondOperand);
            reg && !check_reg(*reg)) {
            return RejectionReason::InvalidRegisterGroup;
        }
        if (arithmetic->secondOperand.valueless_by_exception() ||
            arithmetic->operation == ArithmeticOperation::Invalid) {
            return RejectionReason::InvalidPayload;
        }
    } else if (const auto *slide =
                   std::get_if<SlideCommand>(&command.payload)) {
        const auto *traits = operationTraits(slide->operation);
        if (!traits) {
            return RejectionReason::InvalidPayload;
        }
        if (!check_reg(slide->destination) ||
            !check_reg(slide->vectorSource)) {
            return RejectionReason::InvalidRegisterGroup;
        }
        // Con el mismo LMUL y grupos alineados, dos grupos coinciden o son
        // disjuntos. RVV reserva vslide1up con vd solapando vs2; no se
        // ejecuta una codificación reservada. vslide1down sí lo admite.
        if (!traits->destinationMayOverlapSource &&
            slide->destination.firstReg == slide->vectorSource.firstReg) {
            return RejectionReason::InvalidRegisterGroup;
        }
        // Misma regla de Vector Masking que en la aritmética: el destino
        // de una slide enmascarada no puede solapar v0.
        if (config.masked && slide->destination.firstReg == 0) {
            return RejectionReason::InvalidRegisterGroup;
        }
    } else {
        const auto &memory = std::get<MemoryCommand>(command.payload);
        // Primero revisar que los campos tienen sentido; después comprobar
        // que pertenecen al perfil de memoria que sabemos ejecutar.
        if (!operationTraits(memory.direction) ||
            memory.addressing.valueless_by_exception() ||
            !ElementCodec::validWidth(memory.elementWidthBits) ||
            memory.fieldCount == 0 || memory.fieldCount > 8) {
            return RejectionReason::InvalidPayload;
        }
        if (memory.elementWidthBits != config.sewBits ||
            memory.fieldCount != 1) {
            return RejectionReason::UnsupportedConfiguration;
        }
        if (!check_reg(memory.dataReg)) {
            return RejectionReason::InvalidRegisterGroup;
        }
        // Vector Masking: una carga enmascarada no puede escribir en v0.
        // Un store no tiene destino vectorial: puede guardar v0.
        if (config.masked && memory.direction == MemoryDirection::Load &&
            memory.dataReg.firstReg == 0) {
            return RejectionReason::InvalidRegisterGroup;
        }
    }
    return std::nullopt;
}

uint64_t
VectorSupport::maxElements(uint32_t vlen_bytes, VectorLmul lmul,
                           uint16_t sew_bits)
{
    panic_if(!isValid(lmul) || !ElementCodec::validWidth(sew_bits),
             "Invalid vector configuration for VLMAX");
    // Contar sólo elementos completos dentro de la capacidad efectiva.
    return groupBytes(vlen_bytes, lmul) / ElementCodec::bytes(sew_bits);
}

std::optional<RejectionReason>
VectorSupport::checkCommand(const VectorCommand &command, uint32_t vlen_bytes,
                            const std::vector<VectorLmul> &supported_lmuls,
                            uint16_t elen_bits)
{
    // Mantener el orden: datos coherentes, espacio en registros y soporte.
    // Así el motivo de rechazo no depende de la ocupación de la cola.
    if (const auto reason = checkStructure(command)) {
        return reason;
    }
    const auto &config = command.config;
    if (config.vl > maxElements(vlen_bytes, config.lmul, config.sewBits)) {
        return RejectionReason::InvalidVectorConfig;
    }
    if (!supportsConfiguration(config) ||
        !inTargetProfile(config.sewBits, config.lmul, elen_bits) ||
        std::find(supported_lmuls.begin(), supported_lmuls.end(),
                  config.lmul) == supported_lmuls.end()) {
        return RejectionReason::UnsupportedConfiguration;
    }

    // Rango vacío admisible: el sequencer completa sin emitir tareas.
    if (const auto *arithmetic =
            std::get_if<ArithmeticCommand>(&command.payload)) {
        const auto *traits = operationTraits(arithmetic->operation);
        // Sólo los anchos de offloadWidths se admiten desde CPU: la suma
        // binary16 interna no habilita FP16 aunque la FPU sepa calcularla.
        if (!traits || !traits->offloadsWidth(config.sewBits) ||
            !supportsExecution(*arithmetic, config.sewBits,
                               command.fpContext)) {
            return RejectionReason::UnsupportedOperation;
        }
    } else if (const auto *memory =
                   std::get_if<MemoryCommand>(&command.payload)) {
        // La memoria enmascarada se admite desde la fase 3.2-C: la VLSU sólo
        // accede a memoria y al VRF para los elementos activos.
        if (command.fpContext || !supportsMemory(*memory, config.sewBits)) {
            return RejectionReason::UnsupportedConfiguration;
        }
    } else if (const auto *slide =
                   std::get_if<SlideCommand>(&command.payload)) {
        // Las slides enmascaradas se admiten desde la fase 3.2-B: SlideUnit
        // recibe de MaskUnit los bits de cada palabra destino.
        const auto *traits = operationTraits(slide->operation);
        if (command.fpContext || !traits ||
            !traits->offloadsWidth(config.sewBits) ||
            !supportsSlide(*slide, config.sewBits)) {
            return RejectionReason::UnsupportedOperation;
        }
    } else {
        return RejectionReason::InvalidPayload;
    }
    return std::nullopt;
}

} // namespace gem5::vector_engine
