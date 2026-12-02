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

#ifndef __CPU_VECTOR_ENGINE_COMMON_VPU_PARAMETERS_HH__
#define __CPU_VECTOR_ENGINE_COMMON_VPU_PARAMETERS_HH__

#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

#include "base/types.hh"
#include "cpu/vector_engine/common/interconnect_types.hh"
#include "cpu/vector_engine/common/operation_traits.hh"
#include "cpu/vector_engine/common/vrf_types.hh"

namespace gem5::vector_engine
{

/** Forma de repartir palabras entre lanes y bancos al construir la VPU. */
enum class MappingPolicyKind : uint8_t
{
    WordStriped
};

/**
 * Tiempo de una operación en una unidad, en ciclos del reloj de la VPU.
 * latency cuenta hasta entregar el resultado; initiationInterval, hasta
 * poder admitir el bundle siguiente en la misma unidad. Son parámetros del
 * modelo, no latencias verificadas de Ara.
 */
struct OperationTiming
{
    Cycles latency{1};
    Cycles initiationInterval{1};

    bool
    valid() const
    {
        return latency >= Cycles(1) && initiationInterval >= Cycles(1);
    }
};

/**
 * Recursos comunes de una clase de unidad (grupo de ALUs o FPU) en una lane.
 *
 * widthBytes son los bytes de cada bundle; se mantiene igual a la palabra
 * del VRF. capacity cuenta bundles aceptados sin resultado entregado, por
 * instancia de ALU o en el pipeline de suma/multiplicación de la FPU.
 * operandEntriesPerSource son las entradas de la cola de cada operando
 * (LHS, RHS y acumulador), que la lane llena con un flujo de lectura
 * propio por operando;
 * resultEntries son los resultados reservados hasta WriteAck. Una clase
 * ocupada no retiene los de la otra, como las colas de operandos y
 * resultados propias de cada unidad en Ara.
 */
struct ExecutionParameters
{
    uint32_t widthBytes = 0;
    uint32_t capacity = 1;
    uint32_t operandEntriesPerSource = 2;
    uint32_t resultEntries = 1;

    /** Exige capacidad y buffers positivos y la anchura de una palabra. */
    bool
    currentProfile(uint32_t word_bytes) const
    {
        return word_bytes && widthBytes == word_bytes && capacity &&
               operandEntriesPerSource && resultEntries;
    }
};

/**
 * ALU entera. Suma, multiplicación y mínimo son segmentados. División y resto
 * comparten un divisor no segmentado: ocupan la instancia hasta entregar
 * el resultado, de modo que su intervalo de iniciación es su latencia.
 * divideLatency se indexa por SEW: 8, 16, 32 y 64 bits.
 */
struct AluParameters
{
    ExecutionParameters unit;
    OperationTiming add;
    OperationTiming multiply;
    // vmin/vminu, segmentado como la suma pero con perfil propio.
    OperationTiming minimum;
    std::array<Cycles, 4> divideLatency{Cycles(1), Cycles(1), Cycles(1),
                                        Cycles(1)};

    bool
    currentProfile(uint32_t word_bytes) const
    {
        return unit.currentProfile(word_bytes) && add.valid() &&
               multiply.valid() && minimum.valid() &&
               std::all_of(divideLatency.begin(), divideLatency.end(),
                           [](Cycles c) { return c >= Cycles(1); });
    }
};

/**
 * FPU con dos subrecursos. Suma y multiplicación (incluida la suma binary16
 * interna) comparten un pipeline segmentado con unit.capacity entradas. La
 * división usa un divisor no segmentado con un bundle como máximo, de modo
 * que una división larga no bloquea el pipeline de suma/multiplicación.
 *
 * Con IntegerMultiplyUnit::Fpu (fase 3.1-C), vmul y vmacc entran en ese
 * mismo pipeline: ocupan sus entradas y su hueco de emisión, pero con la
 * latencia y el intervalo de integerMultiply. Así lo hace la VMFPU de Ara:
 * datapaths separados (simd_mul y fpnew) tras una única emisión en orden.
 */
struct FpuParameters
{
    ExecutionParameters unit;
    OperationTiming addMultiply;
    // FMA binary64 (fase 3.8): mismo pipeline, con su propia latencia.
    OperationTiming addMultiply64;
    OperationTiming integerMultiply;
    Cycles divideLatency{1};

