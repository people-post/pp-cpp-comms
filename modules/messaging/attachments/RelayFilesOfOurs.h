#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>
#include "messaging/types/Names.h"

namespace pp::messaging {

/** A file on our files relay that a message of ours on this device names: the newest such message. */
struct RelayFileMessage {
  std::string thread_id;
  std::string message_id;
  int64_t sent_at_ms = 0;
  std::string filename;
  std::string mime;
  /** The file's size, as sent (the relay counts its sealed bytes, a little more). */
  uint64_t bytes = 0;
  /** How many messages of ours name it: deleting the relay's copy is felt in each. */
  size_t messages = 0;

  bool operator==(const RelayFileMessage&) const = default;
};

/**
 * Files on our files relay, by this device's own messages: what the relay says of them (their ids, sizes, dates and how
 * full it is) is the relay's word alone, and this is what a device can hold it against before a person deletes one.
 *
 * Whether each recipient has a file is not known here: nothing tells the sender that a file was fetched. A file sent from
 * a device whose copy of the message never came here, or before a history was cleared, is not known either.
 */
struct RelayFilesOfOurs {
  struct File {
    std::string blob_id;
    /** None: no message of ours on this device names it. */
    std::optional<RelayFileMessage> message;
    /** Not a message's own copy but one placed again for someone who asked for the file (FileAskAnswerer); `message` is theirs. */
    bool placed_again = false;

    bool operator==(const File&) const = default;
  };
  /** The files asked about, in the order asked. */
  std::vector<File> files;
  /**
   * What our messages on this device say is there now: the files they name on this relay, sent within the time it keeps
   * one (content::kRelayFileLifetimeMs), each counted once; their bytes as sent, and when the oldest was sent (0: none).
   */
  size_t sent = 0;
  uint64_t sent_bytes = 0;
  int64_t oldest_sent_at_ms = 0;
};

} // namespace pp::messaging
