#pragma once

#include "core/net/BlobClient.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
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
  /** The device of ours that sent it, when it was another one. */
  std::optional<std::string> sender_device;
  std::vector<uint8_t> content_hash;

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
    /** The relay's record (its word): the sealed bytes, when it was made, when it goes. None: the relay does not list it. */
    std::optional<RelayFileRecord> relay;
    /** None: no message of ours on this device names it. */
    std::optional<RelayFileMessage> message;
    /** Not a message's own copy but one placed again for someone who asked for the file (FileAskAnswerer); `message` is theirs. */
    bool placed_again = false;
    /** This device still holds the file itself: deleting the relay's copy loses nothing here. */
    bool held_here = false;
    /**
     * Who has not fetched it yet can ask for it, and this device places it again (FileAskAnswerer): held_here, and the ask
     * comes here (it was sent from this device, or from one of ours that is gone and this one speaks for). Their app has to
     * know how to ask, and a place to put it has to have room.
     */
    bool can_place_again = false;
  };
  /**
   * The files asked about, in the order asked; none asked about: every file the relay lists (at most
   * content::kRelayFileListCap, what one answer names), the oldest first.
   */
  std::vector<File> files;
  /** How full the relay says it is. */
  RelayFileUsage usage;
  /** The bytes the refused upload needs (AttachmentQuotaNeededBytes; 0: not said). */
  uint64_t needed_bytes = 0;
  /** What has to be deleted for them to fit, by the relay's usage; 0: they fit, or the relay names no quota. */
  uint64_t bytes_to_free = 0;
  /**
   * What our messages on this device say is there now: the files they name on this relay, sent within the time it keeps
   * one (content::kRelayFileLifetimeMs), each counted once; their bytes as sent, and when the oldest was sent (0: none).
   */
  size_t sent = 0;
  uint64_t sent_bytes = 0;
  int64_t oldest_sent_at_ms = 0;
};

/** What reading our messages against the relay's list goes by (AttachmentFetchWorkflow::OurRelayFiles). */
struct RelayFilesAsked {
  /** The relay's base URL: a share link at another one is another file. */
  std::string relay_base;
  /** Its complete files and its usage, as it answered. */
  RelayFileListResult listed;
  /** The files to say (a plan's blob_ids_to_delete); empty: every one listed. */
  std::vector<std::string> blob_ids;
  uint64_t needed_bytes = 0;
  /** The share link of each copy placed again for someone who asked, by its message's id (FileAskAnswerer::PlacedOnHttps). */
  std::map<std::string, std::string> placed_again;
  /** Whether this device holds the file of that content hash. */
  std::function<bool(const std::vector<uint8_t>& content_hash)> holds;
  /** Whether an ask for a file that this device of ours sent is answered here (OwnAccount::SpeaksFor). */
  std::function<bool(const std::string& device)> speaks_for;
};

} // namespace pp::messaging
