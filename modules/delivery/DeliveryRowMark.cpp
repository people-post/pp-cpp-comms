#include "delivery/DeliveryRowMark.h"

#include <optional>
#include "delivery/types/Names.h"

namespace pp::delivery {

RowMarkResult ApplyOutcomeToRow(IMessageRows& store, const DeliveryOutcome& outcome, const bool still_under_way) {
  RowMarkResult result;
  if (outcome.thread_id.empty() || outcome.message_id.empty()) {
    return result; // the control lane: no row
  }
  if (outcome.ok) {
    auto before = store.GetMessage(outcome.thread_id, outcome.message_id);
    const bool was_delivered = before && *before && (*before)->delivery == MessageDelivery::Relayed;
    auto marked = store.UpdateMessageDelivery(outcome.thread_id, outcome.message_id, MessageDelivery::Relayed,
                                              outcome.transport, /*unless_delivered=*/false);
    result.changed = marked && *marked;
    result.delivered_now = result.changed && !was_delivered;
    return result;
  }
  if (outcome.retrying || outcome.others_decide || still_under_way) {
    return result; // still trying, or delivered by another request: the row is not failed by this one
  }
  auto row = store.GetMessage(outcome.thread_id, outcome.message_id);
  if (!row || !*row || (*row)->delivery == MessageDelivery::Relayed || (*row)->delivery == MessageDelivery::Failed) {
    return result;
  }
  auto marked = store.UpdateMessageDelivery(outcome.thread_id, outcome.message_id, MessageDelivery::Failed,
                                            std::nullopt, /*unless_delivered=*/true);
  result.changed = marked && *marked;
  result.failed = result.changed;
  return result;
}

} // namespace pp::delivery
