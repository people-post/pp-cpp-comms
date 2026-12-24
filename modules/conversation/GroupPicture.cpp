#include "conversation/GroupPicture.h"

#include <algorithm>
#include <string>
#include <utility>
#include "conversation/types/Names.h"

namespace pp::conversation::group_picture {

namespace {

constexpr size_t kKeyBytes = 32;
constexpr size_t kNonceBytes = 24;

void PutU64(std::vector<uint8_t>& out, const uint64_t value) {
  for (int shift = 56; shift >= 0; shift -= 8) {
    out.push_back(static_cast<uint8_t>(value >> shift));
  }
}

/** Reads a value front to back; once a read runs past the end, every read fails. */
class Reader {
public:
  explicit Reader(const std::span<const uint8_t> bytes) : left_(bytes) {}

  std::optional<std::span<const uint8_t>> Take(const size_t count) {
    if (count > left_.size()) {
      return std::nullopt;
    }
    const std::span<const uint8_t> taken = left_.first(count);
    left_ = left_.subspan(count);
    return taken;
  }

  std::optional<uint8_t> U8() {
    const auto taken = Take(1);
    return taken ? std::optional<uint8_t>(taken->front()) : std::nullopt;
  }

  std::optional<uint64_t> U64() {
    const auto taken = Take(8);
    if (!taken) {
      return std::nullopt;
    }
    uint64_t value = 0;
    for (const uint8_t byte : *taken) {
      value = (value << 8) | byte;
    }
    return value;
  }

  bool Done() const { return left_.empty(); }

private:
  std::span<const uint8_t> left_;
};

bool IsPictureType(const uint8_t type) {
  switch (static_cast<content::PictureType>(type)) {
    case content::PictureType::Jpeg:
    case content::PictureType::Png:
    case content::PictureType::Webp:
      return true;
  }
  return false;
}

/** The `picture` part: the blob, its seal and its relays. */
bool ReadPicture(Reader& in, GroupPicture& out) {
  const auto type = in.U8();
  const auto id = in.Take(kBlobIdBytes);
  const auto length = in.U64();
  const auto key = in.Take(kKeyBytes);
  const auto nonce = in.Take(kNonceBytes);
  const auto relays = in.U8();
  if (!type || !id || !length || !key || !nonce || !relays) {
    return false;
  }
  const std::optional<BlobId> blob = BlobId::FromRaw(*id);
  if (!IsPictureType(*type) || !blob || *length > content::kMaxSealedPictureBytes || *relays > kMaxRelays) {
    return false;
  }
  for (uint8_t i = 0; i < *relays; ++i) {
    const auto raw = in.Take(kRelayIdBytes);
    const std::optional<RelayId> relay = raw ? RelayId::FromRaw(*raw) : std::nullopt;
    if (!relay) {
      return false;
    }
    out.relays.push_back(*relay);
  }
  out.picture = content::SealedPicture{.type = static_cast<content::PictureType>(*type),
                                       .blob_id = *blob,
                                       .blob_length = *length,
                                       .key = ByteVector(key->begin(), key->end()),
                                       .nonce = ByteVector(nonce->begin(), nonce->end())};
  return true;
}

std::optional<GroupPicture> In(const pp::ExtArea& area) {
  const pp::ExtArea::Entry* entry = area.Find(kExtType);
  return entry ? Decode(entry->value) : std::nullopt;
}

} // namespace

Roe<std::vector<uint8_t>> Encode(const GroupPicture& picture) {
  std::vector<uint8_t> out;
  PutU64(out, picture.version);
  out.push_back(picture.picture ? 1 : 0);
  if (picture.picture) {
    const content::SealedPicture& sealed = *picture.picture;
    if (sealed.key.size() != kKeyBytes || sealed.nonce.size() != kNonceBytes || picture.relays.size() > kMaxRelays) {
      return Error("A group picture has a 32-byte key, a 24-byte nonce and at most 4 relays");
    }
    out.push_back(static_cast<uint8_t>(sealed.type));
    out.insert(out.end(), sealed.blob_id.raw().begin(), sealed.blob_id.raw().end());
    PutU64(out, sealed.blob_length);
    out.insert(out.end(), sealed.key.begin(), sealed.key.end());
    out.insert(out.end(), sealed.nonce.begin(), sealed.nonce.end());
    out.push_back(static_cast<uint8_t>(picture.relays.size()));
    for (const RelayId& relay : picture.relays) {
      out.insert(out.end(), relay.raw().begin(), relay.raw().end());
    }
  }
  if (Decode(out) != picture) {
    return Error("Not a group picture an app can read back");
  }
  return out;
}

std::optional<GroupPicture> Decode(const std::span<const uint8_t> value) {
  Reader in(value);
  GroupPicture out;
  const auto version = in.U64();
  const auto has_picture = in.U8();
  if (!version || !has_picture || *has_picture > 1) {
    return std::nullopt;
  }
  out.version = *version;
  if (*has_picture == 1 && !ReadPicture(in, out)) {
    return std::nullopt;
  }
  if (!in.Done()) {
    return std::nullopt;
  }
  return out;
}

std::optional<GroupPicture> Of(const GroupChange& change) {
  return change.kind == GroupChangeKind::Rename ? In(change.ext) : std::nullopt;
}

std::optional<GroupPicture> Of(const GroupRosterStatement& statement) {
  return In(statement.ext);
}

Roe<pp::ExtArea> With(const pp::ExtArea& area, const GroupPicture& picture) {
  auto value = Encode(picture);
  if (!value) {
    return value.error();
  }
  std::vector<pp::ExtArea::Entry> entries = area.entries();
  std::erase_if(entries, [](const pp::ExtArea::Entry& entry) { return entry.type == kExtType; });
  entries.push_back({.type = kExtType, .value = std::move(*value)});
  auto with = pp::ExtArea::FromEntries(std::move(entries));
  if (!with) {
    return Error("The picture does not fit beside what the group already says");
  }
  return std::move(with.value());
}

} // namespace pp::conversation::group_picture
