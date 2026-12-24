#pragma once

#include "common/Error.h"
#include "core/crypto/RelayId.h"
#include "core/crypto/blob/BlobId.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {

/** One of a group's assets as this device keeps it: the file, opened. `slot` is the entry's type (GroupEntries.h). */
struct StoredGroupAsset {
  std::string group_id;
  uint16_t slot = 0;
  /** The sealed blob it came from: which version of the asset this is. */
  BlobId blob_id;
  std::vector<uint8_t> bytes;
};

/** A blob our account holds at a relay for a group's asset. */
struct GroupAssetHold {
  std::string group_id;
  uint16_t slot = 0;
  BlobId blob_id;
  uint64_t blob_length = 0;
  RelayId relay_id;
  /** When the hold was taken, and when it ends (Unix ms; 0: no end). */
  int64_t held_at = 0;
  int64_t until = 0;
  bool operator==(const GroupAssetHold&) const = default;
};

/**
 * Where a device keeps its groups' assets and what our account holds for them (the app's storage; tests use an
 * in-memory one). Any thread. Kept with the group's chat: private to the profile, as its attachments are.
 */
class IGroupAssetStore {
public:
  virtual ~IGroupAssetStore() = default;

  virtual Roe<std::optional<StoredGroupAsset>> Load(const std::string& group_id, uint16_t slot) const = 0;
  /** Keeps it in place of the slot's asset before it. */
  virtual Roe<void> Save(const StoredGroupAsset& asset) const = 0;
  virtual Roe<void> Remove(const std::string& group_id, uint16_t slot) const = 0;

  virtual Roe<std::vector<GroupAssetHold>> ListHolds() const = 0;
  /** Keeps it in place of the hold on the same blob at the same relay for the same slot. */
  virtual Roe<void> SaveHold(const GroupAssetHold& hold) const = 0;
  virtual Roe<void> DeleteHold(const GroupAssetHold& hold) const = 0;
};

} // namespace pp::conversation
