// Copyright (c) 2026 Félix Garcia Narocki (UCM)
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __CPU_VECTOR_ENGINE_VPU_REGISTER_FILE_WORD_AVAILABILITY_HH__
#define __CPU_VECTOR_ENGINE_VPU_REGISTER_FILE_WORD_AVAILABILITY_HH__

#include <cstdint>
#include <map>
#include <memory>
#include <vector>

#include "cpu/vector_engine/common/command_key.hh"
#include "cpu/vector_engine/common/vrf_types.hh"
#include "cpu/vector_engine/interface/vector_command.hh"
#include "cpu/vector_engine/vpu/register_file/address_mapper.hh"
#include "cpu/vector_engine/vpu/register_file/availability_directory.hh"

namespace gem5::vector_engine
{

/**
 * Disponibilidad por palabras de una slice del VRF (3.3-A, B y B2).
 *
 * Sustituye, para los comandos registrados, la espera RAW/WAR/WAW de todo el
 * comando anterior por la espera de cada palabra. Hay una instancia por
 * LRF y sólo conoce las palabras que ese LRF posee según el AddressMapper.
 *
 * Contrato:
 *
 * - Alta (open/expect*): al iniciar un comando, el secuenciador declara,
 *   en orden de inicio, los bytes de cada palabra que leerá y escribirá.
 *   El orden de alta es la antigüedad: un comando sólo espera a los
 *   registrados antes que él.
 * - Publicación (publish*): el LRF publica cada lectura cuando devuelve
 *   su respuesta y cada escritura cuando la confirma (WriteAck), antes de
 *   entregarlas al solicitante. Se asocian por VrfAccessKey, así que una
 *   respuesta tardía sólo puede actualizar su propio comando. Publicar
 *   bytes o lecturas que el comando no declaró es un error del modelo.
 *   Como publica el LRF y no el solicitante, el propietario de un acceso
 *   puede ser una lane, la VLSU, una slide o un productor futuro que no
 *   sea una lane (requisito de T1-T3 para 3.3).
 * - Consulta de lectura (readable, RAW): un lector puede pedir una
 *   palabra cuando ningún comando anterior tiene pendiente la escritura de
 *   los bytes que pide. Los bytes fuera del rango de un productor (tail,
 *   antes de vstart) no se declaran, así que nadie espera una escritura
 *   que no llegará.
 * - Consulta de escritura (writable, WAR y WAW): un escritor
 *   puede escribir una palabra cuando ningún comando anterior tiene
 *   pendiente una lectura ni una escritura de esos bytes. Se aplica antes
 *   de ofrecer el writeback, incluso con WAR conservador o política result.
 *   Así un lector intermedio captura la versión del escritor anterior
 *   antes de que otro más joven la sobrescriba, sin renombramiento.
 * - Política result (resultsWritten): la condición adicional de Ara para
 *   WAR. Un escritor sólo lee sus operandos de unos elementos cuando cada
 *   lector anterior de su palabra destino ha escrito ya su resultado de
 *   esos elementos. No sustituye la consulta writable del writeback.
 * - Baja (close): al cerrar el comando, cuando ya no le quedan lecturas
 *   ni escrituras pendientes en esta slice.
 *
 * La decisión se toma por palabra del VRF (decisión del 13 de noviembre
 * de 2026); la máscara de bytes sólo evita confundir dos escrituras
 * parciales de la misma palabra con una completa.
 *
 * Las lecturas se cuentan por acceso: un comando que lee dos veces la
 * misma palabra (vs1 == vs2, o el acumulador de vmacc sobre una fuente)
 * declara dos lecturas, y la palabra sólo queda libre para un escritor
 * cuando se han publicado las dos. El perfil exige max_bundle_bytes ==
 * lane_word_bytes, así que cada operando lee cada palabra una sola vez.
 *
 * Se registran los comandos aritméticos, desde la fase 3.5-B los de
 * memoria y, desde la 3.6-A y con range_slides, las slides. Los no
 * registrados se ignoran al publicar: el secuenciador resuelve sus
 * riesgos de forma conservadora, por comando completo.
 *
 * Memoria (fase 3.5-B). La VLSU accede por bloques y no cumple las dos
 * suposiciones anteriores: una palabra puede repartirse entre dos bloques
 * (un bloque empieza en un elemento, quizá a mitad de palabra) y los
 * elementos inactivos de una operación enmascarada pueden no tocarse
 * nunca. Por eso sus accesos se siguen por bytes:
 *
 * - Al iniciar se declaran todos los bytes de [vstart, vl) del grupo de
 *   datos: escrituras de una carga (expectWrite) o lecturas de un store
 *   (expectMemoryRead, en una tabla aparte). No se conocen aún los
 *   elementos activos, y declararlos más tarde dejaría pasar a un comando
 *   posterior que consultara antes.
 * - Cada acceso de la VLSU publica los bytes de su rango en la palabra
 *   (originalRange), también los inactivos que su byte enable no escribe.
 * - Los elementos que ningún bloque tocará (bloques sin activos o
 *   inactivos iniciales recortados) los libera la VLSU con releaseMemory.
 * - Un comando con fault o cancelado se da de baja descartando lo
 *   pendiente: los únicos que podrían esperarlo son posteriores, y ésos
 *   se cancelan (fase 3.4-B) sin leer ni escribir el VRF.
 *
 * Un lector de memoria (store) queda libre para un escritor posterior al
 * leer cada byte, como la máscara; la política result no lo considera.
 *
 * Slides (fase 3.6-A). SlideUnit lee cada palabra fuente de vs2 en la
 * lane que la posee y escribe cada palabra destino en la suya, quizá
 * otra: los bytes cruzan la red antes de la escritura. Las lecturas se
 * declaran en la slice de la lane fuente (expectSlideRead) y las
 * escrituras en la de la lane destino (expectWrite). No hace falta un
 * mensaje de disponibilidad entre lanes: el LRF destino publica la
 * escritura con su WriteAck, después de que los datos hayan viajado.
 * Una lectura de slide no tiene palabra resultado en su slice (su
 * destino puede estar en otra lane), así que queda libre para un
 * escritor posterior al leerse, con ambas políticas de liberación, como
 * la máscara y los stores. Es el límite de RVV y una desviación
 * documentada respecto al momento de Ara con la política result.
 *
 * Predicación (fase 3.2):
 *
 * - Las lecturas de v0 de un comando enmascarado las hace MaskUnit, desde
 *   la lane que posee cada palabra de v0, no la del destino. Se declaran
 *   aparte (expectMaskRead) y no tienen palabra resultado: un byte de v0
 *   controla elementos de varias palabras destino, quizá en otras lanes.
 *   Para WAR quedan libres al leerse con ambas políticas de liberación;
 *   resultsWritten no las considera. Es el límite de RVV y una desviación
 *   documentada respecto al momento de Ara con la política result.
 * - Una escritura enmascarada habilita sólo los bytes activos. Como cada
 *   comando escribe cada palabra una sola vez, publicarla cierra todos sus
 *   bytes declarados, también los inactivos: conservan su valor anterior,
 *   que ya es definitivo para este comando. Una palabra sin elementos
 *   activos se publica igual, con una escritura sin bytes habilitados.
 */
class WordAvailability
{
  public:
    WordAvailability(const AddressMapper &mapper, LaneId lane_id);

