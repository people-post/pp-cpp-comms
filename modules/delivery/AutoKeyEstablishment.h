#pragma once

#include "core/crypto/CryptoTypes.h"
#include "core/crypto/HybridKem.h"

#include "common/Error.h"

#include <string>
#include "delivery/types/Names.h"

namespace pp::delivery {

struct AutoKeyEncapsulation {
  ByteVector master_psk;
  std::string key_init_b64;
};

/** Account ML-KEM-768 → master_psk for e2e_public. */
class AutoKeyEstablishment {
public:
  static Roe<ByteVector> DeriveMasterPskFromSharedSecret(const ByteVector& kem_shared_secret);
  static Roe<ByteVector> DeriveMasterPskFromKeyInit(const ByteVector& local_private_key,
                                                    const std::string& key_init_b64);
  /** `peer_public_key` is the recipient account or conversation ML-KEM-768 public key. */
  static Roe<AutoKeyEncapsulation> EncapsulateForRecipient(const ByteVector& peer_public_key);
  /** BLAKE2b-256 of decoded `key_init` bytes, lowercase hex (`key_init_hash`). */
  static Roe<std::string> HashKeyInitB64(const std::string& key_init_b64);
};

} // namespace pp::delivery
