#include "delivery/RelayRecords.h"

#include "delivery/types/MessagingJson.h"
#include "delivery/types/MessagingLimits.h"

#include <optional>
#include <utility>

namespace pp::delivery {

Roe<std::vector<RelayEnvelope>> InRelayRecords(const size_t copies,
                                               const std::function<Roe<RelayEnvelope>(CopyRange part)>& build) {
  std::vector<RelayEnvelope> records;
  auto whole = build({.first = 0, .count = copies});
  if (!whole) {
    return whole.error();
  }
  if (copies < 2 || RelayRecordBytes(*whole) <= kMaxRelayRecordBytes) {
    records.push_back(std::move(*whole));
    return records;
  }
  for (size_t first = 0; first < copies;) {
    std::optional<RelayEnvelope> fits;
    size_t count = 1;
    for (; first + count <= copies; ++count) {
      auto part = build({.first = first, .count = count});
      if (!part) {
        return part.error();
      }
      if (fits && RelayRecordBytes(*part) > kMaxRelayRecordBytes) {
        break;
      }
      const bool full = RelayRecordBytes(*part) > kMaxRelayRecordBytes;
      fits = std::move(*part);
      if (full) {
        ++count; // one copy larger than a record
        break;
      }
    }
    records.push_back(std::move(*fits));
    first += count - 1;
  }
  return records;
}

} // namespace pp::delivery
