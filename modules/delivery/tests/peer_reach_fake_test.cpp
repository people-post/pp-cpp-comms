#include "delivery/testing/FakePeerReach.h"

#include <gtest/gtest.h>

#include <string>
#include <utility>
#include <vector>
#include "delivery/types/Names.h"

// The peer-reach port's fake: it answers what the test set and keeps what records told it, in order.

namespace pp::delivery {
namespace {

TEST(FakePeerReachTest, AnswersWhatItIsToldAndKeepsWhatRecordsSay) {
  FakePeerReach reach;
  EXPECT_FALSE(reach.Reaches("account:bob"));
  EXPECT_EQ(reach.LinkOf("account:bob").phase, PeerLinkPhase::Unavailable);
  reach.SetReaches("account:bob", true);
  reach.SetLinked("device-1", true);
  reach.SetLink("account:bob", PeerLink{.phase = PeerLinkPhase::Linked, .device = "device-1"});
  EXPECT_TRUE(reach.Reaches("account:bob"));
  EXPECT_TRUE(reach.Linked("device-1"));
  EXPECT_FALSE(reach.Linked("device-2"));
  EXPECT_EQ(reach.LinkOf("account:bob").device, "device-1");

  reach.NoteDirectChat("account:bob", DirectChatEvent::Opened);
  reach.NoteDirectChat("device-1", DirectChatEvent::Exchanged);
  const std::vector<std::pair<std::string, DirectChatEvent>> want{{"account:bob", DirectChatEvent::Opened},
                                                                  {"device-1", DirectChatEvent::Exchanged}};
  EXPECT_EQ(reach.ChatEvents(), want);
  Contact bob;
  bob.id = "contact-bob";
  reach.NoteContact(bob);
  EXPECT_EQ(reach.ContactsNoted(), (std::vector<std::string>{"contact-bob"}));
}

} // namespace
} // namespace pp::delivery
