#pragma once

#include "calls/ICallSessionReader.h"
#include "live/hub/LiveHopPlanning.h"

#include <optional>
#include "calls/types/Names.h"

namespace pp::calls {

/** Live's hop planning reads a call's planned hop here: the one calls' invite named, from the session record. */
inline LiveHopPlanning::PlannedHopOf PlannedHopOfSessions(const ICallSessionReader& sessions) {
  return [&sessions](const LiveSessionId& call_id) -> std::optional<LivePlannedHop> {
    auto session = sessions.LoadSession(call_id);
    if (!session || !session->has_value()) {
      return std::nullopt;
    }
    return (*session)->planned_hop;
  };
}

} // namespace pp::calls
