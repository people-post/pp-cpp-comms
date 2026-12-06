// B236: a 1:1 chat held while the recipient has not added us — its "held" line holds the chat only while the probe it
// names is still queued. The hold's sends and the outbox around it are messaging's tests (queued_resend_test).
#include "conversation/hub/StrangerHold.h"
#include "delivery/DeliveryNotice.h"

#include "delivery/types/MessageRecordTypes.h"

#include <gtest/gtest.h>

#include <optional>
#include <string>
#include "conversation/types/Names.h"

namespace pp::conversation {
namespace {

ThreadMessage Ours(const std::string& id, const MessageDelivery delivery, const int64_t at) {
  ThreadMessage message;
  message.id = id;
  message.sender_contact_id = kLocalSelfContactId;
  message.content_type = ChatContentType::Text;
  message.text = id;
  message.timestamp = at;
  message.delivery = delivery;
  message.relay_visible = true;
  return message;
}

TEST(StrangerHoldTest, AHeldLineHoldsOnlyWhileItsProbeIsQueued) {
  const ThreadMessage line = MakeStrangerHeldRow("t1", "probe", 1);
  ThreadMessage probe = Ours("probe", MessageDelivery::Pending, 1);
  EXPECT_TRUE(StrangerHoldActive(line, probe));
  probe.delivery = MessageDelivery::Relayed; // the grant came, or the quota refreshed: accepted
  EXPECT_FALSE(StrangerHoldActive(line, probe));
  probe.delivery = MessageDelivery::Failed; // the outbox gave up: the next send may try
  EXPECT_FALSE(StrangerHoldActive(line, probe));
  EXPECT_FALSE(StrangerHoldActive(line, std::nullopt)) << "deleted";
  EXPECT_FALSE(StrangerHoldActive(line, Ours("other", MessageDelivery::Pending, 1)));
  EXPECT_FALSE(StrangerHoldActive(Ours("m", MessageDelivery::Pending, 1), probe)) << "not a held line";
}

} // namespace
} // namespace pp::conversation