    WordAvailability(const WordAvailability &) = delete;
    WordAvailability &operator=(const WordAvailability &) = delete;

    /** Registra un comando como el más joven; no puede estar ya. */
    /** Propietario de los datos de esta slice (fase 3.7-B). */
    DataOwner
    owner() const
    {
        return DataOwner::lane(laneId);
    }

    void open(CommandKey command);
    /**
     * Declara una lectura de esos bytes de una palabra de esta slice.
     * result es la palabra del destino del comando con los mismos
     * elementos, que consulta la política result.
     */
    void expectRead(CommandKey command, const MappedVrfFragment &word,
                    const MappedVrfFragment &result);
    /** Declara bytes de una palabra de esta slice que el comando escribirá.
     */
    void expectWrite(CommandKey command, const MappedVrfFragment &word);
    /**
     * Declara la lectura de bytes de v0 de esta slice que hará MaskUnit
     * para un comando enmascarado. Sin palabra resultado: queda libre al
     * publicarse la lectura.
     */
    void expectMaskRead(CommandKey command, const MappedVrfFragment &word);
    /**
     * Declara la lectura de bytes de una palabra fuente que hará SlideUnit
     * (fase 3.6-A). Sin palabra resultado: queda libre al publicarse.
     */
    void expectSlideRead(CommandKey command, const MappedVrfFragment &word);
    /**
     * Declara la lectura de bytes de una palabra que hará la VLSU para un
     * store (fase 3.5-B). Se sigue por bytes, no por accesos.
     */
    void expectMemoryRead(CommandKey command, const MappedVrfFragment &word);
    /**
     * La VLSU no accederá nunca a esos bytes del grupo de datos de
     * command (elementos inactivos que ningún bloque cubre). Quedan libres
     * como si se hubieran leído o escrito.
     */
    void releaseMemory(CommandKey command, const MappedVrfFragment &word);
    /**
     * Da de baja un comando. Sin discard, no puede tener lecturas ni
     * escrituras pendientes. Con discard (memoria con fault o cancelada,
     * fase 3.5-B) se descartan.
     */
    void close(CommandKey command, bool discard = false);

    /**
     * Indica si command puede leer ya esos bytes de la palabra: ningún
     * comando registrado antes que él tiene pendiente su escritura. El
     * comando debe estar registrado. Recibe la palabra ya mapeada para que
     * una consulta repetida mientras se espera no vuelva al mapper.
     */
    bool readable(CommandKey command, const MappedVrfFragment &word) const;

    /**
     * Indica si command puede escribir ya esos bytes de la palabra:
     * ningún comando registrado antes que él tiene pendiente una lectura
     * ni una escritura de ellos.
     */
    bool writable(CommandKey command, const MappedVrfFragment &word) const;