    bool
    currentProfile(uint32_t word_bytes) const
    {
        return unit.currentProfile(word_bytes) && addMultiply.valid() &&
               addMultiply64.valid() && integerMultiply.valid() &&
               divideLatency >= Cycles(1);
    }
};

/**
 * Cómo reparte la lane sus contextos de fragmento (fase 3.3-A2 del hito 3).
 *
 * - Shared: un único conjunto de taskEntries contextos para todas las
 *   clases de unidad, que el distribuidor llena en orden de tarea. Es el
 *   comportamiento del hito 2.
 * - PerClass: un conjunto por clase (aluTaskEntries, fpuTaskEntries), y
 *   el distribuidor ordena por tarea dentro de cada clase. Se parece a las
 *   colas de instrucciones por unidad de Ara: una tarea larga de una clase
 *   no impide entrar a las de la otra.
 */
enum class LaneAdmission : uint8_t
{
    Shared,
    PerClass,
};

/**
 * Cuándo queda libre una palabra para un escritor con WAR por rangos
 * (fase 3.3-B del hito 3).
 *
 * - Read: cuando el lector anterior la ha leído. Es el límite que permite
 *   RVV y lo comprueba el writeback del escritor.
 * - Result: cuando el lector anterior ha escrito su propio resultado de
 *   esos elementos, y el escritor no lee sus operandos hasta entonces. Es
 *   el momento de Ara (operand_requester.sv), más tardío, para comparar
 *   tiempos con él.
 */
enum class WarRelease : uint8_t
{
    Read,
    Result,
};

/**
 * Espacio de una lane para tareas y sus unidades de cálculo.
 * Con admisión Shared, taskEntries son contextos compartidos por todas las
 * clases de unidad; con PerClass, cada clase tiene los suyos
 * (aluTaskEntries y fpuTaskEntries, ya resueltos por VectorEngine). Los
 * buffers de operandos y resultados pertenecen siempre a cada clase.
 * alusPerLane crea instancias de ALU independientes con los mismos
 * parámetros. integerMultiplyUnit elige la clase que ejecuta vmul y vmacc;
 * el distribuidor recibe el mismo valor para que la tarea y sus fragmentos
 * usen la misma clase. VectorEngine fija los tamaños antes de construir la
 * lane; ésta sólo los consulta durante la ejecución.
 */
struct LaneParameters
{
    uint32_t taskEntries = 1;
    LaneAdmission admission = LaneAdmission::Shared;
    uint32_t aluTaskEntries = 0;
    uint32_t fpuTaskEntries = 0;
    uint32_t maxBundleBytes = 0;
    uint32_t alusPerLane = 1;
    IntegerMultiplyUnit integerMultiplyUnit = IntegerMultiplyUnit::Alu;
    // Cola de predicados de la lane (fase 3.2): bits de v0 reservados o
    // recibidos y aún no consumidos por un fragmento enmascarado. Es común
    // a las dos clases de unidad; MaskUnit la llena en orden de tarea.
    uint32_t predicateEntries = 4;
    AluParameters alu;
    FpuParameters fpu;

    /** Contextos de fragmento de la lane, sumando las clases si PerClass. */
    uint64_t
    contextCount() const
    {
        if (admission == LaneAdmission::PerClass) {
            return uint64_t{aluTaskEntries} + fpuTaskEntries;
        }
        return taskEntries;
    }

