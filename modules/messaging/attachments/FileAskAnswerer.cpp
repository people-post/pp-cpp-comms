#include "messaging/attachments/FileAskAnswerer.h"

#include "common/Logger.h"
#include "content/RelayFile.h"
#include "messaging/attachments/FileOffers.h"

#include <algorithm>
#include <system_error>
#include "messaging/types/Names.h"

namespace pp::messaging {

namespace {

logging::Logger Log() {
  return logging::getLogger("FileAsk");
}

/** A re-share is reused only while it lasts at least this much longer: the asker still has to fetch it. */
constexpr int64_t kReuseMarginMs = 60LL * 60 * 1000;

/** Removes the sealed copy once the answer is made (the places have their own). */
struct RemoveWhenDone {
  std::filesystem::path path;
  ~RemoveWhenDone() {
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
  }
};

} // namespace

void FileAskAnswerer::Answer(const FileAsk& ask, const std::string& asker) {
  if (!ports_.answers || !ports_.answers(ask.to_device)) {
    return; // another device of ours answers
  }
  std::optional<ContentRef> fields = ports_.asked_reference ? ports_.asked_reference(ask, asker) : std::nullopt;
  if (!fields) {
    Log().info << "file ask not answered message_id=" << ask.message_id << ": not ours, or not the asker's to read";
    return;
  }
  if (AskedFileOf(*fields) != ask.file) {
    Log().info << "file ask not answered message_id=" << ask.message_id << ": another file";
    return;
  }
  const std::lock_guard lock(answer_mu_);
  const int64_t now_ms = ports_.now_ms ? ports_.now_ms() : 0;
  const FileOffer offer = Offer(ask, *fields, now_ms);
  Log().info << "file ask answered message_id=" << ask.message_id << " result=" << static_cast<int>(offer.result);
  if (!ports_.send_offer) {
    return;
  }
  if (auto sent = ports_.send_offer(asker, offer); !sent) {
    Log().warning << "file offer not sent message_id=" << ask.message_id << ": " << sent.error().message;
  }
}

FileOffer FileAskAnswerer::Offer(const FileAsk& ask, const ContentRef& fields, const int64_t now_ms) {
  FileOffer offer{.message_id = ask.message_id, .file = ask.file, .result = FileOfferResult::CannotPlace};
  const uint64_t bytes = fields.IsVersion2() ? fields.blob_length : fields.byte_length;
  {
    const std::lock_guard lock(state_mu_);
    if (std::optional<FileOffer> reused = Reuse(ask, now_ms)) {
      return *reused;
    }
    if (const int64_t wait_s = WaitForBudget(bytes, now_ms); wait_s > 0) {
      offer.result = FileOfferResult::Busy;
      offer.retry_after_s = wait_s;
      return offer;
    }
  }
  auto sealed = ports_.reseal ? ports_.reseal(fields) : Roe<std::filesystem::path>(Error("no content store"));
  if (!sealed) {
    Log().info << "file ask message_id=" << ask.message_id << ": no plaintext (" << sealed.error().message << ")";
    offer.result = FileOfferResult::Gone;
    return offer;
  }
  const RemoveWhenDone remove{*sealed};
  std::optional<FileOffer> placed;
  if (fields.IsVersion2()) {
    placed = PlaceOnNode(ask, fields, *sealed, now_ms);
  }
  if (!placed) {
    placed = PlaceOnHttps(ask, *sealed, now_ms);
  }
  if (!placed) {
    return offer;
  }
  const std::lock_guard lock(state_mu_);
  spent_.emplace_back(now_ms, bytes);
  reshares_[ask.message_id] = *placed;
  return *placed;
}

std::optional<FileOffer> FileAskAnswerer::Forget(const std::string& message_id) {
  const std::lock_guard lock(state_mu_);
  auto found = reshares_.find(message_id);
  if (found == reshares_.end()) {
    return std::nullopt;
  }
  FileOffer reshare = std::move(found->second);
  reshares_.erase(found);
  return reshare;
}

std::map<std::string, std::string> FileAskAnswerer::PlacedOnHttps() const {
  const std::lock_guard lock(state_mu_);
  std::map<std::string, std::string> links;
  for (const auto& [message_id, offer] : reshares_) {
    if (!offer.url.empty()) {
      links.emplace(message_id, offer.url);
    }
  }
  return links;
}

std::optional<FileOffer> FileAskAnswerer::Reuse(const FileAsk& ask, const int64_t now_ms) const {
  auto found = reshares_.find(ask.message_id);
  if (found == reshares_.end()) {
    return std::nullopt;
  }
  const FileOffer& kept = found->second;
  if (kept.file != ask.file || kept.expires_at <= now_ms + kReuseMarginMs) {
    return std::nullopt;
  }
  const bool reachable = (kept.result == FileOfferResult::Url && ask.can_https) ||
                         (kept.result == FileOfferResult::Node &&
                          std::find(ask.can_nodes.begin(), ask.can_nodes.end(), kept.relay_id) != ask.can_nodes.end());
  return reachable ? std::optional<FileOffer>(kept) : std::nullopt;
}

int64_t FileAskAnswerer::WaitForBudget(const uint64_t bytes, const int64_t now_ms) {
  while (!spent_.empty() && spent_.front().first + kDayMs <= now_ms) {
    spent_.pop_front();
  }
  // As the day's re-shares age out, one by one: the first moment this one fits (alone it always does).
  uint64_t total = 0;
  for (const auto& [at, spent] : spent_) {
    total += spent;
  }
  size_t count = spent_.size();
  int64_t fits_at = now_ms;
  for (auto it = spent_.begin();; ++it) {
    if (count < static_cast<size_t>(kMaxResharesPerDay) && (count == 0 || total + bytes <= kMaxReshareBytesPerDay)) {
      break;
    }
    fits_at = it->first + kDayMs;
    total -= it->second;
    --count;
  }
  return fits_at <= now_ms ? 0 : (fits_at - now_ms + 999) / 1000;
}

std::optional<FileOffer> FileAskAnswerer::PlaceOnNode(const FileAsk& ask, const ContentRef& fields,
                                                      const std::filesystem::path& sealed, const int64_t now_ms) {
  if (!ports_.node_store || ask.can_nodes.empty()) {
    return std::nullopt;
  }
  auto tree = BlobTreeOfFile(sealed);
  if (!tree || tree->id() != fields.blob_id) {
    Log().warning << "file ask message_id=" << ask.message_id << ": sealed again, the bytes are not the blob";
    return std::nullopt;
  }
  for (const std::string& relay_text : ask.can_nodes) {
    std::optional<RelayId> relay_id = RelayId::Parse(relay_text);
    std::shared_ptr<content::NodeRelayStore> store = relay_id ? ports_.node_store(*relay_id) : nullptr;
    if (!store) {
      continue; // not one we hold a registration on, or not reachable now
    }
    auto usage = store->Usage();
    if (!usage || !usage->outcome.ok() || !usage->answer || !content::CanHoldFile(*usage->answer, fields.blob_length)) {
      continue;
    }
    const int64_t until = content::FileHoldUntil(*usage->answer, now_ms);
    FileChunkSource source(sealed);
    auto put = store->Put(*tree, source, until);
    if (!put || !put->outcome.ok() || !put->complete) {
      Log().info << "file ask message_id=" << ask.message_id << ": not placed at " << relay_text;
      if (put && !put->complete) {
        (void)store->Release(fields.blob_id); // an unfinished upload is ours to end
      }
      continue;
    }
    return FileOffer{.message_id = ask.message_id,
                     .file = ask.file,
                     .result = FileOfferResult::Node,
                     .relay_id = relay_text,
                     .expires_at = until};
  }
  return std::nullopt;
}

std::optional<FileOffer> FileAskAnswerer::PlaceOnHttps(const FileAsk& ask, const std::filesystem::path& sealed,
                                                       const int64_t now_ms) {
  if (!ask.can_https || !ports_.https) {
    return std::nullopt;
  }
  std::error_code size_error;
  const uint64_t bytes = std::filesystem::file_size(sealed, size_error);
  if (size_error) {
    return std::nullopt;
  }
  auto uploaded = ports_.https(sealed, bytes);
  if (!uploaded || uploaded->url.empty()) {
    Log().info << "file ask message_id=" << ask.message_id << ": not placed on the HTTPS relay";
    return std::nullopt;
  }
  return FileOffer{.message_id = ask.message_id,
                   .file = ask.file,
                   .result = FileOfferResult::Url,
                   .url = uploaded->url,
                   .expires_at = now_ms + content::kRelayFileLifetimeMs};
}

} // namespace pp::messaging
