#pragma once

#include "content/types/ContentRef.h"
#include "messaging/FileAsk.h"

#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "messaging/types/Names.h"

namespace pp::messaging {

/** How a reference's file is named in asks and offers: its blob id (version 2), else its content hash. */
AskedFile AskedFileOf(const ContentRef& fields);

/** A place a file offer gave: a node relay holding the blob, or a share link. */
struct OfferedPlace {
  std::string relay_id;
  std::string url;
  int64_t expires_at = 0;

  bool operator==(const OfferedPlace&) const = default;
};

/** The message an ask was made from on this device: fetched again when its offer comes. */
struct AskedMessage {
  std::string thread_id;
  std::string message_id;
};

/**
 * The asker's side of the file ask (projects/file-delivery DESIGN.md § The file ask): when the person may ask again,
 * and the places offers gave, kept beside the messages (never in their rows) until they expire. They are the fetch
 * ladder's step 5, newest first. In memory: a restart forgets them, and the person may ask again.
 *
 * Any thread.
 */
class FileOfferBook {
public:
  /** An ask once a day per file, unless the last offered place failed. */
  static constexpr int64_t kAskAgainMs = 24LL * 60 * 60 * 1000;
  /** An offer that names no end: kept as long as a share link lives (a week). */
  static constexpr int64_t kDefaultPlaceMs = 7LL * 24 * 60 * 60 * 1000;
  /** Files remembered at most (the oldest asked goes first). */
  static constexpr size_t kMaxFiles = 256;

  /** The person may ask about `file` now: never asked, a day since, or its last offered place failed. */
  bool MayAsk(const AskedFile& file, int64_t now_ms) const;
  void NoteAsked(const AskedFile& file, AskedMessage message, int64_t now_ms);
  /**
   * An offer arrived (from the sender's account, to every device of ours): a place is kept (once, however often the
   * notice comes). The message this device asked from, if it asked: to fetch it again now.
   */
  std::optional<AskedMessage> Take(const FileOffer& offer, int64_t now_ms);
  /** The places offered for `file` that have not expired or failed, newest first. */
  std::vector<OfferedPlace> Places(const AskedFile& file, int64_t now_ms) const;
  /** A place did not give the file: not tried again, and the person may ask again at once. */
  void PlaceFailed(const AskedFile& file, const OfferedPlace& place);
  /** The last answer about `file` that gave no place (gone, busy, cannot_place), for the person. */
  std::optional<FileOffer> LastRefusal(const AskedFile& file) const;

private:
  struct Entry {
    int64_t asked_at = 0;
    std::optional<AskedMessage> asked_from;
    std::vector<OfferedPlace> places; // oldest first
    bool last_place_failed = false;
    std::optional<FileOffer> refusal;
  };
  static std::string Key(const AskedFile& file);
  void Trim();

  mutable std::mutex mu_;
  std::map<std::string, Entry> entries_;
};

} // namespace pp::messaging
