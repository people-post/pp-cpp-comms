#include "conversation/types/IThreadSync.h"

#include <algorithm>
#include <limits>
#include "conversation/types/Names.h"

namespace pp::conversation {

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
