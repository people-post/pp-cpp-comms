#pragma once

#include <cstdint>
#include "calls/types/Names.h"

namespace pp::calls {

/** Who can call this person: which invites ring here (CallSessionManager drops the others without a word to the caller). */
enum class CallInvitePolicy : uint8_t { Everyone = 0, Contacts = 1, Nobody = 2 };

/** For the log. */
inline constexpr const char* CallInvitePolicyName(const CallInvitePolicy policy) {
  switch (policy) {
    case CallInvitePolicy::Everyone:
      return "everyone";
    case CallInvitePolicy::Contacts:
      return "contacts_only";
    case CallInvitePolicy::Nobody:
      return "nobody";
  }
  return "?";
}

} // namespace pp::calls
