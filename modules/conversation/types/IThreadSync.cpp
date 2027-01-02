#include "conversation/types/IThreadSync.h"

#include <sodium.h>

#include <algorithm>
#include <array>
#include <limits>
#include "conversation/types/Names.h"

namespace pp::conversation {

uint64_t RemovedMessageDigest(const std::string_view message_id) {
  std::array<unsigned char, crypto_hash_sha256_BYTES> hash{};
  crypto_hash_sha256(hash.data(), reinterpret_cast<const unsigned char*>(message_id.data()), message_id.size());
  uint64_t digest = 0;
  for (size_t i = 0; i < sizeof(digest); ++i) {
    digest = digest << 8 | hash[i];
  }
  return digest;
}

Roe<uint64_t> IThreadSync::LastHeldInTurn(const std::string& thread_id, const SeqRangeQuery& query) const {
  SeqRangeQuery page = query;
  page.limit = 100;
  page.ascending = true;
  uint64_t next = std::max<uint64_t>(query.min_sender_seq.value_or(1), 1);
  while (true) {
    page.min_sender_seq = next;
    const auto rows = GetMessagesBySeqRange(thread_id, page);
    if (!rows) {
      return rows.error();
    }
    for (const ThreadMessage& row : *rows) {
      const uint64_t seq = row.sender_seq.value_or(0);
      if (seq > next) {
        return next - 1;
      }
      if (seq == next) {
        if (next == std::numeric_limits<uint64_t>::max()) {
          return next;
        }
        ++next;
      }
    }
    if (rows->size() < page.limit) {
      return next - 1;
    }
  }
}

} // namespace pp::conversation
