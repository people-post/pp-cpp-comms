#pragma once

#include "calls/CallTypes.h"

#include <cstdint>
#include <optional>
#include <string>
#include "calls/types/Names.h"

namespace pp::calls {

/**
 * One message of a call's control, or a call's line in a chat (`CallSummary`), as calls write and read it: what it is and its
 * detail (CallControlCodec). What carries it is not calls' to know: calls_binding turns it into the records' message, and that
 * message's bytes are the wire's.
 */
struct CallControl {
  CallControlType type = CallControlType::CallInvite;
  /** The detail's JSON, as CallControlCodec writes it for `type`. */
  std::string detail_json;
  /** Plain words, shown where nothing draws the message itself. */
  std::string words;
  /** The account it is from: this device's own on one that goes out, its verified sender's on one that came. */
  std::string from;
  bool operator==(const CallControl&) const = default;
};

/** One that came: from someone the carrier knows it is from, and when. */
struct InboundCallControl {
  CallControl control;
  /** The carrier's id for it, for the log. */
  std::string id;
  /** When its sender says it was sent (Unix ms); 0: not said. */
  int64_t sent_at_ms = 0;
  /** The relay's times: when it took the message, and its clock when it handed it over. None: no relay said. */
  std::optional<int64_t> relay_created_at_ms;
  std::optional<int64_t> relay_server_time_ms;
};

} // namespace pp::calls
