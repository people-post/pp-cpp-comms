#pragma once

#include "calls/CallControl.h"

#include "common/Error.h"

#include <optional>
#include <string>
#include "calls/types/Names.h"

namespace pp::calls {

/**
 * A call's line in a chat (its summary, `CallSummary`), as calls write it: a port of calls' own (`calls_binding` answers it).
 * Which line, and what of an earlier one it keeps, is calls' to say. Any thread.
 */
class ICallLines {
public:
  virtual ~ICallLines() = default;
  /**
   * The detail of the line kept in `chat_id` as `record_id`; none when there is none; empty when there is one that cannot be
   * read. An error when the chat could not be read.
   */
  virtual Roe<std::optional<std::string>> Kept(const std::string& chat_id, const std::string& record_id) const = 0;
  /** Lines can be sent from here. False: each is kept on this device alone (a host with no chat stream). */
  virtual bool Sends() const { return true; }
  /**
   * Sends `line` into `chat_id`, where all its people's devices read it; `wake`: it is news to the reader. An error: it did not
   * go, and nothing was kept.
   */
  virtual Roe<void> Send(const std::string& chat_id, const CallControl& line, bool wake) = 0;
  /** Keeps `line` in `chat_id` on this device alone, in place of the one kept as `record_id`; empty: a line of its own. */
  virtual Roe<void> Keep(const std::string& chat_id, const CallControl& line, const std::string& record_id) = 0;
};

} // namespace pp::calls
