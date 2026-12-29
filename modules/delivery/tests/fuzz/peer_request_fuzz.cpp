// What a peer asks over a direct channel: a page of a chat's history (ChatHistoryRequestFromJson) or a file
// (ChatBlobRequestFromJson), through common::TryParseObject. One that is read is written and read again as the same
// request.

#include "delivery/testing/FuzzChecks.h"
#include "delivery/types/MessagingJson.h"

#include "common/ValueJson.h"

#include <cstddef>
#include <cstdint>
#include <string>

using namespace pp::delivery;

namespace {

/** An unsigned request is written without its signed fields, a malformed extension area as none. */
template <typename Request>
bool Same(Request read, const Request& again) {
  if (read.signature.empty()) {
    read.auth_version.reset();
    read.requester_account_id.clear();
    read.requester_peer_id.clear();
    read.timestamp_ms = 0;
    read.ext = {};
  }
  read.ext_error.clear();
  return read == again;
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  const auto json = pp::common::TryParseObject(std::string(reinterpret_cast<const char*>(data), size));
  if (!json) {
    return 0;
  }
  testing::CheckReadsBack(*json, ChatHistoryRequestFromJson, ChatHistoryRequestToJson, Same<ChatHistoryRequest>);
  testing::CheckReadsBack(*json, ChatBlobRequestFromJson, ChatBlobRequestToJson, Same<ChatBlobRequest>);
  return 0;
}
