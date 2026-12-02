/*
 * Copyright (c) 2026 Félix Garcia Narocki (UCM)
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "mem/ara_write_through_dcache.hh"

#include <algorithm>

#include "base/logging.hh"
#include "mem/packet.hh"
#include "params/AraWriteThroughDCache.hh"

namespace gem5
{

AraWriteThroughDCache::Stats::Stats(statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(readHits, statistics::units::Count::get(), "Scalar read hits"),
      ADD_STAT(readMisses, statistics::units::Count::get(),
               "Scalar read misses that request a line refill"),
      ADD_STAT(writeThroughStores, statistics::units::Count::get(),
               "Scalar stores acknowledged by shared memory"),
      ADD_STAT(vectorInvalidations, statistics::units::Count::get(),
               "Line indices invalidated by vector stores"),
      ADD_STAT(invalidatedWays, statistics::units::Count::get(),
               "Valid ways removed by vector invalidations"),
      ADD_STAT(scalarIssueWait, statistics::units::Tick::get(),
               "Scalar ticks from lookup readiness to successful issue"),
      ADD_STAT(vectorIssueWait, statistics::units::Tick::get(),
               "Vector ticks from ingress readiness to successful issue"),
      ADD_STAT(bypasses, statistics::units::Count::get(),
               "Accesses issued ahead of an older queued access"),
      ADD_STAT(invalidationsBeforeMemoryReply, statistics::units::Count::get(),
               "Store packets with invalidation done before memory arrival")
{
}

AraWriteThroughDCache::AraWriteThroughDCache(
        const AraWriteThroughDCacheParams &params)
    : ClockedObject(params),
      cpuPort(name() + ".cpu_side", *this, true),
      vectorPort(name() + ".vector_side", *this, false),
      memoryPort(name() + ".mem_side", *this, true),
      vectorMemoryPort(name() + ".vector_mem_side", *this, false),
      maxEntries(params.entries), maxScalarWrites(params.write_buffer_entries),
      lookupLatency(params.lookup_latency),
      invalidateLatency(params.invalidate_latency),
      relaxedIssue(params.relaxed_issue),
      earlyInvalidation(params.early_invalidation),
      vectorCutThrough(params.vector_cut_through),
      pumpEvent([this] { pump(); }, name()), stats(this)
{
    fatal_if(!maxEntries || !maxScalarWrites || maxScalarWrites > maxEntries ||
             lookupLatency == Cycles(0) || invalidateLatency == Cycles(0),
             "%s requires positive capacities and service latencies", name());
}

void
AraWriteThroughDCache::init()
{
    ClockedObject::init();
    fatal_if(!cpuPort.isConnected() || !vectorPort.isConnected() ||
             !memoryPort.isConnected(), "%s has an unconnected port", name());
    splitPorts = vectorMemoryPort.isConnected();
}

Port &
AraWriteThroughDCache::getPort(const std::string &port, PortID id)
{
    if (port == "cpu_side")
        return cpuPort;
    if (port == "vector_side")
        return vectorPort;
    if (port == "mem_side")
        return memoryPort;
    if (port == "vector_mem_side")
        return vectorMemoryPort;
    return ClockedObject::getPort(port, id);
}

DrainState
AraWriteThroughDCache::drain()
{
    return accesses.empty() && !pumpEvent.scheduled() ? DrainState::Drained
                                                     : DrainState::Draining;
}

AraWriteThroughDCache::UpstreamPort::UpstreamPort(
        const std::string &name, AraWriteThroughDCache &owner, bool scalar)
    : ResponsePort(name), scalar(scalar), owner(owner)
{
}

AddrRangeList
AraWriteThroughDCache::UpstreamPort::getAddrRanges() const
{
    return owner.memoryPort.getAddrRanges();
}

bool
AraWriteThroughDCache::UpstreamPort::recvTimingReq(PacketPtr pkt)
{
    return owner.accept(*this, pkt);
}

Tick
AraWriteThroughDCache::UpstreamPort::recvAtomic(PacketPtr pkt)
{
    panic("%s only supports timing data requests", name());
}

void
AraWriteThroughDCache::UpstreamPort::recvFunctional(PacketPtr pkt)
{
    owner.externalWrite(pkt);
    owner.memoryPort.sendFunctional(pkt);
}

void
AraWriteThroughDCache::UpstreamPort::recvRespRetry()
{
    assert(blockedResponse && !responseRetry);
    responseRetry = true;
    owner.wakeup(owner.nextCycle());
}

AraWriteThroughDCache::MemoryPort::MemoryPort(
        const std::string &name, AraWriteThroughDCache &owner, bool snooping)
    : RequestPort(name), owner(owner), snooping(snooping)
{
}

bool
AraWriteThroughDCache::MemoryPort::recvTimingResp(PacketPtr pkt)
{
    owner.memoryResponse(pkt);
    return true;
}

void
AraWriteThroughDCache::MemoryPort::recvReqRetry()
{
    assert(waitingRetry);
    waitingRetry = false;
    owner.wakeup(owner.nextCycle());
}

void
AraWriteThroughDCache::MemoryPort::recvRangeChange()
{
    // Both upstream ports advertise the ranges of the shared path.
    if (this != &owner.memoryPort)
        return;
    owner.cpuPort.sendRangeChange();
    owner.vectorPort.sendRangeChange();
}

void
AraWriteThroughDCache::MemoryPort::recvTimingSnoopReq(PacketPtr pkt)
{
    owner.externalWrite(pkt);
}

Tick
AraWriteThroughDCache::MemoryPort::recvAtomicSnoop(PacketPtr pkt)
{
    owner.externalWrite(pkt);
    return 0;
}

void
AraWriteThroughDCache::MemoryPort::recvFunctionalSnoop(PacketPtr pkt)
{
    // The SE system port bypasses this object. Its writes must still
    // invalidate clean data here; reads can be satisfied by memory.
    owner.externalWrite(pkt);
}

bool
AraWriteThroughDCache::accept(UpstreamPort &port, PacketPtr pkt)
{
    fatal_if(pkt->cmd != MemCmd::ReadReq && pkt->cmd != MemCmd::WriteReq,
             "%s only supports ordinary reads and writes, got %s",
             name(), pkt->print());
    fatal_if(pkt->isSecure() || pkt->req->isLocalAccess() ||
             pkt->req->isUncacheable(),
             "%s only supports cacheable non-secure RAM", name());
    const bool write = pkt->isWrite();
    if (port.requestRetry || accesses.size() == maxEntries ||
        (port.scalar && write && scalarWrites == maxScalarWrites)) {
        port.requestRetry = true;
        return false;
    }

    // A cut-through vector access is ready when its header arrives; the
    // rest of its data keeps arriving behind it (phase 4.0-C).
    const bool cut = !port.scalar && vectorCutThrough;
    const Tick header = clockEdge(lookupLatency) + pkt->headerDelay;
    const Tick data_end = header + pkt->payloadDelay;
    const Tick ready = cut ? header : data_end;
    pkt->headerDelay = pkt->payloadDelay = 0;
    const Addr first = pkt->getBlockAddr(LineBytes);
    const Addr last =
        (pkt->getAddr() + pkt->getSize() - 1) & ~Addr(LineBytes - 1);
    accesses.push_back({port, pkt, first, last, ready, write});
    accesses.back().dataEnd = data_end;
    if (port.scalar && write)
        ++scalarWrites;
    wakeup(ready);
    return true;
}

AraWriteThroughDCache::Line *
AraWriteThroughDCache::findLine(Addr address)
{
    auto &set = lines[(address / LineBytes) % Sets];
    auto line = std::find_if(set.begin(), set.end(),
        [address](const Line &way) {
            return way.valid && way.address == address;
        });
    return line == set.end() ? nullptr : &*line;
}

void
AraWriteThroughDCache::fillLine(Addr address, PacketPtr data)
{
    auto &set = lines[(address / LineBytes) % Sets];
    auto *line = findLine(address);
    if (!line)
        line = &*std::min_element(set.begin(), set.end(),
            [](const Line &a, const Line &b) {
                return a.valid == b.valid ? a.lastUse < b.lastUse : !a.valid;
            });
    std::copy_n(data->getConstPtr<uint8_t>(), LineBytes, line->data.begin());
    line->address = address;
    line->lastUse = ++useSequence;
    line->valid = true;
}

void
AraWriteThroughDCache::dispatch(Access &access)
{
    auto *pkt = access.original;
    if (!access.memoryPacket) {
        access.memoryPacket = pkt;
        // Minor splits at the system line size, which can differ from ours.
        // A scalar read spanning two local lines bypasses the cache.
        if (access.port.scalar && !access.write &&
            access.firstLine == access.lastLine) {
            if (auto *line = findLine(access.firstLine)) {
                ++stats.readHits;
                line->lastUse = ++useSequence;
                pkt->makeResponse();
                pkt->setDataFromBlock(line->data.data(), LineBytes);
                access.phase = Phase::Response;
                stats.scalarIssueWait += curTick() - access.ready;
                return;
            }
            ++stats.readMisses;
            auto req = std::make_shared<Request>(
                access.firstLine, LineBytes, Request::Flags(0),
                pkt->req->requestorId());
            access.memoryPacket = new Packet(req, MemCmd::ReadReq);
            access.memoryPacket->allocate();
            access.refill = true;
        }
    }
    access.phase = Phase::InFlight;
    // A cut-through store still owes the beats that have not arrived.
    if (cutThrough(access) && access.write)
        access.memoryPacket->payloadDelay =
            access.dataEnd > curTick() ? access.dataEnd - curTick() : 0;
    auto &port = memoryPortFor(access);
    if (!port.sendTimingReq(access.memoryPacket)) {
        access.phase = Phase::Queued;
        port.waitingRetry = true;
        port.retryAccess = &access;
        return;
    }
    port.retryAccess = nullptr;
    (access.port.scalar ? stats.scalarIssueWait : stats.vectorIssueWait) +=
        curTick() - access.ready;
    if (earlyInvalidation && access.write && !access.port.scalar)
        scheduleInvalidation(access, curTick());
}

void
AraWriteThroughDCache::updateScalarLine(const Access &access)
{
    // Write-no-allocate: update only resident bytes, preserving byte enables.
    const auto *pkt = access.original;
    const auto *data = pkt->getConstPtr<uint8_t>();
    const auto &mask = pkt->req->getByteEnable();
    for (Addr address = access.firstLine; address <= access.lastLine;
         address += LineBytes) {
        auto *line = findLine(address);
        if (!line)
            continue;
        const Addr first = std::max(address, pkt->getAddr());
        const Addr end = std::min(address + LineBytes,
                                  pkt->getAddr() + pkt->getSize());
        for (Addr byte = first; byte < end; ++byte) {
            const auto offset = byte - pkt->getAddr();
            if (mask.empty() || mask[offset])
                line->data[byte - address] = data[offset];
        }
        line->lastUse = ++useSequence;
    }
}

void
AraWriteThroughDCache::memoryResponse(PacketPtr pkt)
{
    auto it = std::find_if(accesses.begin(), accesses.end(),
        [pkt](const Access &access) {
            return access.phase == Phase::InFlight &&
                   access.memoryPacket == pkt;
        });
    panic_if(it == accesses.end(),
             "%s got an unknown memory response", name());
    auto &access = *it;
    Tick arrival = curTick() + pkt->headerDelay + pkt->payloadDelay;
    if (cutThrough(access) && !access.write) {
        // Return the load when its header arrives; the beats follow.
        access.dataEnd = arrival;
        arrival = curTick() + pkt->headerDelay;
    }
    pkt->headerDelay = pkt->payloadDelay = 0;
    access.ready = std::max(nextCycle(), arrival);
    access.phase = Phase::Arriving;
    wakeup(access.ready);
}

void
AraWriteThroughDCache::completeMemory(Access &access)
{
    auto *pkt = access.memoryPacket;
    access.phase = Phase::Response;
    access.memoryPacket = nullptr;

    if (access.refill) {
        auto *original = access.original;
        original->makeResponse();
        if (pkt->isError()) {
            original->copyError(pkt);
        } else {
            if (access.allowFill)
                fillLine(access.firstLine, pkt);
            original->setDataFromBlock(pkt->getConstPtr<uint8_t>(), LineBytes);
        }
        delete pkt;
    } else if (access.write && !pkt->isError()) {
        if (access.port.scalar) {
            updateScalarLine(access);
            ++stats.writeThroughStores;
        } else if (!earlyInvalidation) {
            scheduleInvalidation(access, access.ready);
        }
    }
    if (access.invalidateAt)
        access.phase = Phase::Invalidating;
}

void
AraWriteThroughDCache::scheduleInvalidation(Access &access, Tick start)
{
    const auto count = (access.lastLine - access.firstLine) / LineBytes + 1;
    nextInvalidation = std::max(nextInvalidation, start) +
        cyclesToTicks(invalidateLatency) * count;
    access.invalidateAt = nextInvalidation;
}

void
AraWriteThroughDCache::invalidate(Addr first, Addr last, bool all_ways)
{
    for (Addr address = first; address <= last; address += LineBytes) {
        auto &set = lines[(address / LineBytes) % Sets];
        for (auto &line : set) {
            if (line.valid && (all_ways || line.address == address)) {
                line.valid = false;
                if (all_ways)
                    ++stats.invalidatedWays;
            }
        }
        if (all_ways)
            ++stats.vectorInvalidations;
    }
}

void
AraWriteThroughDCache::externalWrite(PacketPtr pkt)
{
    if ((!pkt->isWrite() && !pkt->isInvalidate()) || !pkt->getSize())
        return;
    const Addr first = pkt->getBlockAddr(LineBytes);
    const Addr last =
        (pkt->getAddr() + pkt->getSize() - 1) & ~Addr(LineBytes - 1);
    invalidate(first, last, false);
    for (auto &access : accesses) {
        if (access.refill && first <= access.lastLine &&
            access.firstLine <= last)
            access.allowFill = false;
    }
}

void
AraWriteThroughDCache::wakeup(Tick when)
{
    if (!pumpEvent.scheduled() || when < pumpEvent.when())
        reschedule(pumpEvent, when, true);
}

void
AraWriteThroughDCache::pump()
{
    for (auto &access : accesses) {
        if (access.phase == Phase::Arriving && access.ready <= curTick())
            completeMemory(access);
        if (access.phase == Phase::Arriving)
            wakeup(access.ready);
        if (access.invalidateAt && access.invalidateAt <= curTick()) {
            invalidate(access.firstLine, access.lastLine, true);
            if (earlyInvalidation) {
                // An index-wide invalidation also discards outstanding
                // fills for other tags in that index.
                for (auto &fill : accesses) {
                    if (!fill.refill || (fill.phase != Phase::InFlight &&
                                         fill.phase != Phase::Arriving))
                        continue;
                    const auto set = fill.firstLine / LineBytes % Sets;
                    for (Addr line = access.firstLine; line <= access.lastLine;
                         line += LineBytes) {
                        if (line / LineBytes % Sets == set)
                            fill.allowFill = false;
                    }
                }
            }
            if (access.phase != Phase::Invalidating)
                ++stats.invalidationsBeforeMemoryReply;
            else
                access.phase = Phase::Response;
            access.invalidateAt = 0;
        }
        if (access.invalidateAt)
            wakeup(access.invalidateAt);
    }

    for (auto it = accesses.begin(); it != accesses.end();) {
        auto &access = *it;
        auto &port = access.port;
        const bool can_respond = !port.blockedResponse ||
            (port.responseRetry && port.blockedResponse == access.original);
        if (access.phase != Phase::Response || !can_respond) {
            ++it;
            continue;
        }
        if (access.ready > curTick()) {
            wakeup(access.ready);
            ++it;
            continue;
        }
        port.responseRetry = false;
        if (cutThrough(access) && !access.write)
            access.original->payloadDelay =
                access.dataEnd > curTick() ? access.dataEnd - curTick() : 0;
        if (!port.sendTimingResp(access.original)) {
            port.blockedResponse = access.original;
            ++it;
            continue;
        }
        port.blockedResponse = nullptr;
        if (port.scalar && access.write)
            --scalarWrites;
        it = accesses.erase(it);
    }

    issueNext(memoryPort);
    if (splitPorts)
        issueNext(vectorMemoryPort);

    if (accesses.size() < maxEntries) {
        if (cpuPort.requestRetry && scalarWrites < maxScalarWrites) {
            cpuPort.requestRetry = false;
            cpuPort.sendRetryReq();
        }
        if (vectorPort.requestRetry && accesses.size() < maxEntries) {
            vectorPort.requestRetry = false;
            vectorPort.sendRetryReq();
        }
    }
    if (accesses.empty() && !pumpEvent.scheduled() &&
        drainState() == DrainState::Draining)
        signalDrainDone();
}

AraWriteThroughDCache::MemoryPort &
AraWriteThroughDCache::memoryPortFor(const Access &access)
{
    return splitPorts && !access.port.scalar ? vectorMemoryPort : memoryPort;
}

bool
AraWriteThroughDCache::cutThrough(const Access &access) const
{
    return vectorCutThrough && !access.port.scalar;
}

void
AraWriteThroughDCache::issueNext(MemoryPort &port)
{
    // With split ports each one issues its own accesses, one per cycle;
    // conflicts are still checked against every older access.
    if (port.waitingRetry)
        return;
    bool older_queued = false;
    for (auto next = accesses.begin(); next != accesses.end(); ++next) {
        if (next->phase != Phase::Queued || &memoryPortFor(*next) != &port)
            continue;
        // Retry the exact downstream packet that was rejected, even if
        // another request has become eligible in the meantime.
        if (port.retryAccess && port.retryAccess != &*next)
            continue;
        const auto &candidate = *next;
        const auto conflicts = [this, &candidate](const Access &older) {
            return older.phase != Phase::Response &&
                (!relaxedIssue || older.write || candidate.write) &&
                older.firstLine <= candidate.lastLine &&
                candidate.firstLine <= older.lastLine;
        };
        if (next->ready > curTick()) {
            wakeup(next->ready);
        } else if (std::none_of(accesses.begin(), next, conflicts)) {
            dispatch(*next);
            if (older_queued && !port.waitingRetry)
                ++stats.bypasses;
            wakeup(nextCycle());
            return;
        }
        if (!relaxedIssue || port.retryAccess)
            return;
        older_queued = true;
    }
}

} // namespace gem5
