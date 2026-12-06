#pragma once

#include "core/crypto/CryptoTypes.h"

#include "common/Error.h"
#include "delivery/types/Names.h"

namespace pp::delivery {

class CanonicalAad {
public:
  static Roe<ByteVector> Build(const AadFields& fields);
  static Roe<AadFields> Parse(const ByteVector& bytes);
};

} // namespace pp::delivery
