#include "delivery/DirectChatTargetFromContact.h"

#include "core/people/ContactIdentity.h"
#include "core/directory/DirectoryCodecs.h"
#include "delivery/types/Names.h"

namespace pp::delivery {

DirectChatTarget DirectChatTargetFromContact(const Contact& contact, ThreadChannel channel) {
  DirectChatTarget target;
  target.channel = channel;
  if (const std::string account = PrimaryIdOfKind(contact, core::ContactIdKind::Account); !account.empty()) {
    target.peer_identity_kind = ContactIdKindToString(core::ContactIdKind::Account);
    target.peer_identity_value = account;
  }
  return target;
}

} // namespace pp::delivery
