#pragma once

#include "delivery/types/SystemControl.h"
#include "conversation/types/ThreadRecordTypes.h"

#include "common/Error.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "messaging/types/Names.h"

namespace pp::messaging {

inline constexpr const char kFileAskFamily[] = "file_ask";
inline constexpr const char kFileOfferFamily[] = "file_offer";

/**
 * Which file a notice is about: a version 2 reference's `blob_id` (STORE.md's text form), or a version 1 one's
 * `content_hash` (hex) in its place (projects/file-delivery DESIGN.md § The notices). Exactly one is set.
 */
struct AskedFile {
  std::string blob_id;
  std::string content_hash;

  bool operator==(const AskedFile&) const = default;
};

/**
 * A reader who could not get a file asks the sender's account to put it where the reader can fetch it (DESIGN.md
 * § The file ask). On the control lane to the sender's account, kept a week: the asked device may be off for days.
 */
struct FileAsk {
  std::string message_id;
  /** The group the message went to; empty for a direct chat. */
  std::string group_id;
  AskedFile file;
  /** The device that sent the message: it answers (or the account's main device, when it is no longer listed). */
  std::string to_device;
  /** The asking device. */
  std::string from_device;
  /** Where the asker can fetch from: an HTTPS relay's link, and the node relays it can reach now. */
  bool can_https = false;
  std::vector<std::string> can_nodes;
};

/** What the answerer did with an ask. */
enum class FileOfferResult { Node, Url, Gone, Busy, CannotPlace };

/** The answer to a file ask, to the asker's account (all its devices learn the place). */
struct FileOffer {
  std::string message_id;
  AskedFile file;
  FileOfferResult result = FileOfferResult::CannotPlace;
  /** Node: the relay that holds the blob. */
  std::string relay_id;
  /** Url: the share link. */
  std::string url;
  /** Node, Url: when the place ends (Unix ms). */
  int64_t expires_at = 0;
  /** Busy: when to ask again. */
  int64_t retry_after_s = 0;

  bool operator==(const FileOffer&) const = default;
};

namespace file_ask {

Roe<ThreadMessage> BuildAsk(const FileAsk& ask);
/** The ask a notice carries; nullopt when it is not one; an error when it is a broken one. */
Roe<std::optional<FileAsk>> ParseAsk(const ThreadMessage& notice);
Roe<ThreadMessage> BuildOffer(const FileOffer& offer);
Roe<std::optional<FileOffer>> ParseOffer(const ThreadMessage& notice);

/**
 * The families that take asks and offers off the control lane, each kept a week (the lane's week tier): `on_ask(ask,
 * asker_account)`, `on_offer(offer, answerer_account)`. A week-lane message may come again after the lane's seen ids
 * are gone, so both handlers are idempotent: an ask answered once is answered with the same re-share; an offer kept
 * once is kept once.
 */
SystemControlFamily MakeAskFamily(std::function<void(FileAsk ask, std::string asker_account)> on_ask);
SystemControlFamily MakeOfferFamily(std::function<void(FileOffer offer, std::string answerer_account)> on_offer);

} // namespace file_ask
} // namespace pp::messaging
