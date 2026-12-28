#pragma once

// How a system message is spelled: its payload names its control type and holds one detail string
// (`{"control_type":…,"detail":…}`; ChatPayloadCodec carries the two on the wire). Whoever hands delivery a message from
// outside its module makes it and reads it here, and spells none of it.

#include "delivery/types/MessageRecordTypes.h"
#include "delivery/types/SendRelayOptions.h"

#include <optional>
#include <string>
#include "delivery/types/Names.h"

namespace pp::delivery {

/** What a system message says. */
struct SystemMessage {
  /** Its kind's name (MessageKinds). */
  std::string control_type;
  /** What its owner encoded, a string to everyone else. */
  std::string detail;
  /** What an app that does not know the kind shows. */
  std::string words;
  /** Whose it is: an account, or kLocalSelfContactId. */
  std::string from;
};

/**
 * `said` as a message made now on this device, not yet sent. `message_id` empty: a new id, so each copy of one message
 * has its own (the outbox's retries and the receiver's dedupe go by it). `thread_id` empty: it is in no chat.
 */
ThreadMessage SystemMessageOf(const SystemMessage& said, const std::string& thread_id = {},
                              const std::string& message_id = {});

/** The detail of a system message (its type: ControlTypeOf, MessageKinds.h); none when it holds no detail string. */
std::optional<std::string> SystemDetailOf(const ThreadMessage& message);

/**
 * The options that send `message` as a line of its chat (its text goes beside them). `wake`: whether it wakes its
 * recipient, which its owner decides.
 */
SendRelayOptions SystemLineOptions(const ThreadMessage& message, bool wake);

} // namespace pp::delivery
