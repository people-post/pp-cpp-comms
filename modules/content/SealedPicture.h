#pragma once

#include "core/crypto/CryptoTypes.h"
#include "core/crypto/RelayId.h"
#include "core/crypto/blob/BlobId.h"

#include "common/Error.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>
#include "content/types/Names.h"

namespace pp::content {

/** A small picture's file type. The numbers are written on the wire: never changed or reused. */
enum class PictureType : uint8_t { Jpeg = 1, Png = 2, Webp = 3 };

/** `image/jpeg`, `image/png` or `image/webp`. */
std::string_view PictureMime(PictureType type);

/** The type the bytes themselves say (their first bytes); nullopt for anything else, whatever a sender calls it. */
std::optional<PictureType> PictureTypeOf(std::span<const uint8_t> bytes);

/** A small picture's sealed bytes are at most this long: one chunk of a store, a 512-pixel picture. */
inline constexpr uint64_t kMaxSealedPictureBytes = 128 * 1024;

/** A small picture as a blob in a relay's store: which one, and what opens it. */
struct SealedPicture {
  PictureType type = PictureType::Jpeg;
  /** The sealed bytes' id and length. */
  BlobId blob_id;
  uint64_t blob_length = 0;
  /** XChaCha20-Poly1305's key and nonce, made for this picture alone. */
  ByteVector key;
  ByteVector nonce;
  bool operator==(const SealedPicture&) const = default;
};

struct SealedPictureBytes {
  SealedPicture picture;
  ByteVector sealed;
};

/** Seal a picture file's bytes under a fresh key. Refused: bytes that are no JPEG, PNG or WebP, or too long sealed. */
Roe<SealedPictureBytes> SealPicture(const ByteVector& picture);

/**
 * The sealed bytes of `picture` once more, from the file it opens to: the same bytes, so the same blob. Refused: a file
 * that is not that picture's. For whoever puts the blob again without having kept it sealed.
 */
Roe<ByteVector> SealAgain(const SealedPicture& picture, const ByteVector& opened);

/**
 * Open sealed bytes fetched for `picture`: their length and id are the ones named, the seal opens, and what is inside
 * is of the named type. The picture is still a file from outside: whoever decodes it bounds its pixels.
 */
Roe<ByteVector> OpenPicture(const SealedPicture& picture, const ByteVector& sealed);

/**
 * The relays to ask for a blob without being told to: those of `named` (a sender's word, best first) that are also in
 * `ours`, in `named`'s order, each once. A relay learns the address of whoever asks it, so a name alone is never enough.
 */
std::vector<RelayId> RelaysToAsk(std::span<const RelayId> named, std::span<const RelayId> ours);

} // namespace pp::content
