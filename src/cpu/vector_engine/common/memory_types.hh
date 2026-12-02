// SPDX-License-Identifier: BSD-3-Clause

#ifndef __CPU_VECTOR_ENGINE_COMMON_MEMORY_TYPES_HH__
#define __CPU_VECTOR_ENGINE_COMMON_MEMORY_TYPES_HH__

#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

#include "cpu/vector_engine/common/vrf_types.hh"
#include "cpu/vector_engine/interface/vector_completion.hh"
#include "mem/request.hh"

namespace gem5::vector_engine
{

// AraVLSU asigna IDs crecientes por TaskKey y los conserva en cada retry.
// El valor reservado nunca identifica una petición emitida.
using RequestId = uint32_t;
inline constexpr RequestId InvalidRequestId =
    std::numeric_limits<RequestId>::max();

/**
 * Fronteras de memoria del contexto que limitan un bloque unit-stride.
 * El backend las obtiene del sistema y del proceso SE; la VLSU sólo recibe
 * estos valores y no accede a ThreadContext, MMU ni objetos de gem5.
 * Ambos tamaños son bytes y potencias de dos.
 */
struct MemoryBoundaries
{
    Addr lineBytes = 0;
    Addr pageBytes = 0;
    // Fase 4.0-B: un paquete físico no cruza un múltiplo de packetBytes.
    // Es la línea, o un múltiplo suyo hasta la página si el camino de
    // memoria acepta paquetes de varias líneas.
    Addr packetBytes = 0;

    bool
    valid() const
    {
        return lineBytes && !(lineBytes & (lineBytes - 1)) && pageBytes &&
               !(pageBytes & (pageBytes - 1)) && packetBytes &&
               !(packetBytes & (packetBytes - 1)) &&
               packetBytes >= lineBytes && packetBytes <= pageBytes;
    }
};

// Fase 4.0-B: identidad de una ráfaga dentro de su tarea.
using BurstId = uint32_t;
inline constexpr BurstId InvalidBurstId = std::numeric_limits<BurstId>::max();

/**
 * Bloque de elementos consecutivos de una carga o store unit-stride.
 *
 * Un bloque de varios elementos no cruza una línea de caché, una página ni
 * el final del espacio de direcciones del objetivo, de modo que el backend
 * lo traduce una vez y lo transporta en un solo paquete físico. Un elemento
 * que no cabe entero antes de una de esas fronteras viaja en un bloque de un
 * elemento, y el backend lo divide en los fragmentos físicos necesarios.
 * En ambos casos el backend devuelve una única respuesta con esta identidad.
 *
 * Fault: un bloque de varios elementos está en una sola página y en un solo
 * paquete, así que un fallo de traducción o de acceso afecta a todos sus
 * bytes y ninguno se ha escrito. El índice del fault es firstElement, que
 * pertenece a la parte que falla. Los bloques anteriores ya están cerrados.
 */
struct VectorMemoryRequest
{
    // La pareja incluye CommandKey, contexto, taskId y requestId.
    TaskKey taskKey;
    RequestId requestId = InvalidRequestId;
    MemoryDirection direction = MemoryDirection::Invalid;
    // Destino de carga o fuente de store; dataRange es relativo al grupo.
    VectorRegRef registerRef;
    ByteRange dataRange;
    // Índices del vector original; size = elementCount * elementBytes.
    // La lane que contiene los datos se obtiene por separado con el mapper.
    ElementRange elements;
    uint32_t elementBytes = 0;
    Addr virtualAddress = 0;
    uint32_t size = 0;
    // Vacío en carga; size bytes ya capturados del VRF en store.
    ByteBuffer storeData;
    // size entradas 0/1. Sin predicación, todas a uno; con ella (fase
    // 3.2-C), a cero los bytes de elementos inactivos. El bloque empieza y
    // acaba en un elemento activo, así que la primera y la última valen 1.
    ByteEnable byteEnable;
    // Metadatos originales de CPU; contextId viaja dentro de taskKey.
    Addr pc = 0;
    RequestorID requestorId = Request::invldRequestorId;
    // Fase 4.0-B: ráfaga del bloque, o InvalidBurstId si no pertenece a
    // ninguna. El primer bloque de la ráfaga se traduce con la MMU; los
    // demás están en la misma página y reutilizan su traducción.
    BurstId burstId = InvalidBurstId;
    bool burstFirst = false;
    // Fase 4.0-D2: store enviado con su primer beat, todavía sin dato
    // (storeData vacío); el dato llega después con supplyStoreData.
    bool deferredData = false;

