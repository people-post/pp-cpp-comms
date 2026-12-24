#include "conversation/GroupTitle.h"

#include <algorithm>

namespace pp::conversation::group_title {
namespace {

/** Each epoch has 2^32 versions of its own. */
constexpr unsigned kEpochShift = 32;
constexpr uint64_t kLastEpoch = kLastWithRoom >> kEpochShift;

} // namespace

bool Counts(const uint64_t version, const uint64_t stated) {
  return version <= stated || version - stated <= kMaxVersionStep;
}

bool HasRoom(const uint64_t version) {
  return version <= kLastWithRoom;
}

uint64_t StartOver(const uint64_t roster_epoch) {
  return std::clamp<uint64_t>(roster_epoch, 1, kLastEpoch) << kEpochShift;
}

} // namespace pp::conversation::group_title
