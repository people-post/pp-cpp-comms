// A page of a chat's history, from a peer or from a relay (whose messages are records: ParseRelayInboundRecord,
// RelayEnvelopeFromInboundRecord): ChatHistoryResponseFromJson, through common::TryParseObject. A page holds no more
// messages than it was sent.

#include "delivery/types/MessagingJson.h"

#include "common/ValueJson.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  const auto json = pp::common::TryParseObject(std::string(reinterpret_cast<const char*>(data), size));
  if (!json) {
    return 0;
  }
  const auto page = pp::delivery::ChatHistoryResponseFromJson(*json);
  if (!page) {
    return 0;
  }
  const auto* sent = json->getArray("messages");
  if (page->messages.size() > (sent ? sent->elements.size() : 0)) {
    std::abort();
  }
  return 0;
}
