// Keys a person pastes or takes from a file someone gave them: a raw key, a key bundle (PskBundleCodec) and a key's
// fingerprint as it is shown. Each that is read is written and read again as the same.

#include "delivery/PskBundleCodec.h"
#include "delivery/PskFingerprint.h"
#include "delivery/testing/FuzzChecks.h"

#include <cstddef>
#include <cstdint>
#include <string>

using namespace pp::delivery;
using pp::delivery::testing::CheckReadsBack;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  const std::string text(reinterpret_cast<const char*>(data), size);
  CheckReadsBack(
      text, PskBundleCodec::DecodeRawBase64,
      [](const PskRawImport& key) -> pp::Roe<std::string> { return key.master_psk_b64; },
      [](const PskRawImport& read, const PskRawImport& again) {
        return read.master_psk == again.master_psk && read.master_psk_b64 == again.master_psk_b64;
      });
  CheckReadsBack(text, PskBundleCodec::ParseBundleJson, PskBundleCodec::SerializeBundle);
  CheckReadsBack(text, PskFingerprint::ParseDisplay,
                 [](const auto& digest) -> pp::Roe<std::string> { return PskFingerprint::FormatDisplay(digest); });
  return 0;
}
