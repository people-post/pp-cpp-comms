#include "calls_binding/CallMessages.h"

#include "calls/CallControlCodec.h"
#include "common/Utilities.h"
#include "common/ValueJson.h"

#include <utility>
#include "calls_binding/types/Names.h"

namespace pp::calls_binding {

namespace {

bool FromUs(const delivery::ThreadMessage& message) {
  return message.sender_contact_id == delivery::kLocalSelfContactId;
}

} // namespace

delivery::ThreadMessage CallMessageOf(const calls::CallControl& control, const std::string& thread_id,
                                      const std::string& message_id) {
  delivery::ThreadMessage message;
  message.id = message_id.empty() ? util::GenerateUuid() : message_id;
  message.thread_id = thread_id;
  message.sender_contact_id = control.from;
  message.content_type = delivery::ChatContentType::System;
  message.text = control.words;
  Object payload;
  payload.set("control_type", calls::CallControlTypeToWire(control.type));
  payload.set("detail", control.detail_json);
  message.payload_json = DumpJson(payload);
  message.timestamp = util::NowUnixMs();
  message.delivery = delivery::MessageDelivery::Local;
  message.relay_visible = false;
  return message;
}

std::optional<calls::CallControlType> CallControlTypeOf(const delivery::ThreadMessage& message) {
  if (message.content_type != delivery::ChatContentType::System || message.payload_json.empty()) {
    return std::nullopt;
  }
  auto json = TryParseObject(message.payload_json);
  if (!json) {
    return std::nullopt;
  }
  auto control_type = json->getString("control_type");
  if (!control_type) {
    return std::nullopt;
  }
  return calls::CallControlTypeFromWire(*control_type);
}

std::optional<std::string> CallDetailOf(const delivery::ThreadMessage& message) {
  auto payload = TryParseObject(message.payload_json);
  if (!payload) {
    return std::nullopt;
  }
  return payload->getString("detail");
}

std::optional<calls::CallSummaryDetail> CallSummaryOf(const delivery::ThreadMessage& message) {
  const auto type = CallControlTypeOf(message);
  if (!type || *type != calls::CallControlType::CallSummary) {
    return std::nullopt;
  }
  const auto detail = CallDetailOf(message);
  if (!detail) {
    return std::nullopt;
  }
  auto summary = calls::CallControlCodec::DecodeSummary(*detail);
  if (!summary) {
    return std::nullopt;
  }
  return std::move(summary.value());
}

std::optional<std::string> CallSummaryLineOf(const delivery::ThreadMessage& message) {
  const auto summary = CallSummaryOf(message);
  if (!summary) {
    return std::nullopt;
  }
  return calls::CallSummaryLine(*summary, FromUs(message));
}

std::optional<calls::CallSummaryRow> CallSummaryRowOf(const delivery::ThreadMessage& message) {
  const auto summary = CallSummaryOf(message);
  if (!summary) {
    return std::nullopt;
  }
  return calls::CallSummaryRowOf(*summary, FromUs(message));
}

bool CallSummaryIsNews(const delivery::ThreadMessage& message) {
  const auto summary = CallSummaryOf(message);
  return summary && !FromUs(message) && calls::CallSummaryIsNewsToCallee(*summary);
}

} // namespace pp::calls_binding
