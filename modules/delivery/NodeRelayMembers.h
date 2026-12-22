#pragma once

#include "core/net/RelayOwner.h"

#include <algorithm>
#include <cstdint>
#include <string_view>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {

/**
 * Who our node relay holds: every page of its `owner-members` (pp-specs contracts/relay/OWNER_STATUS.md), read in one
 * go. Data only: times are Unix ms (UTC, the relay's clock); what a person reads is the app's to word.
 */
struct NodeRelayMembers {
  /** When the relay built the first page. */
  int64_t checked_at = 0;
  /** Every registration the relay holds (its end not passed), the owner's included, in the order of `account_id`. */
  std::vector<RelayOwnerMember> members;

  /** `account_id`'s row; none: no registration there (never registered, or its registration ended). */
  const RelayOwnerMember* Find(std::string_view account_id) const {
    const auto found = std::find_if(members.begin(), members.end(),
                                    [account_id](const RelayOwnerMember& m) { return m.account_id == account_id; });
    return found == members.end() ? nullptr : &*found;
  }

  bool operator==(const NodeRelayMembers&) const = default;
};

} // namespace pp::delivery
