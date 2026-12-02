/*
 * Copyright (c) 2026 Félix Garcia Narocki (UCM)
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef __MEM_ARA_WRITE_THROUGH_DCACHE_HH__
#define __MEM_ARA_WRITE_THROUGH_DCACHE_HH__

#include <array>
#include <list>

#include "base/statistics.hh"
#include "mem/port.hh"
#include "sim/clocked_object.hh"

namespace gem5
{

struct AraWriteThroughDCacheParams;

/**
 * Timing-only, single-hart SE experiment for ordinary RAM. Scalar reads
 * allocate; scalar writes update a resident line and always go to memory.
 * Vector accesses do not allocate. Vector stores invalidate every way in
 * each index they touch. The response waits for both effects.
 *
 * Phase 4.0-C. With vector_mem_side connected, vector accesses reach
 * memory through their own port, as Ara's AXI does, while scalar ones use
 * mem_side; conflicts between both are still checked before issue, and
 * each port keeps its own retry. With vector_cut_through, vector data is
 * not stored and forwarded: a store leaves when its header arrives and a
 * load response is returned when its header arrives, both carrying the
 * remaining payloadDelay, so the receiver sees the beats arrive.
 */
class AraWriteThroughDCache : public ClockedObject
{
  public:
    explicit AraWriteThroughDCache(const AraWriteThroughDCacheParams &params);
    void init() override;
    Port &getPort(const std::string &name,
                  PortID id = InvalidPortID) override;
    DrainState drain() override;

  private:
    static constexpr unsigned LineBytes = 32;
    static constexpr unsigned Ways = 4;
    static constexpr unsigned Sets = 8192 / Ways / LineBytes;

    class UpstreamPort : public ResponsePort
    {
      public:
        UpstreamPort(const std::string &name, AraWriteThroughDCache &owner,
                     bool scalar);
        const bool scalar;
        bool requestRetry = false;
        PacketPtr blockedResponse = nullptr;
        bool responseRetry = false;

      protected:
        AddrRangeList getAddrRanges() const override;
        bool recvTimingReq(PacketPtr pkt) override;
        Tick recvAtomic(PacketPtr pkt) override;
        void recvFunctional(PacketPtr pkt) override;
        void recvRespRetry() override;

      private:
        AraWriteThroughDCache &owner;
    };

    struct Access;

    class MemoryPort : public RequestPort
    {
      public:
        MemoryPort(const std::string &name, AraWriteThroughDCache &owner,
                   bool snooping);
        bool isSnooping() const override { return snooping; }
        // Each port waits for its own retry and resends the same access.
        bool waitingRetry = false;
        Access *retryAccess = nullptr;

      protected:
        bool recvTimingResp(PacketPtr pkt) override;
        void recvReqRetry() override;
        void recvRangeChange() override;
        void recvTimingSnoopReq(PacketPtr pkt) override;
        Tick recvAtomicSnoop(PacketPtr pkt) override;
        void recvFunctionalSnoop(PacketPtr pkt) override;

      private:
        AraWriteThroughDCache &owner;
        const bool snooping;
    };

    struct Line
    {
        std::array<uint8_t, LineBytes> data{};
        Addr address = 0;
        uint64_t lastUse = 0;
        bool valid = false;
    };

    enum class Phase { Queued, InFlight, Arriving, Invalidating, Response };

    struct Access
    {
        UpstreamPort &port;
        PacketPtr original;
        Addr firstLine;
        Addr lastLine;
        Tick ready;
        bool write;
        Phase phase = Phase::Queued;
        PacketPtr memoryPacket = nullptr;
        bool refill = false;
        bool allowFill = true;
        Tick invalidateAt = 0;
        // Cut-through vector data: arrival of its last byte.
        Tick dataEnd = 0;
    };

    bool accept(UpstreamPort &port, PacketPtr pkt);
    void dispatch(Access &access);
    void issueNext(MemoryPort &port);
    MemoryPort &memoryPortFor(const Access &access);
    bool cutThrough(const Access &access) const;
    void memoryResponse(PacketPtr pkt);
    void completeMemory(Access &access);
    void pump();
    void wakeup(Tick when);
    void externalWrite(PacketPtr pkt);
    void invalidate(Addr first, Addr last, bool all_ways);
    void scheduleInvalidation(Access &access, Tick start);
    void updateScalarLine(const Access &access);
    Line *findLine(Addr address);
    void fillLine(Addr address, PacketPtr data);

    UpstreamPort cpuPort;
    UpstreamPort vectorPort;
    MemoryPort memoryPort;
    MemoryPort vectorMemoryPort;
    bool splitPorts = false;
    std::array<std::array<Line, Ways>, Sets> lines{};
    std::list<Access> accesses;
    const unsigned maxEntries;
    const unsigned maxScalarWrites;
    const Cycles lookupLatency;
    const Cycles invalidateLatency;
    const bool relaxedIssue;
    const bool earlyInvalidation;
    const bool vectorCutThrough;
    EventFunctionWrapper pumpEvent;
    uint64_t useSequence = 0;
    unsigned scalarWrites = 0;
    Tick nextInvalidation = 0;

    struct Stats : public statistics::Group
    {
        explicit Stats(statistics::Group *parent);
        statistics::Scalar readHits;
        statistics::Scalar readMisses;
        statistics::Scalar writeThroughStores;
        statistics::Scalar vectorInvalidations;
        statistics::Scalar invalidatedWays;
        statistics::Scalar scalarIssueWait;
        statistics::Scalar vectorIssueWait;
        statistics::Scalar bypasses;
        statistics::Scalar invalidationsBeforeMemoryReply;
    } stats;
};

} // namespace gem5

#endif // __MEM_ARA_WRITE_THROUGH_DCACHE_HH__