    /**
     * Política result de WAR, como Ara: cada comando anterior que declaró
     * una lectura de esos bytes ya ha escrito su resultado de los mismos
     * elementos. word es la palabra que command va a escribir.
     */
    bool resultsWritten(CommandKey command,
                        const MappedVrfFragment &word) const;

    /**
     * El LRF devolvió la lectura de esos bytes de la palabra. Una lectura
     * de MaskUnit (requester Mask) se busca entre las de máscara y una de
     * SlideUnit (requester Slide), entre las de slide.
     */
    void publishRead(const VrfAccessKey &key, const MappedVrfFragment &word);
    /**
     * El LRF aplicó la escritura de esos bytes de la palabra. Cierra todos
     * los bytes que el comando declaró en ella, aunque la escritura sólo
     * habilitara los activos de una operación enmascarada.
     */
    void publishWrite(const VrfAccessKey &key,
                      const MappedVrfFragment &word);

    bool
    empty() const
    {
        return commands.empty();
    }

  private:
    // Un bit por byte de la palabra; laneWordBytes <= 64.
    using WordMask = uint64_t;

    /** Bytes del rango del fragmento en su palabra, habilitados o no. */
    static WordMask rangeMaskOf(const MappedVrfFragment &word);

    // Escrituras: una por palabra y comando, quizá parcial.
    struct WriteState
    {
        // Bytes declarados al registrar el comando.
        WordMask expected = 0;
        // Declarados y aún no publicados.
        WordMask pending = 0;
    };

    // Lecturas: se cuentan por acceso, porque un comando puede leer la
    // misma palabra con dos operandos.
    struct ReadState
    {
        WordMask bytes = 0;
        uint32_t declared = 0;
        uint32_t pending = 0;
        // Palabra del destino del comando con los mismos elementos.
        uint64_t resultWord = 0;
    };

    // Clave: índice local de palabra (fila * bancos + banco). Es único en
    // la slice y no depende de la política de mapeo.
    using WriteTable = std::map<uint64_t, WriteState>;
    using ReadTable = std::map<uint64_t, ReadState>;

    struct CommandState
    {
        CommandKey command;
        ReadTable reads;
        WriteTable writes;
        // Lecturas de v0 de MaskUnit; resultWord no se usa.
        ReadTable maskReads;
        // Lecturas de vs2 de SlideUnit (fase 3.6-A); resultWord no se usa.
        ReadTable slideReads;
        // Lecturas de la VLSU para un store, por bytes (fase 3.5-B).
        WriteTable memoryReads;
    };

    const AddressMapper &mapper;
    const LaneId laneId;
    // De más antiguo a más joven; el orden de alta es la antigüedad.
    std::vector<CommandState> commands;

    uint64_t wordIndex(const MappedVrfFragment &word) const;
    WordMask maskOf(const MappedVrfFragment &word) const;
    std::vector<CommandState>::iterator find(CommandKey command);
    std::vector<CommandState>::const_iterator find(CommandKey command) const;
    std::vector<CommandState>::const_iterator
    registered(CommandKey command) const;
};

/**
 * Registra en las slices del directorio, cada palabra en la de su
 * propietario (fase 3.7-B), las palabras que leerá y escribirá un comando
 * aritmético ya admitido: rango [vstart, vl) de cada grupo vectorial de
 * describeOperands, con su EEW. Cada lectura se asocia a la palabra del
 * destino con los mismos elementos; en las operaciones admitidas todos
 * los operandos tienen el mismo EEW, así que es la palabra con el mismo
 * desplazamiento en su grupo. Un rango vacío no registra nada.
 *
 * Un comando de memoria (fase 3.5-B) declara los bytes [vstart, vl) de su
 * grupo de datos con el EEW de la instrucción: escrituras en una carga y
 * lecturas de memoria en un store. Si está enmascarado, también las
 * lecturas de v0 de MaskUnit.
 *
 * Una slide (fase 3.6-A) declara la escritura de [vstart, vl) de vd y la
 * lectura de los elementos de vs2 que indica
 * VectorSupport::slideSourceElements, con SEW, cada una en la slice de
 * la lane que posee la palabra; y v0 si está enmascarada.
 */
void openCommandRanges(const VectorCommand &command,
                       const AddressMapper &mapper,
                       AvailabilityDirectory &directory);

/**
 * Bytes de v0 con los bits [vstart, vl) de la máscara, relativos a v0.
 * Lo usan el registro de lecturas y MaskUnit; el rango no puede ser vacío.
 */
ByteRange maskRange(const VectorConfig &config);

/** Da de baja el comando en todas las slices; discard como en close. */
void closeCommandRanges(CommandKey command, AvailabilityDirectory &directory,
                        bool discard = false);

} // namespace gem5::vector_engine

#endif // __CPU_VECTOR_ENGINE_VPU_REGISTER_FILE_WORD_AVAILABILITY_HH__
