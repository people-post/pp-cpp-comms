// A message as it arrives, from a peer over a direct channel or out of a relay's record: ParseRelayEnvelope, through
// common::TryParseObject. One that is read is written and read again as the same envelope.

#include "delivery/testing/FuzzChecks.h"
#include "delivery/types/MessagingJson.h"

#include "common/ValueJson.h"

#include <cstddef>
#include <cstdint>
#include <string>

using namespace pp::delivery;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  const auto json = pp::common::TryParseObject(std::string(reinterpret_cast<const char*>(data), size));
  if (!json) {
    return 0;
  }
  if (const auto envelope = ParseRelayEnvelope(*json); envelope && RelayEnvelopeNeedsUpdate(*envelope)) {
    return 0; // a newer app's: only its routing and numbering are read, and it is never written
  }
  testing::CheckReadsBack(*json, ParseRelayEnvelope, RelayEnvelopeToJson);
  return 0;
}
