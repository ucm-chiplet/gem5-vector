// Copyright (c) 2026 Félix Garcia Narocki (UCM)
// SPDX-License-Identifier: BSD-3-Clause

#include "cpu/vector_engine/vpu/register_file/word_availability.hh"

#include <algorithm>
#include <limits>
#include <optional>
#include <variant>

#include "base/logging.hh"
#include "cpu/vector_engine/common/operation_traits.hh"
#include "cpu/vector_engine/common/vector_support.hh"

namespace gem5::vector_engine
{

WordAvailability::WordAvailability(const AddressMapper &mapper,
                                   LaneId lane_id)
    : mapper(mapper), laneId(lane_id)
{
    // La máscara de bytes de una palabra cabe en un entero de 64 bits.
    fatal_if(mapper.geometry().laneWordBytes >
                 std::numeric_limits<WordMask>::digits,
             "Word availability supports lane words of up to 64 bytes");
    fatal_if(laneId >= mapper.geometry().numLanes,
             "Word availability slice is outside the VRF geometry");
}

uint64_t
WordAvailability::wordIndex(const MappedVrfFragment &word) const
{
    panic_if(word.laneId != laneId,
             "Word availability received a word of another lane");
    return word.row * mapper.geometry().banksPerLane + word.bankId;
}

WordAvailability::WordMask
WordAvailability::maskOf(const MappedVrfFragment &word) const
{
    panic_if(word.wordByteEnable.size() != mapper.geometry().laneWordBytes,
             "Word availability received a malformed word mapping");
    WordMask mask = 0;
    for (std::size_t i = 0; i < word.wordByteEnable.size(); ++i) {
        if (word.wordByteEnable[i]) {
            mask |= WordMask{1} << i;
        }
    }
    return mask;
}

WordAvailability::WordMask
WordAvailability::rangeMaskOf(const MappedVrfFragment &word)
{
    const auto size = word.originalRange.size;
    panic_if(size == 0 || word.byteOffsetInWord + size >
                              std::numeric_limits<WordMask>::digits,
             "Word availability received a malformed word range");
    WordMask mask = size == std::numeric_limits<WordMask>::digits
                        ? ~WordMask{0}
                        : (WordMask{1} << size) - 1;
    return mask << word.byteOffsetInWord;
}

std::vector<WordAvailability::CommandState>::iterator
WordAvailability::find(CommandKey command)
{
    return std::find_if(
        commands.begin(), commands.end(),
        [&](const CommandState &state) { return state.command == command; });
}

std::vector<WordAvailability::CommandState>::const_iterator
WordAvailability::find(CommandKey command) const
{
    return std::find_if(
        commands.begin(), commands.end(),
        [&](const CommandState &state) { return state.command == command; });
}

std::vector<WordAvailability::CommandState>::const_iterator
WordAvailability::registered(CommandKey command) const
{
    const auto own = find(command);
    panic_if(own == commands.end(),
             "Availability query from an unregistered command");
    return own;
}

void
WordAvailability::open(CommandKey command)
{
    panic_if(!command.valid() || find(command) != commands.end(),
             "Invalid or duplicate word availability registration");
    commands.push_back(CommandState{command, {}, {}, {}, {}, {}});
}

void
WordAvailability::expectRead(CommandKey command,
                             const MappedVrfFragment &word,
                             const MappedVrfFragment &result)
{
    auto state = find(command);
    panic_if(state == commands.end(),
             "Expected read of an unregistered command");
    // Un grupo puede aparecer dos veces (vs1 == vs2): cada aparición es
    // una lectura más, con los mismos elementos y la misma palabra
    // resultado.
    auto &read = state->reads[wordIndex(word)];
    const auto result_word = wordIndex(result);
    panic_if(read.declared != 0 && read.resultWord != result_word,
             "Reads of one word map to different result words");
    read.bytes |= maskOf(word);
    ++read.declared;
    ++read.pending;
    read.resultWord = result_word;
}

void
WordAvailability::expectWrite(CommandKey command,
                              const MappedVrfFragment &word)
{
    auto state = find(command);
    panic_if(state == commands.end(),
             "Expected write of an unregistered command");
    auto &write = state->writes[wordIndex(word)];
    const auto mask = maskOf(word);
    write.expected |= mask;
    write.pending |= mask;
}

void
WordAvailability::expectMaskRead(CommandKey command,
                                 const MappedVrfFragment &word)
{
    auto state = find(command);
    panic_if(state == commands.end(),
             "Expected mask read of an unregistered command");
    auto &read = state->maskReads[wordIndex(word)];
    read.bytes |= maskOf(word);
    ++read.declared;
    ++read.pending;
}

void
WordAvailability::expectSlideRead(CommandKey command,
                                  const MappedVrfFragment &word)
{
    auto state = find(command);
    panic_if(state == commands.end(),
             "Expected slide read of an unregistered command");
    // SlideUnit lee cada palabra fuente una sola vez, aunque sus bytes
    // alimenten dos palabras destino.
    auto &read = state->slideReads[wordIndex(word)];
    panic_if(read.declared != 0, "Duplicate slide read of a VRF word");
    read.bytes |= maskOf(word);
    ++read.declared;
    ++read.pending;
}

void
WordAvailability::expectMemoryRead(CommandKey command,
                                   const MappedVrfFragment &word)
{
    auto state = find(command);
    panic_if(state == commands.end(),
             "Expected memory read of an unregistered command");
    auto &read = state->memoryReads[wordIndex(word)];
    const auto mask = maskOf(word);
    read.expected |= mask;
    read.pending |= mask;
}

void
WordAvailability::releaseMemory(CommandKey command,
                                const MappedVrfFragment &word)
{
    auto state = find(command);
    if (state == commands.end()) {
        return;
    }
    // Los bytes liberados deben estar declarados y pendientes en la tabla
    // del grupo de datos: escrituras de una carga o lecturas de un store.
    const auto index = wordIndex(word);
    const auto mask = rangeMaskOf(word);
    bool released = false;
    for (auto *table : {&state->writes, &state->memoryReads}) {
        const auto found = table->find(index);
        if (found == table->end()) {
            continue;
        }
        panic_if((found->second.pending & mask) != mask,
                 "Released memory bytes that are not pending");
        found->second.pending &= ~mask;
        released = true;
    }
    panic_if(!released, "Released memory bytes that were not declared");
}

void
WordAvailability::close(CommandKey command, bool discard)
{
    auto state = find(command);
    if (state == commands.end()) {
        // Comando sin palabras en esta slice ni registro (rango vacío).
        return;
    }
    if (discard) {
        // Memoria con fault o cancelada: lo pendiente ya no se publicará.
        commands.erase(state);
        return;
    }
    const auto any_pending = [](const ReadTable &table) {
        return std::any_of(table.begin(), table.end(), [](const auto &entry) {
            return entry.second.pending != 0;
        });
    };
    const bool reads_pending = any_pending(state->reads) ||
                               any_pending(state->maskReads) ||
                               any_pending(state->slideReads);
    const auto any_bytes = [](const WriteTable &table) {
        return std::any_of(table.begin(), table.end(), [](const auto &entry) {
            return entry.second.pending != 0;
        });
    };
    const bool writes_pending =
        any_bytes(state->writes) || any_bytes(state->memoryReads);
    panic_if(reads_pending || writes_pending,
             "Closing a command with unpublished VRF accesses");
    commands.erase(state);
}

bool
WordAvailability::readable(CommandKey command,
                           const MappedVrfFragment &word) const
{
    const auto own = registered(command);
    // Sólo los comandos registrados antes que el lector pueden bloquearlo.
    // Las escrituras del propio comando a la misma palabra van siempre
    // después de su lectura (mismo fragmento) o a palabras disjuntas.
    const auto index = wordIndex(word);
    const auto mask = maskOf(word);
    for (auto older = commands.begin(); older != own; ++older) {
        const auto found = older->writes.find(index);
        if (found != older->writes.end() &&
            (found->second.pending & mask) != 0) {
            return false;
        }
    }
    return true;
}

bool
WordAvailability::writable(CommandKey command,
                           const MappedVrfFragment &word) const
{
    const auto own = registered(command);
    const auto index = wordIndex(word);
    const auto mask = maskOf(word);
    for (auto older = commands.begin(); older != own; ++older) {
        // WAR: una lectura anterior de esos bytes aún no publicada, de un
        // operando de la lane, de la máscara que lee MaskUnit o de la
        // fuente de una slide (fase 3.6-A).
        for (const auto *table :
             {&older->reads, &older->maskReads, &older->slideReads}) {
            const auto read = table->find(index);
            if (read != table->end() && read->second.pending != 0 &&
                (read->second.bytes & mask) != 0) {
                return false;
            }
        }
        // WAR frente a un store anterior que aún no ha leído esos bytes.
        const auto memory = older->memoryReads.find(index);
        if (memory != older->memoryReads.end() &&
            (memory->second.pending & mask) != 0) {
            return false;
        }
        // WAW: una escritura joven sólo puede ofrecerse al LRF tras el
        // WriteAck de todos los escritores anteriores de esos bytes.
        const auto write = older->writes.find(index);
        if (write != older->writes.end() &&
            (write->second.pending & mask) != 0) {
            return false;
        }
    }
    return true;
}

bool
WordAvailability::resultsWritten(CommandKey command,
                                 const MappedVrfFragment &word) const
{
    const auto own = registered(command);
    const auto index = wordIndex(word);
    const auto mask = maskOf(word);
    for (auto older = commands.begin(); older != own; ++older) {
        const auto read = older->reads.find(index);
        if (read == older->reads.end() ||
            (read->second.bytes & mask) == 0) {
            continue;
        }
        // El lector anterior debe haber escrito ya su resultado de los
        // mismos elementos, como exige Ara antes de dejar leer al escritor.
        const auto result = older->writes.find(read->second.resultWord);
        if (result != older->writes.end() && result->second.pending != 0) {
            return false;
        }
    }
    return true;
}

void
WordAvailability::publishRead(const VrfAccessKey &key,
                              const MappedVrfFragment &word)
{
    auto state = find(key.task.command);
    if (state == commands.end()) {
        // Comando no registrado: su riesgo lo resuelve el secuenciador.
        return;
    }
    if (key.requester.kind == VrfRequesterKind::Vlsu) {
        // Lectura de un store (fase 3.5-B): cierra los bytes de su rango
        // en la palabra; otro bloque puede leer el resto.
        const auto found = state->memoryReads.find(wordIndex(word));
        const auto mask = rangeMaskOf(word);
        panic_if(found == state->memoryReads.end() ||
                     (found->second.pending & mask) != mask,
                 "Published a memory read that the command did not declare");
        panic_if(!readable(key.task.command, word),
                 "Published a read before an older VRF write completed");
        found->second.pending &= ~mask;
        return;
    }
    // MaskUnit lee v0 para la predicación y SlideUnit la fuente de una
    // slide; sus lecturas están en tablas propias, sin palabra resultado.
    ReadTable *table = &state->reads;
    if (key.requester.kind == VrfRequesterKind::Mask) {
        table = &state->maskReads;
    } else if (key.requester.kind == VrfRequesterKind::Slide) {
        table = &state->slideReads;
    }
    const auto found = table->find(wordIndex(word));
    const auto mask = maskOf(word);
    panic_if(found == table->end() || (mask & ~found->second.bytes) != 0 ||
                 found->second.pending == 0,
             "Published a read that the command did not declare");
    // La lane consulta antes de ofrecer el acceso. Revalidarlo aquí
    // detecta una lectura adelantada independientemente del solicitante.
    panic_if(!readable(key.task.command, word),
             "Published a read before an older VRF write completed");
    --found->second.pending;
}

void
WordAvailability::publishWrite(const VrfAccessKey &key,
                               const MappedVrfFragment &word)
{
    auto state = find(key.task.command);
    if (state == commands.end()) {
        return;
    }
    const auto found = state->writes.find(wordIndex(word));
    const auto mask = maskOf(word);
    panic_if(found == state->writes.end() ||
                 (mask & ~found->second.expected) != 0,
             "Published a write of bytes that the command did not declare");
    if (key.requester.kind == VrfRequesterKind::Vlsu) {
        // Escritura de una carga (fase 3.5-B): cierra los bytes de su
        // rango, también los inactivos que no habilita. Otro bloque puede
        // escribir el resto de la palabra; cada byte se cierra una vez.
        const auto range = rangeMaskOf(word);
        panic_if((found->second.pending & range) != range,
                 "Published duplicate VRF write bytes");
        panic_if(!writable(key.task.command, word),
                 "Published a write before older VRF accesses completed");
        found->second.pending &= ~range;
        return;
    }
    // Cada comando escribe cada palabra una sola vez (el perfil exige
    // max_bundle_bytes == lane_word_bytes), así que una segunda
    // publicación es un error del modelo.
    panic_if(found->second.pending == 0,
             "Published duplicate VRF write bytes");
    // Las esperas sólo apuntan hacia atrás y se liberan de forma monótona.
    // Una oferta elegible sigue siéndolo hasta el WriteAck; esta defensa
    // comprueba WAR y WAW, también con la política result de WAR.
    panic_if(!writable(key.task.command, word),
             "Published a write before older VRF accesses completed");
    // Cerrar todos los bytes declarados: los que una escritura
    // enmascarada no habilita conservan su valor anterior y ya no cambian
    // por este comando (fase 3.2).
    found->second.pending = 0;
}

namespace
{

/** Rango [vstart, vl) en bytes de un operando con su EEW. */
ByteRange
operandRange(const VectorConfig &config, uint16_t eew_bits)
{
    const uint64_t element_bytes = VectorSupport::elementBytes(eew_bits);
    const uint64_t offset = config.vstart * element_bytes;
    const uint64_t size = (config.vl - config.vstart) * element_bytes;
    panic_if(offset + size > std::numeric_limits<uint32_t>::max(),
             "Operand byte range is not representable");
    return ByteRange{static_cast<uint32_t>(offset),
                     static_cast<uint32_t>(size)};
}

} // anonymous namespace

ByteRange
maskRange(const VectorConfig &config)
{
    // Bits [vstart, vl) de v0, uno por elemento: bytes [vstart / 8,
    // ceil(vl / 8)). vl <= VLMAX <= VLEN bits, así que caben en v0.
    panic_if(config.vstart >= config.vl,
             "Mask byte range of an empty element range");
    const uint64_t first = config.vstart / 8;
    const uint64_t end = (config.vl + 7) / 8;
    panic_if(end > std::numeric_limits<uint32_t>::max(),
             "Mask byte range is not representable");
    return ByteRange{static_cast<uint32_t>(first),
                     static_cast<uint32_t>(end - first)};
}

namespace
{

/** Fase 3.5-B: bytes [vstart, vl) del grupo de datos y v0 si enmascara. */
void
openMemoryRanges(const VectorCommand &command, const MemoryCommand &memory,
                 const AddressMapper &mapper,
                 const std::vector<std::unique_ptr<WordAvailability>> &slices)
{
    const auto &config = command.config;
    const auto range = operandRange(config, memory.elementWidthBits);
    const bool load = memory.direction == MemoryDirection::Load;
    for (const auto &word :
         mapper.map(memory.dataReg, range, ByteEnable(range.size, 1))) {
        auto &slice = *slices.at(word.laneId);
        if (load) {
            slice.expectWrite(command.command, word);
        } else {
            slice.expectMemoryRead(command.command, word);
        }
    }
    if (config.masked) {
        const auto mask = maskRange(config);
        for (const auto &word :
             mapper.map(VectorRegRef{0, 1}, mask, ByteEnable(mask.size, 1))) {
            slices.at(word.laneId)->expectMaskRead(command.command, word);
        }
    }
}

/**
 * Fase 3.6-A: escrituras de [vstart, vl) de vd en la lane de cada palabra
 * destino, lecturas de los elementos fuente de vs2 en la lane de cada
 * palabra fuente y, si enmascara, las lecturas de v0 de MaskUnit. El
 * mapper da los mismos fragmentos que usa SlideUnit para sus accesos.
 */
void
openSlideRanges(const VectorCommand &command, const SlideCommand &slide,
                const AddressMapper &mapper,
                const std::vector<std::unique_ptr<WordAvailability>> &slices)
{
    const auto &config = command.config;
    const auto destination = operandRange(config, config.sewBits);
    for (const auto &word : mapper.map(slide.destination, destination,
                                       ByteEnable(destination.size, 1))) {
        slices.at(word.laneId)->expectWrite(command.command, word);
    }
    // vstart y vl caben en 32 bits: operandRange ya lo ha comprobado.
    const auto sources = VectorSupport::slideSourceElements(
        slide.operation, static_cast<uint32_t>(config.vstart),
        static_cast<uint32_t>(config.vl));
    if (sources.elementCount != 0) {
        const auto eb = VectorSupport::elementBytes(config.sewBits);
        const ByteRange range{sources.firstElement * eb,
                              sources.elementCount * eb};
        for (const auto &word : mapper.map(slide.vectorSource, range,
                                           ByteEnable(range.size, 1))) {
            slices.at(word.laneId)->expectSlideRead(command.command, word);
        }
    }
    if (config.masked) {
        const auto mask = maskRange(config);
        for (const auto &word :
             mapper.map(VectorRegRef{0, 1}, mask, ByteEnable(mask.size, 1))) {
            slices.at(word.laneId)->expectMaskRead(command.command, word);
        }
    }
}

} // anonymous namespace

void
openCommandRanges(const VectorCommand &command, const AddressMapper &mapper,
                  const std::vector<std::unique_ptr<WordAvailability>> &slices)
{
    const auto *memory = std::get_if<MemoryCommand>(&command.payload);
    const auto *slide = std::get_if<SlideCommand>(&command.payload);
    panic_if(!memory && !slide &&
                 !std::holds_alternative<ArithmeticCommand>(command.payload),
             "Only arithmetic, memory and slide commands register "
             "availability");
    for (const auto &slice : slices) {
        slice->open(command.command);
    }
    const auto &config = command.config;
    if (config.vstart >= config.vl) {
        return;
    }
    if (memory) {
        openMemoryRanges(command, *memory, mapper, slices);
        return;
    }
    if (slide) {
        openSlideRanges(command, *slide, mapper, slices);
        return;
    }
    const auto operands = describeOperands(command);

    // Palabras del destino, para asociar cada lectura con el resultado de
    // sus mismos elementos (política result de WAR).
    std::optional<VrfMapping> destination;
    for (const auto &operand : operands) {
        const auto *reg = std::get_if<VectorRegRef>(&operand.value);
        if (reg && (operand.access == OperandAccess::Write ||
                    operand.access == OperandAccess::ReadWrite)) {
            const auto range = operandRange(config, operand.eewBits);
            destination =
                mapper.map(*reg, range, ByteEnable(range.size, 1));
        }
    }
    panic_if(!destination, "Arithmetic command without a vector result");

    for (const auto &operand : operands) {
        const auto *reg = std::get_if<VectorRegRef>(&operand.value);
        if (!reg) {
            continue;
        }
        // La máscara (v0) tiene su propia disposición: un bit por elemento
        // y la lee MaskUnit, no la lane del destino (fase 3.2).
        if (operand.role == OperandRole::Predicate) {
            const auto range = maskRange(config);
            for (const auto &word :
                 mapper.map(*reg, range, ByteEnable(range.size, 1))) {
                slices.at(word.laneId)->expectMaskRead(command.command, word);
            }
            continue;
        }
        const auto range = operandRange(config, operand.eewBits);
        const bool reads = operand.access == OperandAccess::Read ||
                           operand.access == OperandAccess::ReadWrite;
        const bool writes = operand.access == OperandAccess::Write ||
                            operand.access == OperandAccess::ReadWrite;
        const auto words = mapper.map(*reg, range, ByteEnable(range.size, 1));
        // Con el mismo EEW, la palabra i de la fuente y la del destino
        // cubren los mismos elementos y están en la misma lane.
        panic_if(reads && words.size() != destination->size(),
                 "Source and destination cover different elements");
        for (std::size_t i = 0; i < words.size(); ++i) {
            const auto &word = words[i];
            auto &slice = *slices.at(word.laneId);
            if (reads) {
                const auto &result = (*destination)[i];
                panic_if(result.laneId != word.laneId ||
                             result.originalRange != word.originalRange,
                         "Source word and its result word do not match");
                slice.expectRead(command.command, word, result);
            }
            if (writes) {
                slice.expectWrite(command.command, word);
            }
        }
    }
}

void
closeCommandRanges(
    CommandKey command,
    const std::vector<std::unique_ptr<WordAvailability>> &slices, bool discard)
{
    for (const auto &slice : slices) {
        slice->close(command, discard);
    }
}

} // namespace gem5::vector_engine
