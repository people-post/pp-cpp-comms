#pragma once

#include "delivery/types/RelayEnvelope.h"
#include "common/Error.h"

#include <functional>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {

/** `n` items, from `first` on: a part of a message's copies. */
struct CopyRange {
  size_t first = 0;
  size_t count = 0;
};

/**
 * One message's copies for a person's devices as relay records. `build` makes the signed envelope of a part of `copies`
 * copies. All in one when that fits a record (kMaxRelayRecordBytes), as most do. Else in several, each filled in the
 * order of the copies: a device takes the record that has its copy and passes over the others, as it does today when a
 * sibling's copy went over a link. A copy too large for a record by itself has one of its own, and the relay's answer to
 * it stands (a refusal for its size is final: OutboxRetryAgain). `build` is also asked for parts that are then not sent, so
 * an order key may go unused: they come from the clock and rise by any step. The first error of `build` is the answer.
 */
Roe<std::vector<RelayEnvelope>> InRelayRecords(size_t copies,
                                               const std::function<Roe<RelayEnvelope>(CopyRange part)>& build);

} // namespace pp::delivery
