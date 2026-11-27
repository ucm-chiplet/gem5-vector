// Copyright (c) 2026 Félix Garcia Narocki (UCM)
// SPDX-License-Identifier: BSD-3-Clause

#include "cpu/vector_engine/vpu/register_file/availability_directory.hh"

#include "base/logging.hh"
#include "cpu/vector_engine/vpu/register_file/word_availability.hh"

namespace gem5::vector_engine
{

AvailabilityDirectory::AvailabilityDirectory(uint32_t num_lanes)
    : laneSlices(num_lanes, nullptr)
{
    fatal_if(num_lanes == 0, "Availability directory requires lanes");
}

void
AvailabilityDirectory::attach(WordAvailability &slice)
{
    const DataOwner owner = slice.owner();
    panic_if(owner.kind != DataOwner::Kind::Lane ||
                 owner.index >= laneSlices.size(),
             "Availability slice has an unknown owner");
    panic_if(laneSlices[owner.index],
             "Availability slice registered twice for lane %u", owner.index);
    laneSlices[owner.index] = &slice;
    ++attached;
}

void
AvailabilityDirectory::validate() const
{
    // Todo o nada: con riesgos por rangos, cada lane publica en su slice.
    const bool all_or_none = attached == 0 || attached == laneSlices.size();
    fatal_if(!all_or_none,
             "Availability directory needs one slice per lane or none");
}

bool
AvailabilityDirectory::enabled() const
{
    return attached != 0;
}

DataOwner
AvailabilityDirectory::ownerOf(const MappedVrfFragment &word)
{
    return DataOwner::lane(word.laneId);
}

WordAvailability &
AvailabilityDirectory::sliceFor(const MappedVrfFragment &word) const
{
    const DataOwner owner = ownerOf(word);
    panic_if(owner.index >= laneSlices.size() || !laneSlices[owner.index],
             "Availability query for a word without an owner slice");
    return *laneSlices[owner.index];
}

bool
AvailabilityDirectory::readable(CommandKey command,
                                const MappedVrfFragment &word) const
{
    return sliceFor(word).readable(command, word);
}

bool
AvailabilityDirectory::writable(CommandKey command,
                                const MappedVrfFragment &word) const
{
    return sliceFor(word).writable(command, word);
}

void
AvailabilityDirectory::releaseMemory(CommandKey command,
                                     const MappedVrfFragment &word)
{
    sliceFor(word).releaseMemory(command, word);
}

void
AvailabilityDirectory::open(CommandKey command)
{
    // Alta en todas las slices, en el mismo orden para todas: el orden de
    // alta es la antigüedad del comando en cada una.
    for (auto *slice : laneSlices) {
        if (slice) {
            slice->open(command);
        }
    }
}

void
AvailabilityDirectory::close(CommandKey command, bool discard)
{
    for (auto *slice : laneSlices) {
        if (slice) {
            slice->close(command, discard);
        }
    }
}

bool
AvailabilityDirectory::empty() const
{
    for (const auto *slice : laneSlices) {
        if (slice && !slice->empty()) {
            return false;
        }
    }
    return true;
}

} // namespace gem5::vector_engine