    /** Comprueba que la lane se puede construir con los recursos actuales. */
    bool
    currentProfile(uint32_t word_bytes) const
    {
        bool contexts = taskEntries != 0;
        if (admission == LaneAdmission::PerClass) {
            contexts = aluTaskEntries != 0 && fpuTaskEntries != 0;
        }
        return contexts && maxBundleBytes == word_bytes && alusPerLane &&
               predicateEntries && alu.currentProfile(word_bytes) &&
               fpu.currentProfile(word_bytes);
    }
};

/** Cuántos accesos puede atender un banco y cuánto tarda en responder. */
struct BankParameters
{
    uint32_t readPorts = 0;
    uint32_t writePorts = 0;
    uint32_t readWritePorts = 1;
    uint32_t accessEntries = 1;
    Cycles latency{1};
    Cycles initiationInterval{1};

    /** Exige capacidad, tiempos positivos y servicio de lectura/escritura. */
    bool
    currentProfile() const
    {
        return (readPorts || readWritePorts) &&
               (writePorts || readWritePorts) && accessEntries &&
               latency >= Cycles(1) && initiationInterval >= Cycles(1);
    }
};

/**
 * Política del árbitro de cada banco del VRF (fase 3.3-C del hito 3).
 *
 * - RoundRobin: un turno rotatorio por banco y puerto entre todas las
 *   entradas del LRF. Es el árbitro del hito 2 y conserva sus tiempos.
 * - Priority: dos niveles, como operand_requester.sv de Ara. Los operandos
 *   y writebacks de ALU/FPU (nivel alto) se prueban antes que VLSU y slides
 *   (nivel bajo); dentro de cada nivel se rota por turno.
 */
enum class VrfArbitrationPolicy : uint8_t
{
    RoundRobin,
    Priority,
};

/**
 * Configuración del árbitro del VRF, común a todos los LRF.
 *
 * maxWait sólo actúa con Priority. Una petición de nivel bajo que lleva
 * maxWait ciclos VPU elegible sin concesión compite en el nivel alto hasta
 * obtenerla; así ninguna clase espera sin cota aunque la demanda de nivel
 * alto supere la capacidad del banco (pocos bancos, varias ALUs). Cero
 * desactiva ese ascenso: prioridad estricta, como Ara, cuyo progreso
 * depende de que su configuración deje huecos al nivel bajo.
 */
struct VrfArbitrationParameters
{
    VrfArbitrationPolicy policy = VrfArbitrationPolicy::RoundRobin;
    Cycles maxWait{64};
};

/**
 * Bloques de memoria unit-stride y entradas de la VLSU en cada LRF.
 * maxBlockBytes limita el buffer del único bloque activo; debe contener
 * elementos enteros de cada SEW habilitado. vrfInputsPerLane fija cuántos
 * accesos por palabra puede ofrecer a la vez la VLSU a cada LRF.
 */
struct VlsuParameters
{
    uint32_t maxBlockBytes = 64;
    uint32_t activeBlocks = 1;
    uint32_t vrfInputsPerLane = 1;
    // Predicados de palabras del VRF que la VLSU guarda para la memoria
    // enmascarada (fase 3.2-C). VectorEngine resuelve el cero al mínimo
    // que garantiza progreso: las palabras que puede abarcar un bloque.
    uint32_t predicateEntries = 0;
    // Instrucciones de memoria, cargas o stores, aceptadas a la vez (fases
    // 3.4-B y 3.4-C). Sus bloques se planifican en orden de programa y
    // comparten activeBlocks.
    uint32_t taskEntries = 1;
    // Optional, smaller unit-stride blocks for timing experiments.
    uint32_t loadBlockBytes = 0;
    uint32_t storeBlockBytes = 0;
    // Fase 4.0-A: comprobar al aceptar la tarea las páginas de un acceso
    // unit-stride y, si ninguna falla, informar enseguida al sequencer.
    bool earlyAddressCheck = false;
    // Fase 4.0-B: bytes como máximo de una ráfaga (tramo contiguo dentro de
    // una página que comparte traducción). Cero, sin ráfagas.
    uint32_t burstMaxBytes = 0;
    // Fase 4.0-D2: bytes de un beat del puerto (Ara: 4·N). Si no es cero,
    // un bloque de store se envía con su primer beat y su dato llega
    // después, como los beats W de AXI. Cero, el store espera a su dato.
    uint32_t storeBeatBytes = 0;
};

/**
 * Tamaño de dirección de la CPU y capacidades del backend de memoria.
 * maxOutstandingPackets son paquetes físicos enviados sin respuesta.
 * transactionEntries son bloques lógicos aceptados, de la traducción a la
 * respuesta terminal; VectorEngine lo iguala a los bloques activos de la
 * VLSU (fase 3.4-A).
 */
struct MemoryBackendParameters
{
    unsigned addressBits = 64;
    uint32_t maxOutstandingPackets = 1;
    uint32_t transactionEntries = 1;
    // Fase 4.0-B: tamaño de corte de los paquetes (cero, la línea) y
    // ráfagas con paquetes en vuelo a la vez (cero, sin límite).
    uint32_t packetBytes = 0;
    uint32_t maxOutstandingBursts = 0;
    // Fase 4.0-C: pagar el payloadDelay de cada respuesta de carga beat a
    // beat, en lugar de tener todo el dato al llegar la cabecera.
    bool beatTiming = false;
    // Fase 4.0-D2: copia de VlsuParameters::storeBeatBytes.
    uint32_t storeBeatBytes = 0;
};

/**
 * Red entre lanes: modelo elegido al construir, límites comunes y tiempo
 * de viaje tras el servicio, en ciclos de la VPU. La latencia no incluye
 * la espera por contención ni el servicio de ceil(bytes / ancho) ciclos.
 */
struct InterconnectParameters
{
    InterconnectModelKind model = InterconnectModelKind::Crossbar;
    InterconnectCapabilities capabilities;
    Cycles transitLatency{1};
};

/**
 * Recursos de SlideUnit en cada lane. vrfInputsPerLane son las entradas
 * persistentes que ofrece a cada LRF. sourceBuffersPerLane son palabras
 * fuente leídas cuyos bytes aún no se han copiado o aceptado en la red.
 * assemblyBuffersPerLane son palabras destino en construcción hasta su
 * WriteAck; incluyen la recepción reservada de sus paquetes. Se exigen al
 * menos dos para que una palabra fuente compartida por dos destinos
 * consecutivos de la misma lane pueda leerse.
 */
struct SlideParameters
{
    uint32_t vrfInputsPerLane = 1;
    uint32_t sourceBuffersPerLane = 1;
    uint32_t assemblyBuffersPerLane = 2;
    // Fase 4.0-D: pasos de la SLDU de Ara por fila destino y liberación del
    // ensamblado al conceder la escritura.
    bool rowSteps = false;
    bool releaseOnGrant = false;

