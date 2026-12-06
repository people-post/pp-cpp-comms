#pragma once

#include <optional>
#include <string>
#include "messaging/types/Names.h"

namespace pp::messaging {

// What the screens need to know of routing a message to the agent (capability-repos CR030; MessageRouter routes).

/** The error a send to the agent comes back with while the agent is busy: the screen queues the message. */
inline constexpr const char kAgentBusyError[] = "agent_busy";

/** The tool a `local_action` payload names (none: not one). */
std::optional<std::string> LocalActionTool(const std::optional<std::string>& user_payload);
/** A local action the agent runs on this device (open / start a conversation, search people), never relayed. */
bool IsAgentLocalActionPayload(const std::optional<std::string>& user_payload);

} // namespace pp::messaging
