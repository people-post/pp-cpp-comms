#include "calls_binding/CallMessages.h"

#include "calls/CallControlCodec.h"
#include "delivery/types/MessageKinds.h"
#include "delivery/types/SystemMessage.h"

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
  return delivery::SystemMessageOf({.control_type = calls::CallControlTypeToWire(control.type),
                                    .detail = control.detail_json,
                                    .words = control.words,
                                    .from = control.from},
                                   thread_id, message_id);
}

std::optional<calls::CallControlType> CallControlTypeOf(const delivery::ThreadMessage& message) {
  return calls::CallControlTypeFromWire(delivery::ControlTypeOf(message));
}

std::optional<std::string> CallDetailOf(const delivery::ThreadMessage& message) {
  return delivery::SystemDetailOf(message);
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
