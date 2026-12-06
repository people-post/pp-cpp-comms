#include "messaging/AgentRouting.h"

#include "common/ValueJson.h"
#include "messaging/types/Names.h"

namespace pp::messaging {

std::optional<std::string> LocalActionTool(const std::optional<std::string>& user_payload) {
  if (!user_payload || user_payload->empty()) {
    return std::nullopt;
  }
  const auto doc = TryParseObject(*user_payload);
  if (!doc || doc->getString("type").value_or("") != "local_action") {
    return std::nullopt;
  }
  return doc->getString("tool").value_or("");
}

bool IsAgentLocalActionPayload(const std::optional<std::string>& user_payload) {
  const auto tool = LocalActionTool(user_payload);
  return tool && (*tool == "open_conversation" || *tool == "start_conversation" || *tool == "search_people");
}

} // namespace pp::messaging
