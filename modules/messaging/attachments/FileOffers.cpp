#include "messaging/attachments/FileOffers.h"

#include "messaging/AttachmentCache.h"
#include "content/NodeRelayStore.h"
#include "content/RelayFile.h"
#include "delivery/types/StatedTime.h"
#include "core/crypto/blob/BlobId.h"
#include "delivery/ChatPayloadCodec.h"
#include "delivery/types/MessageRecordTypes.h"

#include <algorithm>
#include <utility>

#include "messaging/types/Names.h"

namespace pp::messaging {

AskedFile AskedFileOf(const ContentRef& fields) {
  if (fields.IsVersion2()) {
    return AskedFile{.blob_id = fields.blob_id.ToString()};
  }
  return AskedFile{.content_hash = AttachmentHashHex(fields.content_hash)};
}

std::string FileOfferBook::Key(const AskedFile& file) {
  return file.blob_id.empty() ? "hash:" + file.content_hash : file.blob_id;
}

bool FileOfferBook::MayAsk(const AskedFile& file, const int64_t now_ms) const {
  const std::lock_guard lock(mu_);
  auto found = entries_.find(Key(file));
  if (found == entries_.end() || found->second.asked_at == 0) {
    return true;
  }
  return found->second.last_place_failed || now_ms - found->second.asked_at >= kAskAgainMs;
}

void FileOfferBook::NoteAsked(const AskedFile& file, AskedMessage message, const int64_t now_ms) {
  {
    const std::lock_guard lock(mu_);
    Entry& entry = entries_[Key(file)];
    entry.asked_at = now_ms;
    entry.asked_from = message;
    entry.last_place_failed = false;
    Trim();
  }
  if (auto changed = AskChangedCallback()) {
    changed(message);
  }
}

int64_t FileOfferBook::AskedAt(const AskedFile& file) const {
  const std::lock_guard lock(mu_);
  auto found = entries_.find(Key(file));
  return found == entries_.end() ? 0 : found->second.asked_at;
}

std::optional<AskedMessage> FileOfferBook::Take(const FileOffer& offer, const int64_t now_ms) {
  std::optional<AskedMessage> asked;
  bool refused = false;
  {
    const std::lock_guard lock(mu_);
    asked = TakeLocked(offer, now_ms, refused);
  }
  if (refused && asked) {
    if (auto changed = AskChangedCallback()) {
      changed(*asked);
    }
  }
  return asked;
}

std::optional<AskedMessage> FileOfferBook::TakeLocked(const FileOffer& offer, const int64_t now_ms, bool& refused) {
  Entry& entry = entries_[Key(offer.file)];
  if (offer.result == FileOfferResult::Node || offer.result == FileOfferResult::Url) {
    const bool node = offer.result == FileOfferResult::Node;
    const int64_t longest_ms = node ? content::kFileHoldMs : content::kRelayFileLifetimeMs;
    OfferedPlace place{.relay_id = node ? offer.relay_id : "",
                       .url = node ? "" : offer.url,
                       .expires_at = offer.expires_at > 0 ? HeldEndMs(offer.expires_at, now_ms, longest_ms)
                                                          : now_ms + kDefaultPlaceMs};
    const bool known = std::any_of(entry.places.begin(), entry.places.end(), [&](const OfferedPlace& kept) {
      return kept.relay_id == place.relay_id && kept.url == place.url;
    });
    if (!known) {
      entry.places.push_back(std::move(place));
      entry.last_place_failed = false;
    }
    entry.refusal.reset();
  } else {
    entry.refusal = offer;
    refused = true;
  }
  std::optional<AskedMessage> asked = entry.asked_from;
  Trim();
  return asked;
}

std::vector<OfferedPlace> FileOfferBook::Places(const AskedFile& file, const int64_t now_ms) const {
  const std::lock_guard lock(mu_);
  std::vector<OfferedPlace> places;
  auto found = entries_.find(Key(file));
  if (found == entries_.end()) {
    return places;
  }
  for (auto it = found->second.places.rbegin(); it != found->second.places.rend(); ++it) {
    if (it->expires_at > now_ms) {
      places.push_back(*it);
    }
  }
  return places;
}

void FileOfferBook::PlaceFailed(const AskedFile& file, const OfferedPlace& place) {
  const std::lock_guard lock(mu_);
  auto found = entries_.find(Key(file));
  if (found == entries_.end()) {
    return;
  }
  std::vector<OfferedPlace>& places = found->second.places;
  places.erase(std::remove(places.begin(), places.end(), place), places.end());
  found->second.last_place_failed = true;
}

std::optional<FileOffer> FileOfferBook::LastRefusal(const AskedFile& file) const {
  const std::lock_guard lock(mu_);
  auto found = entries_.find(Key(file));
  return found == entries_.end() ? std::nullopt : found->second.refusal;
}

void FileOfferBook::SetOnAskChanged(std::function<void(const AskedMessage&)> callback) {
  const std::lock_guard lock(mu_);
  on_ask_changed_ = std::move(callback);
}

std::function<void(const AskedMessage&)> FileOfferBook::AskChangedCallback() const {
  const std::lock_guard lock(mu_);
  return on_ask_changed_;
}

void FileOfferBook::Trim() {
  while (entries_.size() > kMaxFiles) {
    auto oldest = std::min_element(entries_.begin(), entries_.end(),
                                   [](const auto& a, const auto& b) { return a.second.asked_at < b.second.asked_at; });
    entries_.erase(oldest);
  }
}

FileAskStanding FileAskStandingOf(const FileOfferBook& book, const ThreadMessage& row,
                                  const std::function<bool(const std::string& sender)>& sender_answers,
                                  const int64_t now_ms) {
  FileAskStanding standing;
  auto fields = ChatPayloadCodec::DecodeAttachmentJson(row.payload_json);
  if (!fields) {
    standing.why_not = FileAskBlocked::NotReceived;
    return standing;
  }
  standing.file = AskedFileOf(*fields);
  standing.asked_at = book.AskedAt(standing.file);
  standing.refusal = book.LastRefusal(standing.file);
  if (row.sender_contact_id.empty() || row.sender_contact_id == kLocalSelfContactId) {
    standing.why_not = FileAskBlocked::NotReceived;
  } else if (!sender_answers || !sender_answers(row.sender_contact_id)) {
    standing.why_not = FileAskBlocked::SenderCannotAnswer;
  } else if (!book.MayAsk(standing.file, now_ms)) {
    standing.why_not = FileAskBlocked::AskedToday;
  }
  return standing;
}

} // namespace pp::messaging
