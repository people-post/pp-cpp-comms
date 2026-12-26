#pragma once

#include "calls/CallControl.h"
#include "calls/CallSummaryRow.h"
#include "delivery/types/MessageRecordTypes.h"

#include <optional>
#include <string>
#include "calls_binding/types/Names.h"

namespace pp::calls_binding {

/**
 * A call's control as the records' message: a system message whose payload names its type and holds its detail
 * (`{"control_type":…,"detail":…}`). `message_id` empty: a new id, so each copy of one control has its own (the outbox's
 * retries and the receiver's dedupe go by it).
 */
delivery::ThreadMessage CallMessageOf(const calls::CallControl& control, const std::string& thread_id = {},
                                      const std::string& message_id = {});

/** The type of the call's control a message is; none when it is none, or of a type this release does not know. */
std::optional<calls::CallControlType> CallControlTypeOf(const delivery::ThreadMessage& message);
/** Its detail's JSON; none when it has none. */
std::optional<std::string> CallDetailOf(const delivery::ThreadMessage& message);
/** What the call's summary a message is says; none when it is none or cannot be read. */
std::optional<calls::CallSummaryDetail> CallSummaryOf(const delivery::ThreadMessage& message);

/** A call summary's transcript line; none when the message is no summary. */
std::optional<std::string> CallSummaryLineOf(const delivery::ThreadMessage& message);
/** A call summary as the transcript draws it; none when the message is no summary. */
std::optional<calls::CallSummaryRow> CallSummaryRowOf(const delivery::ThreadMessage& message);
/** A summary the reader should hear about (unread, notice): a call to them that they missed. */
bool CallSummaryIsNews(const delivery::ThreadMessage& message);

} // namespace pp::calls_binding
