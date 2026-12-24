#pragma once

#include "content/SealedPicture.h"
#include "conversation/GroupChange.h"
#include "conversation/GroupRosterStatement.h"

#include "core/crypto/RelayId.h"

#include "common/Error.h"
#include "common/ExtArea.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {

/** What a group's statement, or a `rename`, says of the group's picture (G024): the entry `group_picture`. */
struct GroupPicture {
  /** Which of two counts: the higher one (R7). */
  uint64_t version = 0;
  /** The sealed picture; none: the group's picture was taken away. */
  std::optional<content::SealedPicture> picture;
  /** The relays that hold the blob, best first; at most kMaxRelays. Empty when there is no picture. */
  std::vector<RelayId> relays;
  bool operator==(const GroupPicture&) const = default;
};

namespace group_picture {

/** The entry's type in the extension area, not critical. The registry is shared by every signed object. */
inline constexpr uint16_t kExtType = 0x0008;
inline constexpr size_t kMaxRelays = 4;
/** A version further than this above the statement's does not count: no one version can be the last. */
inline constexpr uint64_t kMaxVersionStep = 1'000'000;

/**
 * The entry's value:
 *
 *   value   = u64 BE version ‖ u8 has_picture (0 or 1) ‖ picture, when has_picture is 1
 *   picture = u8 type ‖ 33 bytes blob id ‖ u64 BE blob length ‖ 32 bytes key ‖ 24 bytes nonce ‖ u8 n ‖ n × 32 bytes relay id
 *
 * Refused: what Decode would not read back.
 */
Roe<std::vector<uint8_t>> Encode(const GroupPicture& picture);

/**
 * The value read exactly; nullopt when it is not as said above, its blob is over content::kMaxSealedPictureBytes, its
 * image type is unknown, or it names over kMaxRelays relays. Such an entry says nothing; it never refuses its object.
 */
std::optional<GroupPicture> Decode(std::span<const uint8_t> value);

/** What `change` says of the picture: only a `rename` says anything. */
std::optional<GroupPicture> Of(const GroupChange& change);
/** What `statement` says of the picture. */
std::optional<GroupPicture> Of(const GroupRosterStatement& statement);

/** `area` with this picture's entry in place of any it had, every other entry as it was. Refused: over the area's cap. */
Roe<pp::ExtArea> With(const pp::ExtArea& area, const GroupPicture& picture);

} // namespace group_picture

} // namespace pp::conversation
