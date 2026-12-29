// A group message's copy, once decrypted: GroupE2ePayloadCodec::DecodeCopyPlaintext — the group, how the sender's copy
// of it stands, and the message. One that is read is written as the same bytes.

#include "messaging/GroupE2ePayloadCodec.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <vector>

using pp::messaging::GroupE2ePayloadCodec;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  const std::vector<uint8_t> plaintext(data, data + size);
  const auto copy = GroupE2ePayloadCodec::DecodeCopyPlaintext(plaintext);
  if (!copy) {
    return 0;
  }
  const auto written = GroupE2ePayloadCodec::EncodeCopyPlaintext(copy->group_id, copy->chat_payload, copy->state);
  if (!written || *written != plaintext) {
    std::abort();
  }
  return 0;
}
