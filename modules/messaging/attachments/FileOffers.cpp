#include "messaging/attachments/FileOffers.h"

#include "messaging/AttachmentCache.h"
#include "core/crypto/blob/BlobId.h"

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
  const std::lock_guard lock(mu_);
  Entry& entry = entries_[Key(file)];
  entry.asked_at = now_ms;
  entry.asked_from = std::move(message);
  entry.last_place_failed = false;
  Trim();
}

std::optional<AskedMessage> FileOfferBook::Take(const FileOffer& offer, const int64_t now_ms) {
  const std::lock_guard lock(mu_);
  Entry& entry = entries_[Key(offer.file)];
  if (offer.result == FileOfferResult::Node || offer.result == FileOfferResult::Url) {
    OfferedPlace place{.relay_id = offer.result == FileOfferResult::Node ? offer.relay_id : "",
                       .url = offer.result == FileOfferResult::Url ? offer.url : "",
                       .expires_at = offer.expires_at > 0 ? offer.expires_at : now_ms + kDefaultPlaceMs};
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

void FileOfferBook::Trim() {
  while (entries_.size() > kMaxFiles) {
    auto oldest = std::min_element(entries_.begin(), entries_.end(),
                                   [](const auto& a, const auto& b) { return a.second.asked_at < b.second.asked_at; });
    entries_.erase(oldest);
  }
}

} // namespace pp::messaging
