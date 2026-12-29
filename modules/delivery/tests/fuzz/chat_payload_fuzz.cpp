// What a message says, once it is decrypted: ChatPayloadValidator::DecodeValidated, text, spans, files, cards and the
// system messages' two strings. One that is read is stored (ChatPayloadCodec::EncodeToRow) and read again as the same
// message; an annotation but for its text, which is only for a reader that shows an annotation as words
// (ChatPayloadCodec::EncodeAnnotation fills or empties it).

#include "delivery/ChatPayloadCodec.h"
#include "delivery/ChatPayloadValidator.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  const auto message = pp::delivery::ChatPayloadValidator::DecodeValidated(std::vector<uint8_t>(data, data + size));
  if (!message) {
    return 0;
  }
  const auto row = pp::delivery::ChatPayloadCodec::EncodeToRow(*message);
  if (!row) {
    std::abort();
  }
  const auto again = pp::delivery::ChatPayloadCodec::DecodeToMessageFields(*row);
  const bool same_text =
      message->content_type == pp::delivery::ChatContentType::Annotation || (again && again->text == message->text);
  if (!again || again->content_type != message->content_type || !same_text ||
      again->payload_json != message->payload_json || again->target_message_id != message->target_message_id) {
    std::abort();
  }
  return 0;
}
