#pragma once

#include "common/ExtArea.h"
#include "core/crypto/RelayId.h"
#include "core/crypto/blob/BlobId.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
#include "content/types/Names.h"

namespace pp::content {

/** The reference's wire forms (projects/file-delivery FD001). */
inline constexpr uint8_t kContentRefVersion1 = 1;
inline constexpr uint8_t kContentRefVersion2 = 2;
/** Version 2's `seal` this app knows: one XChaCha20-Poly1305 over the whole file (AttachmentContentCipher). */
inline constexpr uint8_t kContentSealWholeFile = 1;
/** Version 2's cap on `holders`. */
inline constexpr size_t kContentRefMaxHolders = 4;

/**
 * A file by reference (the records plane's, for messages and posts alike): where its ciphertext is (`url`: a relay
 * file's share link, empty when it went peer-direct), what it is (`mime`, `filename`, `byte_length` of the plaintext),
 * its content hash, and the key and nonce that open it (AttachmentContentCipher). A chat message carries one as its
 * attachment.
 *
 * Version 2 (projects/file-delivery DESIGN § The reference, version 2) adds the store's view of the sealed bytes: their
 * blob id and length, a hint of the node relays the sender put them on, and an extension area. Its seal is always
 * `kContentSealWholeFile` here, with `content_key` the seal's key and `blob_nonce` its parameters: a reference with a
 * seal, a blob id scheme or a critical entry this app does not know never becomes a ContentRef (the message is kept as
 * received and shown as a newer app's).
 */
struct ContentRef {
  std::string url;
  std::string mime;
  std::string filename;
  uint64_t byte_length = 0;
  std::vector<uint8_t> content_hash;
  std::vector<uint8_t> content_key;
  std::vector<uint8_t> blob_nonce;

  /** `kContentRefVersion1` or `kContentRefVersion2`: the fields below are version 2's. */
  uint8_t version = kContentRefVersion1;
  /** The sealed bytes' id in a store. Every copy, wherever it comes from, is checked against it. */
  ::pp::core::BlobId blob_id;
  /** The sealed bytes' size: the length bound into `blob_id`. */
  uint64_t blob_length = 0;
  /**
   * A hint: the node relays the sender put the blob on when it sent, in the order to try (at most 4). A reader asks no
   * other relay on its own; a place learned later is as good. Empty is valid.
   */
  std::vector<::pp::core::RelayId> holders;
  /** The reference's extension area, kept as received (no entry is defined yet). */
  ::pp::ExtArea ext;

  bool IsVersion2() const { return version == kContentRefVersion2; }
};

} // namespace pp::content
