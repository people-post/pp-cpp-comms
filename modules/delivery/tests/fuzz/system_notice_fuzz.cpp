// Delivery's own system messages, from a peer or our own other device: a session's key rotation, a device's features, a
// relay grant with its ask and ack, a node relay's invite. Each that is read is written and read again as the same.

#include "delivery/DeviceFeaturesNotice.h"
#include "delivery/PskRotateCodec.h"
#include "delivery/RelayGrantNotice.h"
#include "delivery/RelayInviteFact.h"
#include "delivery/testing/FuzzChecks.h"

#include <cstddef>
#include <cstdint>

using namespace pp::delivery;

namespace {

pp::Roe<ThreadMessage> BuildRotate(const PskRotateDetail& detail) {
  auto payload = PskRotateCodec::EncodePayloadJson(detail);
  if (!payload) {
    return payload.error();
  }
  ThreadMessage message;
  message.content_type = ChatContentType::System;
  message.payload_json = std::move(*payload);
  return message;
}

/** A newer app's grant or invite is read as one, and never written. */
pp::Roe<std::optional<relay_grant::Notice>> ParseGrantOfOurs(const ThreadMessage& message) {
  auto notice = relay_grant::Parse(message);
  return notice && *notice && (*notice)->newer_format ? std::optional<relay_grant::Notice>{} : notice;
}

pp::Roe<std::optional<relay_invite::Opening>> ParseOpeningOfOurs(const ThreadMessage& message) {
  auto opening = relay_invite::Parse(message);
  return opening && *opening && (*opening)->newer_format ? std::optional<relay_invite::Opening>{} : opening;
}

pp::Roe<ThreadMessage> BuildGrantNotice(const relay_grant::Notice& notice) {
  switch (notice.kind) {
    case relay_grant::NoticeKind::Grant:
      return relay_grant::BuildGrant(*notice.grant);
    case relay_grant::NoticeKind::Ack:
      return relay_grant::BuildAck(notice.issued_at);
    case relay_grant::NoticeKind::Ask:
      break;
  }
  return relay_grant::BuildAsk();
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  const ThreadMessage message = testing::SystemMessageOfInput(data, size);
  testing::CheckReadsBack(message, PskRotateCodec::Decode, BuildRotate);
  testing::CheckReadsBack(message, device_features::Parse, [](const device_features::Notice& notice) {
    return device_features::Build(notice.device, notice.features);
  });
  testing::CheckReadsBack(message, ParseGrantOfOurs, BuildGrantNotice);
  testing::CheckReadsBack(message, ParseOpeningOfOurs, [](const relay_invite::Opening& opening) {
    return relay_invite::BuildOpening(*opening.invite, opening.link);
  });
  return 0;
}
