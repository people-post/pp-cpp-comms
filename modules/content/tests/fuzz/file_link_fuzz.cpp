// What names a file elsewhere: a public object's tip (ParseCasPublicTip), a relay file's share link (RelayFileUrl) and
// the time the relay says it keeps it until (RelayFileGone). The input is the link, a line break, the time.

#include "content/CasLibrary.h"
#include "content/RelayFile.h"
#include "content/RelayFileUrl.h"
#include "core/crypto/CryptoUtil.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>

using namespace pp::content;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  const std::string input(reinterpret_cast<const char*>(data), size);
  if (const auto id = ParseCasPublicTip(input)) {
    const auto again = ParseCasPublicTip(FormatCasPublicTip(BytesToHex(*id)));
    if (!again || *again != *id) {
      std::abort();
    }
  }
  const size_t end = input.find('\n');
  const std::string url = input.substr(0, end);
  if (RelayFileUrl::Redacted(url).find('?') != std::string::npos) {
    std::abort(); // the token goes with the query
  }
  const std::string blob_id = RelayFileUrl::BlobIdOf(url);
  if (blob_id.empty()) {
    return 0;
  }
  if (RelayFileUrl::BlobIdOf(RelayFileUrl::Redacted(url)) != blob_id) {
    std::abort();
  }
  RelayFileListResult ours;
  ours.files.resize(1);
  ours.files[0].blob_id = blob_id;
  ours.files[0].expires_at = end == std::string::npos ? std::string() : input.substr(end + 1);
  constexpr int64_t kNow = 1'800'000'000'000;
  (void)RelayFileGone(url, kNow, kNow, &ours);
  return 0;
}
