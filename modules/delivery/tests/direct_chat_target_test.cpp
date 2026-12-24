#include "delivery/DirectChatTargetFromContact.h"
#include "delivery/types/MessagingJson.h"
#include "core/people/ContactTypes.h"

#include <gtest/gtest.h>
#include "delivery/types/Names.h"
#include "core/directory/DirectoryWords.h"

namespace {

using namespace pp::delivery;

TEST(DirectChatTargetTest, UsesAccountId) {
  Contact contact;
  contact.ids = {{pp::core::ContactIdKind::Account, "account:alice", true},
                 {pp::core::ContactIdKind::PeerId, "12D3KooWPeer", false}};

  const DirectChatTarget target = DirectChatTargetFromContact(contact, ThreadChannel::E2ePublic);
  EXPECT_EQ(target.peer_identity_kind, "account");
  EXPECT_EQ(target.peer_identity_value, "account:alice");
}

TEST(DirectChatTargetTest, EmptyWithoutAccountEvenIfRelayOrPeerPresent) {
  Contact contact;
  contact.ids = {{pp::core::ContactIdKind::PeerId, "12D3KooWPeer", false}};

  const DirectChatTarget target = DirectChatTargetFromContact(contact, ThreadChannel::E2ePublic);
  EXPECT_TRUE(target.peer_identity_value.empty());
}

TEST(DirectChatTargetTest, EmptyWhenNoIdentity) {
  Contact contact;
  const DirectChatTarget target = DirectChatTargetFromContact(contact, ThreadChannel::E2ePublic);
  EXPECT_TRUE(target.peer_identity_value.empty());
}

} // namespace
