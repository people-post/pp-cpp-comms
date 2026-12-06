#pragma once

#include "core/crypto/CryptoTypes.h"

#include "common/Error.h"

#include <string>
#include "delivery/types/Names.h"

namespace pp::delivery {

/** BLAKE2b-256 fingerprint display (E011). */
class PskFingerprint {
public:
  static Roe<ByteVector> Compute(const ByteVector& master_psk);
  static std::string FormatDisplay(const ByteVector& digest);
  static Roe<ByteVector> ParseDisplay(std::string_view grouped_hex);
};

} // namespace pp::delivery