    /**
     * Comprueba que el número de elementos coincide con los bytes pedidos
     * y con su posición en el grupo de registros. No comprueba la dirección
     * de memoria ni el contenido de los buffers; el backend comprueba
     * además que un bloque de varios elementos no cruce sus fronteras.
     */
    bool
    validBlockShape() const
    {
        // Multiplicar en 64 bits evita desbordar antes de comparar con size.
        return elements.valid() && elementBytes && dataRange.valid() &&
               uint64_t{elements.elementCount} * elementBytes == size &&
               dataRange.size == size &&
               uint64_t{elements.firstElement} * elementBytes ==
                   dataRange.offset;
    }
};

/**
 * Comprobación anticipada de las direcciones de una tarea (fase 4.0-A).
 * La VLSU la envía al aceptar una carga o un store unit-stride, como el
 * addrgen de Ara, que comprueba las páginas de la instrucción antes de
 * generar sus ráfagas. pages contiene un tramo virtual por página tocada,
 * en orden de elementos; ninguno cruza una página. La prueba traduce cada
 * tramo con la MMU, sin crear paquetes, y sólo informa de si todos
 * pasaron: no produce faults ni efectos. Un fault que la prueba detecte se
 * descarta; la tarea lo encontrará después en su bloque, en el elemento
 * exacto.
 */
struct AddressProbe
{
    TaskKey taskKey;
    MemoryDirection direction = MemoryDirection::Invalid;
    Addr pc = 0;
    RequestorID requestorId = Request::invldRequestorId;

    struct Page
    {
        Addr address = 0;
        uint32_t bytes = 0;
    };
    std::vector<Page> pages;
};

enum class MemoryResponseStatus : uint8_t
{
    LoadData,
    StoreAck,
    Fault,
    Cancelled,
};

/**
 * Única respuesta terminal de una petición aceptada, sin fragmentos en vuelo.
 * LoadData lleva los bytes del bloque y ningún fault; StoreAck sin datos ni
 * fault. Fault sólo lleva causa, dirección virtual del paquete o fragmento
 * que falla e índice firstElement del bloque. Cancelled (fase 3.4) cierra
 * sin efectos una petición más joven que otra que ha fallado: no se tradujo
 * ni envió ningún paquete suyo.
 * La respuesta de carga aún debe repartirse en writebacks al VRF.
 */
struct VectorMemoryResponse
{
    TaskKey taskKey;
    RequestId requestId = InvalidRequestId;
    MemoryResponseStatus status = MemoryResponseStatus::Fault;
    ByteBuffer data;
    std::optional<FaultInfo> fault;

    /**
     * Fase 4.0-B/C, entrega por beats (memory.beat_timing). Llegada del
     * dato de cada paquete de una carga: los bytes [offset, offset + size)
     * del bloque llegan repartidos uniformemente entre start (el primero)
     * y end (el último). Vacío: todo el dato está disponible al responder.
     */
    struct DataArrival
    {
        uint32_t offset = 0;
        uint32_t size = 0;
        Tick start = 0;
        Tick end = 0;
    };
    std::vector<DataArrival> arrivals;
};

/**
 * AraVLSU conserva aquí los datos y la identidad de memoria hasta recibir
 * todos los WriteAck de las palabras locales en que se reparte el bloque.
 * Los metadatos de destino se copian de la petición original conservada;
 * no se deducen de la respuesta ni se envían a la ALU.
 */
struct LoadData
{
    TaskKey taskKey;
    RequestId requestId = InvalidRequestId;
    VectorRegRef destinationReg;
    ElementRange elements;
    uint32_t elementBytes = 0;
    ByteRange destinationByteRange;
    ByteBuffer data;
};

} // namespace gem5::vector_engine

#endif // __CPU_VECTOR_ENGINE_COMMON_MEMORY_TYPES_HH__
