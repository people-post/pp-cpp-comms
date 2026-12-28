#include "delivery/types/SystemMessage.h"

#include "common/Utilities.h"
#include "common/ValueJson.h"

#include "delivery/types/Names.h"

namespace pp::delivery {

ThreadMessage SystemMessageOf(const SystemMessage& said, const std::string& thread_id, const std::string& message_id) {
  ThreadMessage message;
  message.id = message_id.empty() ? util::GenerateUuid() : message_id;
  message.thread_id = thread_id;
  message.sender_contact_id = said.from;
  message.content_type = ChatContentType::System;
  message.text = said.words;
  Object payload;
  payload.set("control_type", said.control_type);
  payload.set("detail", said.detail);
  message.payload_json = DumpJson(payload);
  message.timestamp = util::NowUnixMs();
  message.delivery = MessageDelivery::Local;
  message.relay_visible = false;
  return message;
}

std::optional<std::string> SystemDetailOf(const ThreadMessage& message) {
  if (message.content_type != ChatContentType::System) {
    return std::nullopt;
  }
  const auto payload = TryParseObject(message.payload_json);
  return payload ? payload->getString("detail") : std::nullopt;
}

SendRelayOptions SystemLineOptions(const ThreadMessage& message, const bool wake) {
  SendRelayOptions options;
  options.content_type = message.content_type;
  options.payload_json = message.payload_json;
  options.generation = "system";
  options.wake = wake;
  return options;
}

} // namespace pp::delivery
