#include "conversation/types/LiveInvitePolicy.h"

namespace pp::conversation {

const char* LiveInvitePolicyName(const LiveInvitePolicy policy) {
  switch (policy) {
    case LiveInvitePolicy::Everyone:
      return "everyone";
    case LiveInvitePolicy::Contacts:
      return "contacts_only";
    case LiveInvitePolicy::Nobody:
      return "nobody";
  }
  return "everyone";
}

LiveInvitePolicy LiveInvitePolicyFromName(const std::string_view name, const LiveInvitePolicy fallback) {
  if (name == "everyone") {
    return LiveInvitePolicy::Everyone;
  }
  if (name == "contacts_only") {
    return LiveInvitePolicy::Contacts;
  }
  if (name == "nobody") {
    return LiveInvitePolicy::Nobody;
  }
  return fallback;
}

} // namespace pp::conversation
