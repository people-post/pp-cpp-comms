// Answer frames over Amp: a relay's to a call or a watch (ReadRelayAmpAnswer), a peer's to a file asked for or pushed
// (ChatBlobAnswers).

#include "common/ValueJson.h"
#include "delivery/testing/FuzzChecks.h"
#include "net_binding/AmpRelayTransport.h"
#include "net_binding/ChatBlobAnswers.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

using namespace pp::net_binding;

namespace {

bool SameAnswer(const RelayAnswer& read, const RelayAnswer& again) {
  return read.status == again.status && read.body == again.body;
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  const std::string frame(reinterpret_cast<const char*>(data), size);
  pp::delivery::testing::CheckReadsBack(
      frame, ReadRelayAmpAnswer,
      [](const RelayAnswer& answer) -> pp::Roe<std::string> {
        return "{\"status\":" + std::to_string(answer.status) + ",\"body\":" + answer.body + "}";
      },
      SameAnswer);

  const std::vector<uint8_t> body(data, data + size);
  const auto fetched = ReadChatBlobFetchAnswer(body);
  if (fetched && *fetched != body) {
    std::abort(); // a file is handed on as it came
  }
  if (body.empty() || body.front() != '{') {
    return 0;
  }
  const auto said = TryParseObject(frame);
  if (fetched && said && said->contains("ok")) {
    std::abort(); // what the peer says of the file is never the file
  }
  if (ReadChatBlobPushAnswer(body) && !(said && said->getIf<bool>("ok").value_or(false))) {
    std::abort(); // a push is done only when the peer says so
  }
  return 0;
}
