#pragma once

#include "content/types/ContentRef.h"
#include "core/net/BlobClient.h"
#include "messaging/FileAsk.h"
#include "messaging/attachments/HolderFetch.h"

#include "common/Error.h"

#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

#include "messaging/types/Names.h"

namespace pp::messaging {

/** What the answerer needs from the profile. */
struct FileAskAnswerPorts {
  /** This device answers asks to `to_device`: it is that device, or the main one when that device is not listed. */
  std::function<bool(const std::string& to_device)> answers;
  /**
   * The reference of the message asked about, when it is ours (sent by one of our devices) and the asker may read it:
   * the 1:1 peer, or a current member of its group, asking from a device its card lists. None: not answered.
   */
  std::function<std::optional<ContentRef>(const FileAsk& ask, const std::string& asker)> asked_reference;
  /**
   * The reference's bytes sealed again from our content store, with its own key and nonce (the same bytes: the same
   * blob), into a file the answerer removes when done. An error when the plaintext is no longer kept.
   */
  std::function<Roe<std::filesystem::path>(const ContentRef& fields)> reseal;
  /** Our store at a node relay we hold a registration on; null when it cannot be reached now. */
  NodeStoreLookup node_store;
  /** Uploads a sealed file to our HTTPS relay: its share link. None: no HTTPS store. */
  std::function<Roe<RelayFileUpload>(const std::filesystem::path& path, uint64_t bytes)> https;
  /** Sends an offer to the asker's account (an account copy on the control lane). */
  std::function<Roe<void>(const std::string& asker, const FileOffer& offer)> send_offer;
  std::function<int64_t()> now_ms;
};

/**
 * The sender's side of the file ask (projects/file-delivery DESIGN.md § The file ask): the file sealed again from our
 * content store and put where the asker can fetch it, a node relay in the ask's `can` that we hold a registration on
 * (a hold of ours, the bytes uploaded only if the node lacks them), else our HTTPS relay; then an offer to the asker's
 * account. One re-share per file, reused for later askers (and for an ask that comes again: the lane keeps asks a
 * week, longer than it remembers them). At most 20 re-shares and 500 MB a day; past that `busy`, with when to ask
 * again. The re-shares are remembered in memory: after a restart a node re-share costs a hold only (the node has the
 * bytes), an HTTPS one an upload.
 *
 * Answer blocks (a worker; answers go one at a time).
 */
class FileAskAnswerer {
public:
  static constexpr int kMaxResharesPerDay = 20;
  static constexpr uint64_t kMaxReshareBytesPerDay = 500ULL * 1000 * 1000;
  static constexpr int64_t kDayMs = 24LL * 60 * 60 * 1000;

  explicit FileAskAnswerer(FileAskAnswerPorts ports) : ports_(std::move(ports)) {}

  void Answer(const FileAsk& ask, const std::string& asker);
  /**
   * The message was deleted for everyone: its re-share, if one was made, is no longer answered with, and returned for
   * its place to be ended (FD010). Any thread.
   */
  std::optional<FileOffer> Forget(const std::string& message_id);
  /** The share link of each re-share on our HTTPS relay, by its message's id. Any thread. */
  std::map<std::string, std::string> PlacedOnHttps() const;

private:
  /** The answer for `ask` about `fields`: a re-share made now, reused, or why there is none. */
  FileOffer Offer(const FileAsk& ask, const ContentRef& fields, int64_t now_ms);
  std::optional<FileOffer> Reuse(const FileAsk& ask, int64_t now_ms) const;
  /** Seconds until a re-share of `bytes` fits the day's limits; 0: it fits now. */
  int64_t WaitForBudget(uint64_t bytes, int64_t now_ms);
  std::optional<FileOffer> PlaceOnNode(const FileAsk& ask, const ContentRef& fields,
                                       const std::filesystem::path& sealed, int64_t now_ms);
  std::optional<FileOffer> PlaceOnHttps(const FileAsk& ask, const std::filesystem::path& sealed, int64_t now_ms);

  FileAskAnswerPorts ports_;
  /** One answer at a time. */
  std::mutex answer_mu_;
  /** Guards the re-shares and the day's spend (an answer's upload runs outside it). */
  mutable std::mutex state_mu_;
  /** Re-shares by message id: the offer that placed the file. */
  std::map<std::string, FileOffer> reshares_;
  /** The day's re-shares: when, and how many bytes. */
  std::deque<std::pair<int64_t, uint64_t>> spent_;
};

} // namespace pp::messaging
