#pragma once

#include "delivery/types/MessageRecordTypes.h"

#include "common/Error.h"

#include <string>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {

/** v4 ChatPayload ingest/send validation. */
class ChatPayloadValidator {
public:
  static Roe<ThreadMessage> DecodeValidated(const std::vector<uint8_t>& chat_payload);
  static Roe<void> ValidateOutboundText(const std::string& text);
  static void SanitizeInboundFields(ThreadMessage& message);
};

} // namespace pp::delivery
