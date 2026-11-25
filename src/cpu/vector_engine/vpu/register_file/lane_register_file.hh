// SPDX-License-Identifier: BSD-3-Clause

#ifndef __CPU_VECTOR_ENGINE_VPU_REGISTER_FILE_LANE_REGISTER_FILE_HH__
#define __CPU_VECTOR_ENGINE_VPU_REGISTER_FILE_LANE_REGISTER_FILE_HH__

#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include "cpu/vector_engine/common/module_stats.hh"
#include "cpu/vector_engine/vpu/register_file/vector_reg_bank.hh"
#include "cpu/vector_engine/vpu/register_file/vrf_arbiter_policy.hh"
#include "cpu/vector_engine/vpu/register_file/word_availability.hh"

namespace gem5::vector_engine
{

/**
 * Slice local del VRF. Cada banco arbitra por ciclo entre puertos de entrada
 * persistentes. Los emisores poseen las peticiones no concedidas; el LRF
 * sólo conserva correlación y recepción de accesos aceptados. Sus entradas
 * de retorno y las del banco representan los mismos accesos, no dos colas.
 *
 * Los puertos se enlazan durante construcción y sus índices son estables.
 * VrfArbiterPolicy fija en qué orden prueba cada banco/puerto físico a sus
 * candidatos (fase 3.3-C): round-robin entre todas las entradas, como en el
 * hito 2, o dos niveles de prioridad con ascenso por espera. Ninguna
 * política adelanta un conflicto a otro candidato anterior según (ciclo de
 * elegibilidad, índice de entrada). Las respuestas conservan VrfAccessKey y
 * pueden llegar en distinto orden entre bancos.
 *
 * Con chaining por rangos (fase 3.3), el LRF publica en su
 * WordAvailability cada lectura al devolverla y cada escritura al
 * confirmarla, antes de entregar la respuesta al solicitante. No retiene
 * peticiones: quien pide comprueba la disponibilidad antes de publicar.
 *
 * Receptores, productores y mapper sobreviven al módulo hasta isIdle().
 * Antes de conceder existe recepción reservada en el emisor, LRF y banco.
 */
class LaneRegisterFile
{
  public:
    using ReadSender = std::function<void(const ReadResponse &)>;
    using WriteAckSender = std::function<void(const WriteAck &)>;
    struct ResponsePort
    {
        ReadSender sendRead;
        WriteAckSender sendWriteAck;
    };

    LaneRegisterFile(ClockedObject &owner, const AddressMapper &mapper,
                     const BankParameters &parameters,
                     const VrfArbitrationParameters &arbitration,
                     LaneId lane_id, ResponsePort lane_responses,
                     ResponsePort vlsu_responses, ResponsePort slide_responses,
                     ResponsePort mask_responses,
                     ResponsePort collective_responses);
    ~LaneRegisterFile();
    LaneRegisterFile(const LaneRegisterFile &) = delete;
    LaneRegisterFile &operator=(const LaneRegisterFile &) = delete;

    // Sólo construcción; no se pueden cambiar entradas durante ejecución.
    // El puerto debe traer su grupo de peticionario.
    void bindRequestPort(VrfRequestPort port);
    // Sólo construcción: activa la publicación de accesos completados. La
    // slice debe sobrevivir al LRF.
    void attachAvailability(WordAvailability &slice);
    // Un productor publica trabajo estable; compite desde el siguiente flanco.
    void wakeup();
    bool isIdle() const;

  private:
    enum class AccessKind
    {
        Read,
        Write
    };
    struct PendingAccess
    {
        VrfAccess access;
        MappedVrfFragment mapping;
        AccessKind kind;
        ByteBuffer readData;
    };
    struct Candidate
    {
        VrfOffer offer;
        MappedVrfFragment mapping;
        bool write;
        bool granted = false;
        // Copia para la traza: tras conceder, el productor puede publicar
        // otra petición en la misma oferta.
        VrfAccessKey key;
        uint16_t firstReg = 0;
        VrfRequesterGroup group = VrfRequesterGroup::AluOperand;
        VrfArbiterPolicy::Standing standing;
        // Ciclos VPU elegible sin concesión, desde eligibleAt.
        Cycles waited{0};
        // Antes de conceder nada en este ciclo, el banco tenía entrada,
        // un puerto compatible listo y ningún conflicto de fila u orden:
        // si no se le concede, ha perdido el banco frente a otro candidato.
        bool serviceable = false;
    };

    ModuleStats stats;
    statistics::Scalar reads;
    statistics::Scalar writes;
    statistics::Scalar readBytes;
    statistics::Scalar writeBytes;
    statistics::Scalar grantWaitTicks;
    statistics::Vector waitCycles;
    statistics::Vector capacityWaitCycles;
    statistics::Vector portWaitCycles;
    statistics::Vector conflictWaitCycles;
    // Por grupo de peticionario (fase 3.3-C).
    statistics::Vector groupGrants;
    statistics::Vector groupGrantWaitCycles;
    statistics::Vector groupMaxGrantWaitCycles;
    statistics::Vector promotedGrants;
    statistics::Vector arbitrationLossIntraCycles;
    statistics::Vector arbitrationLossInterCycles;
    statistics::Vector2d arbitrationLossPairs;
    ClockedObject &owner;
    const AddressMapper &mapper;
    const BankParameters &parameters;
    const LaneId laneId;
    ResponsePort laneResponses;
    ResponsePort vlsuResponses;
    ResponsePort slideResponses;
    // Lecturas de v0 de MaskUnit (fase 3.2); MaskUnit no escribe el VRF.
    ResponsePort maskResponses;
    // CollectiveUnit (fase 3.6-C).
    ResponsePort collectiveResponses;
    std::vector<std::unique_ptr<VectorRegBank>> banks;
    std::vector<std::vector<std::optional<PendingAccess>>> pending;
    std::vector<VrfRequestPort> inputs;
    VrfArbiterPolicy policy;
    bool started = false;
    // Nulo sin chaining por rangos: no se publica nada.
    WordAvailability *availability = nullptr;
    EventFunctionWrapper arbitrationEvent;

    bool hasOffers() const;
    MappedVrfFragment validateAccess(const VrfAccess &access) const;
    static bool conflicts(const Candidate &a, const Candidate &b);
    bool blockedByOlder(
        std::size_t input,
        const std::vector<std::optional<Candidate>> &candidates) const;
    void arbitrate();
    bool
    canBeServed(std::size_t input,
                const std::vector<std::optional<Candidate>> &candidates) const;
    void recordArbitrationLosses(
        const std::vector<std::optional<Candidate>> &candidates);
    void traceCandidates(
        const std::vector<std::optional<Candidate>> &candidates) const;
    void grant(std::size_t input, std::size_t port, Candidate &candidate);
    std::optional<PendingAccess> &findPending(BankId bank,
                                              const VrfAccessKey &key);
    void recvBankReadResponse(BankId bank_id,
                              const BankReadResponse &response);
    void recvBankWriteAck(BankId bank_id, const BankWriteAck &ack);
    const ResponsePort &responsePort(const VrfRequester &requester) const;
};

} // namespace gem5::vector_engine

#endif // __CPU_VECTOR_ENGINE_VPU_REGISTER_FILE_LANE_REGISTER_FILE_HH__
