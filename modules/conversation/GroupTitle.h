#pragma once

#include <cstdint>

namespace pp::conversation::group_title {

/** A title version further than this above the latest statement's does not count: no one version can be the last. */
inline constexpr uint64_t kMaxVersionStep = 1'000'000;
/** The highest version there is: on the wire it is a signed 64-bit number. */
inline constexpr uint64_t kLastVersion = 9'223'372'036'854'775'807ULL;
/** Above this a version has no room left for the renames to come. */
inline constexpr uint64_t kLastWithRoom = kLastVersion - 2 * kMaxVersionStep;

/** Whether a title at `version` counts for a device whose latest statement says `stated`: one below it is just old. */
bool Counts(uint64_t version, uint64_t stated);

/** Whether renames can still follow `version`. */
bool HasRoom(uint64_t version);

/**
 * The version the owner's statement at `roster_epoch` gives the title once the old one has no room: above every version
 * of the epochs before it, so nothing said before it comes back, and always one with room.
 */
uint64_t StartOver(uint64_t roster_epoch);

} // namespace pp::conversation::group_title
