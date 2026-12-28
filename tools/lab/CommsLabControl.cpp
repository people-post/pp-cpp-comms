#include "CommsLabControl.h"

#include "calls/CallTypes.h"
#include "common/Utilities.h"
#include "common/ValueJson.h"

#include <cstdint>
#include <utility>
#include "calls/types/Names.h"

namespace pp::calls {

namespace {

/** A system message's content type in the file. */
constexpr int64_t kSystemMessage = 1;

} // namespace

Object LabControlFile(const CallControl& control, const std::string& sender) {
  Object payload;
  payload.set("control_type", CallControlTypeToWire(control.type));
  payload.set("detail", control.detail_json);
  Object message;
  message.set("id", util::GenerateUuid());
  message.set("thread_id", std::string());
  message.set("text", control.words);
  message.set("content_type", kSystemMessage);
  message.set("payload_json", DumpJson(payload));
  message.set("timestamp", util::NowUnixMs());
  Object file;
  file.set("sender", sender);
  file.set("message", message);
  return file;
}

std::optional<InboundCallControl> ReadLabControlFile(const Object& file) {
  const Object* message = file.getObject("message");
  if (!message || message->getNonNegInt("content_type").value_or(0) != kSystemMessage) {
    return std::nullopt;
  }
  const auto payload = TryParseObject(message->getString("payload_json").value_or(""));
  if (!payload) {
    return std::nullopt;
  }
  const auto type = CallControlTypeFromWire(payload->getString("control_type").value_or(""));
  auto detail = payload->getString("detail");
  // A summary is a chat's line, never a call's to take (CallInbound::receive).
  if (!type || *type == CallControlType::CallSummary || !detail) {
    return std::nullopt;
  }
  InboundCallControl received;
  received.control = {.type = *type,
                      .detail_json = std::move(*detail),
                      .words = message->getString("text").value_or(""),
                      .from = file.getString("sender").value_or("")};
  received.id = message->getString("id").value_or(util::GenerateUuid());
  const auto sent = static_cast<int64_t>(message->getNonNegInt("timestamp").value_or(0));
  received.sent_at_ms = sent > 0 ? sent : util::NowUnixMs();
  return received;
}

} // namespace pp::calls
