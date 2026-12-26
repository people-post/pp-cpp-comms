#pragma once

#include "calls/CallTypes.h"

#include <string>
#include "calls/types/Names.h"

namespace pp::calls {

/** A call summary's line in words, from the reader's side; `ours`: this user started the call (a 1:1's). */
std::string CallSummaryLine(const CallSummaryDetail& summary, bool ours);

/**
 * A call summary as the transcript draws it (2026-10-23): an icon for voice / video, the duration
 * or a one-word outcome, on the starter's side of the chat like a message. `ours` = this user
 * started the call (the row sits right); `connected` = it had a duration (else drawn muted). The
 * words are the app's: the row says which outcome, the GUI says it.
 */
struct CallSummaryRow {
  /** The one-word outcome when there is no duration. */
  enum class Outcome { Connected, NoAnswer, Missed, Cancelled, Declined, DeclinedByPeer, Failed };
  bool ours = false;
  bool video = false;
  bool connected = false;
  /** A group call (the row leads with that). */
  bool group = false;
  Outcome outcome = Outcome::Failed;
  /** "m:ss" / "h:mm:ss" when connected; empty otherwise. */
  std::string duration;
};
/** `ours`: this user sent the summary (a 1:1's starter does); a group's says itself who started it. */
CallSummaryRow CallSummaryRowOf(const CallSummaryDetail& summary, bool ours);

/**
 * Whether a summary is news to the side that did not start the call: a 1:1 call that never reached it (missed,
 * cancelled, failed). Its reader counts it; its starter's send wakes the callee with it.
 */
bool CallSummaryIsNewsToCallee(const CallSummaryDetail& summary);

} // namespace pp::calls
