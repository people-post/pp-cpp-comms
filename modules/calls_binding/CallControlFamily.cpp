#include "calls_binding/CallControlFamily.h"

#include "calls/CallControlCodec.h"
#include "calls_binding/CallMessages.h"
#include "common/Logger.h"

#include <string>
#include <utility>
#include <vector>
#include "calls_binding/types/Names.h"

namespace pp::calls_binding {

namespace {

constexpr const char kFamilyName[] = "call";

} // namespace

delivery::SystemControlFamily MakeCallControlFamily(calls::CallInbound calls) {
  using calls::CallControlType;
  using delivery::ThreadMessage;
  delivery::SystemControlFamily family;
  family.name = kFamilyName;
  family.owns = [](const ThreadMessage& message) { return CallControlTypeOf(message).has_value(); };
  family.apply = [receive = std::move(calls.receive)](ThreadMessage& message,
                                                      const delivery::SystemControlContext& context) -> Roe<void> {
    const auto type = CallControlTypeOf(message);
    if (!type || *type == CallControlType::CallSummary) {
      return {}; // history: nothing to do
    }
    auto detail = CallDetailOf(message);
    if (!detail) {
      logging::getLogger("CallControlFamily").warning << "inbound call control failed message_id=" << message.id
                                                      << " err=Call control missing detail";
      return {}; // taken, and nothing of it: it says nothing of any call
    }
    if (receive) {
      receive(calls::InboundCallControl{.control = {.type = *type,
                                                    .detail_json = std::move(*detail),
                                                    .words = message.text,
                                                    .from = context.sender_identity},
                                        .id = message.id,
                                        .sent_at_ms = message.timestamp,
                                        .relay_created_at_ms = context.relay_created_at_ms,
                                        .relay_server_time_ms = context.relay_server_time_ms});
    }
    return {};
  };
  family.on_lane = [](const ThreadMessage& message) {
    const auto type = CallControlTypeOf(message);
    return type && calls::CallControlCodec::TravelsOnLane(*type);
  };
  std::vector<std::string> kinds;
  for (int type = static_cast<int>(CallControlType::CallInvite);
       type <= static_cast<int>(CallControlType::CallGroupRelay); ++type) {
    kinds.push_back(calls::CallControlTypeToWire(static_cast<CallControlType>(type)));
  }
  // Signals taken up to two minutes old, their relay tier (an invite rings for a minute), and the summary's line.
  delivery::DeclareKinds(family, std::move(kinds));
  family.quiet = [](const ThreadMessage& message) { return !CallSummaryIsNews(message); };
  family.line = [](const ThreadMessage& message, const delivery::SystemControlLabels&) {
    return CallSummaryLineOf(message);
  };
  family.live = std::move(calls.has_active_local_call);
  return family;
}

calls::CallInboundPort MakeCallInboundPort(delivery::SystemControlRegistry& controls) {
  return {.bind = [&controls](calls::CallInbound calls) { controls.Bind(MakeCallControlFamily(std::move(calls))); },
          .unbind = [&controls]() { controls.Unbind(kFamilyName); }};
}

} // namespace pp::calls_binding