    bool
    currentProfile() const
    {
        return vrfInputsPerLane && sourceBuffersPerLane &&
               assemblyBuffersPerLane >= 2;
    }
};

/**
 * Recursos de MaskUnit (fase 3.2), la unidad global que lee v0 y reparte
 * sus bits a las lanes, como la MASKU de Ara.
 *
 * - vrfInputsPerLane: entradas persistentes que ofrece a cada LRF para
 *   leer palabras de v0.
 * - taskEntries: tareas aceptadas a la vez; sólo la más antigua avanza,
 *   para que cada lane reciba los predicados en orden de tarea.
 * - v0BufferWords: palabras de v0 leídas o en lectura cuyos bits aún no
 *   se han enviado a todas sus lanes destino.
 */
struct MaskParameters
{
    uint32_t vrfInputsPerLane = 1;
    uint32_t taskEntries = 2;
    uint32_t v0BufferWords = 2;

    bool
    currentProfile() const
    {
        return vrfInputsPerLane && taskEntries && v0BufferWords;
    }
};

/**
 * Recursos de CollectiveUnit (fase 3.6-C), la unidad global de trabajos
 * colectivos, con un agente por lane.
 *
 * - vrfInputsPerLane: entradas persistentes que ofrece a cada LRF.
 * - sourceBuffersPerLane: palabras fuente leídas o en lectura cuyo valor
 *   aún no se ha combinado con el parcial de la lane.
 * - combineLatency: ciclos VPU que ocupa el combinador de una lane al
 *   combinar una palabra fuente o una contribución recibida.
 */
struct CollectiveParameters
{
    uint32_t vrfInputsPerLane = 1;
    uint32_t sourceBuffersPerLane = 2;
    uint32_t combineLatency = 1;

