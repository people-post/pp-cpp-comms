#pragma once

// Another device of this device's account, as this one's mailbox hears it: what it did in a chat comes as a sent copy.

#include "common/Utilities.h"
#include "core/people/IdentityStore.h"
#include "delivery/AutoKeyEstablishment.h"
#include "delivery/ControlLaneEnvelope.h"
#include "delivery/types/ReactionTypes.h"
#include "delivery/types/RelayStreamKey.h"
#include "messaging/SentCopy.h"
#include "messaging/testing/TestAccount.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "messaging/types/Names.h"

namespace pp::core::test {
using namespace ::pp::messaging;

/** The device `ours` deleted our message `message_id` for everyone, in the chat `target` names: its copy for us. */
inline RelayEnvelope DeletedOnOurOtherDevice(const IdentityStore& identity, const TestDevice& ours,
                                             const std::string& message_id, const SentCopyTarget& target) {
  const LocalIdentity me = identity.Get().value();
  ThreadMessage deleted;
  deleted.id = util::GenerateUuid();
  deleted.content_type = ChatContentType::Annotation;
  deleted.payload_json = BuildReactionPayloadJson(kAnnotationTypeRetract, message_id, "");
  deleted.target_message_id = message_id;
  deleted.timestamp = util::NowUnixMs();
  auto opened = AutoKeyEstablishment::EncapsulateForRecipient(Base64Decode(me.kem_public_key_b64).value());
  EXPECT_TRUE(opened);
  ControlLaneSendParams params;
  params.sender_account_id = me.account_id;
  params.sender_device = ours.peer_id;
  params.peer_account_id = me.account_id;
  params.copies = {
      ControlLaneCopy{.session_epoch = 1, .master_psk = opened->master_psk, .key_init_b64 = opened->key_init_b64}};
  params.order_key = NextRelayOrderKey();
  auto envelope = BuildControlLaneEnvelope(params, sent_copy::BuildNotice(deleted, target).value(),
                                           [&ours](const std::vector<uint8_t>& bytes) { return ours.Sign(bytes); });
  EXPECT_TRUE(envelope) << envelope.error().message;
  return *envelope;
}

} // namespace pp::core::test
