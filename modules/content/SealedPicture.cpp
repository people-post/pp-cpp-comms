#include "content/SealedPicture.h"

#include "content/AttachmentContentCipher.h"
#include "core/crypto/CryptoConstants.h"
#include "core/crypto/MessageCipher.h"

#include <algorithm>
#include <array>
#include <utility>
#include "content/types/Names.h"

namespace pp::content {

std::string_view PictureMime(const PictureType type) {
  switch (type) {
    case PictureType::Jpeg:
      return "image/jpeg";
    case PictureType::Png:
      return "image/png";
    case PictureType::Webp:
      return "image/webp";
  }
  return {};
}

std::optional<PictureType> PictureTypeOf(const std::span<const uint8_t> bytes) {
  const auto has = [&bytes](const size_t at, const auto& magic) {
    return bytes.size() >= at + magic.size() &&
           std::equal(magic.begin(), magic.end(), bytes.begin() + static_cast<std::ptrdiff_t>(at));
  };
  constexpr std::array<uint8_t, 3> kJpeg{0xFF, 0xD8, 0xFF};
  constexpr std::array<uint8_t, 8> kPng{0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
  constexpr std::array<uint8_t, 4> kRiff{'R', 'I', 'F', 'F'};
  constexpr std::array<uint8_t, 4> kWebp{'W', 'E', 'B', 'P'};
  if (has(0, kJpeg)) {
    return PictureType::Jpeg;
  }
  if (has(0, kPng)) {
    return PictureType::Png;
  }
  if (has(0, kRiff) && has(8, kWebp)) {
    return PictureType::Webp;
  }
  return std::nullopt;
}

Roe<SealedPictureBytes> SealPicture(const ByteVector& picture) {
  const auto type = PictureTypeOf(picture);
  if (!type) {
    return Error("Not a JPEG, PNG or WebP picture");
  }
  if (picture.size() + kAttachmentCipherOverheadBytes > kMaxSealedPictureBytes) {
    return Error("The picture is too large");
  }
  auto key = AttachmentContentCipher::GenerateContentKey();
  if (!key) {
    return key.error();
  }
  auto nonce = MessageCipher::GenerateNonce();
  if (!nonce) {
    return nonce.error();
  }
  // No associated data: the key is this picture's alone, and the blob id names these bytes.
  auto sealed = MessageCipher::Encrypt(*key, picture, {}, *nonce);
  if (!sealed) {
    return sealed.error();
  }
  return SealedPictureBytes{.picture = {.type = *type,
                                        .blob_id = BlobId::Of(sealed->ciphertext),
                                        .blob_length = sealed->ciphertext.size(),
                                        .key = std::move(*key),
                                        .nonce = std::move(*nonce)},
                            .sealed = std::move(sealed->ciphertext)};
}

Roe<ByteVector> SealAgain(const SealedPicture& picture, const ByteVector& opened) {
  if (picture.key.size() != kSessionKeySize) {
    return Error("Invalid picture key size");
  }
  auto sealed = MessageCipher::Encrypt(picture.key, opened, {}, picture.nonce);
  if (!sealed) {
    return sealed.error();
  }
  if (sealed->ciphertext.size() != picture.blob_length || BlobId::Of(sealed->ciphertext) != picture.blob_id) {
    return Error("The file is not this picture's");
  }
  return std::move(sealed->ciphertext);
}

Roe<ByteVector> OpenPicture(const SealedPicture& picture, const ByteVector& sealed) {
  if (sealed.empty() || sealed.size() > kMaxSealedPictureBytes || sealed.size() != picture.blob_length ||
      BlobId::Of(sealed) != picture.blob_id) {
    return Error("The picture's bytes are not the ones named");
  }
  if (picture.key.size() != kSessionKeySize) {
    return Error("Invalid picture key size");
  }
  auto opened = MessageCipher::Decrypt(picture.key, {.nonce = picture.nonce, .ciphertext = sealed}, {});
  if (!opened) {
    return opened.error();
  }
  if (PictureTypeOf(*opened) != picture.type) {
    return Error("The picture is not of the type named");
  }
  return opened;
}

std::vector<RelayId> RelaysToAsk(const std::span<const RelayId> named, const std::span<const RelayId> ours) {
  std::vector<RelayId> ask;
  for (const RelayId& relay : named) {
    if (std::find(ours.begin(), ours.end(), relay) != ours.end() &&
        std::find(ask.begin(), ask.end(), relay) == ask.end()) {
      ask.push_back(relay);
    }
  }
  return ask;
}

} // namespace pp::content