    bool
    currentProfile() const
    {
        return vrfInputsPerLane && sourceBuffersPerLane && combineLatency;
    }
};

/**
 * Configuración que VectorEngine conserva durante toda la simulación.
 * Cada módulo recibe su parte por referencia y no la modifica.
 */
struct VpuParameters
{
    VrfGeometry vrf;
    std::vector<VectorLmul> supportedLmuls;
    std::vector<uint16_t> supportedSews;
    uint32_t commandQueueEntries;
    uint32_t maxActiveCommands = 1;
    // Chaining por rangos (fase 3.3-A): un consumidor aritmético con RAW
    // sobre un productor aritmético inicia y espera cada palabra que lee.
    // Desactivado conserva las esperas por comando completo del hito 2.
    bool rangeChaining = false;
    // WAR por rangos (fase 3.3-B): un escritor aritmético que sobrescribe
    // una fuente de un lector aritmético anterior inicia y espera cada
    // palabra. warRelease fija cuándo queda libre: Read, cuando el lector
    // la ha leído (límite de RVV); Result, cuando el lector ha escrito su
    // resultado de esos elementos y antes de que el escritor lea sus
    // operandos (momento de Ara).
    bool rangeWar = false;
    WarRelease warRelease = WarRelease::Read;
    // WAW por rangos (3.3-B2): escritores aritméticos del mismo destino
    // inician solapados; cada writeback espera las escrituras y lecturas
    // anteriores de sus bytes. RAW y WAR conservan sus propias opciones.
    // Con cualquiera de las tres, cargas y stores también se registran y
    // la VLSU espera cada palabra (fase 3.5-B).
    bool rangeWaw = false;
    // Slides en la disponibilidad por palabras (fase 3.6-A): los riesgos
    // habilitados por las tres opciones anteriores se resuelven por palabra
    // también con slides. Requiere alguna de ellas.
    bool rangeSlides = false;
    // Memoria junto a aritmética y slides (fase 3.5-A): sustituye la
    // barrera de memoria por la de seguridad de fault. Lo que no es memoria
    // espera a que la memoria anterior tenga sus direcciones comprobadas.
    // Desactivado conserva la barrera y los tiempos del hito 2.
    bool memoryComputeOverlap = false;
    uint16_t elenBits = 64;
    LaneParameters lane;
    BankParameters bank;
    VrfArbitrationParameters vrfArbitration;
    VlsuParameters vlsu;
    MemoryBackendParameters memory;
    InterconnectParameters interconnect;
    SlideParameters slide;
    MaskParameters mask;
    CollectiveParameters collective;
    MappingPolicyKind mapping = MappingPolicyKind::WordStriped;
    // Grupos de lanes (fase 3.7-A): bloques contiguos del mismo tamaño,
    // como AraXL. Uno es la organización sin clusterizar. Varios sólo
    // describen la agrupación y separan las métricas de la red entre
    // tráfico dentro y fuera del grupo; los recursos siguen siendo comunes.
    uint32_t numClusters = 1;
};

} // namespace gem5::vector_engine

#endif // __CPU_VECTOR_ENGINE_COMMON_VPU_PARAMETERS_HH__
