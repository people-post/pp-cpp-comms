#pragma once

#include "delivery/types/IMessageRows.h"
#include "delivery/DeliveryOutbox.h"

#include "delivery/types/Names.h"

namespace pp::delivery {

/**
 * What a send's outcome does to the transcript row it carries: a message shows "queued" while the outbox still tries
 * and "failed" only once it gives up, so
 * - a failure the outbox tries again after (`retrying`) leaves the row as it is (queued);
 * - a delivery marks it delivered (one copy or member out is enough);
 * - a final failure marks it failed — unless another request of the same message decides: one that was under way, or
 *   being told as delivered, when this one ended (DeliveryOutcome::others_decide), or one under way now
 *   (`still_under_way`: a re-send) — and never over a delivered row nor over one already failed (so it is failed, and
 *   its reason told, once).
 * It reads the row, then marks it: the caller runs one at a time, or two outcomes of a message may both be its first.
 */
struct RowMarkResult {
  /** The row's stored state changed. */
  bool changed = false;
  /** It changed to failed now: its reason is told (the "did not go out" line). */
  bool failed = false;
  /** It is delivered now and was not before: the first copy out (what follows a delivery happens once). */
  bool delivered_now = false;
};

RowMarkResult ApplyOutcomeToRow(IMessageRows& store, const DeliveryOutcome& outcome, bool still_under_way);

} // namespace pp::delivery
