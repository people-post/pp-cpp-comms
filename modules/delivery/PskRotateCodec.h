#pragma once

#include "core/crypto/CryptoTypes.h"
#include "delivery/types/MessageRecordTypes.h"

#include "common/Error.h"

#include <cstdint>
#include <string>
#include "delivery/types/Names.h"

namespace pp::delivery {

struct PskRotateDetail {
  std::string rotation_id;
  uint32_t new_epoch = 0;
  std::string wrap_kind;
  std::string thread_kem_pk_b64;
  std::string key_init_hash;

  bool operator==(const PskRotateDetail&) const = default;
};

class PskRotateCodec {
public:
  static bool IsPskRotateMessage(const ThreadMessage& message);
  static Roe<PskRotateDetail> Decode(const ThreadMessage& message);
  static Roe<std::string> EncodePayloadJson(const PskRotateDetail& detail);
  static Roe<void> Validate(const PskRotateDetail& detail);
  /** True if `left` wins a concurrent rotation (lexicographically greater `rotation_id`). */
  static bool RotationIdWins(const std::string& left, const std::string& right);
};

} // namespace pp::delivery
