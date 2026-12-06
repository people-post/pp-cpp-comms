#include "delivery/DirectChatTargetFromContact.h"

#include "core/people/ContactIdentity.h"
#include "core/people/types/DirectoryJson.h"
#include "delivery/types/Names.h"

namespace pp::delivery {

DirectChatTarget DirectChatTargetFromContact(const Contact& contact, ThreadChannel channel) {
  DirectChatTarget target;
  target.channel = channel;
  if (const std::string account = PrimaryIdOfKind(contact, mesh::ContactIdKind::Account); !account.empty()) {
    target.peer_identity_kind = ContactIdKindToString(mesh::ContactIdKind::Account);
    target.peer_identity_value = account;
  }
  return target;
}

} // namespace pp::delivery
