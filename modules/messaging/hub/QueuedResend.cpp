#include "messaging/hub/QueuedResend.h"

#include "delivery/types/MessageKinds.h"
#include "common/ValueJson.h"

#include <algorithm>
#include <utility>
#include <vector>
#include "messaging/types/Names.h"

namespace pp::messaging {

bool StoredResendAllowed(const Thread& thread, const ThreadMessage& message) {
  if (message.sender_contact_id != kLocalSelfContactId || message.sender_device || !message.relay_visible ||
      message.ai_invoke_mode || message.content_rml) {
    return false;
  }
  switch (message.content_type) {
    case ChatContentType::Text:
    case ChatContentType::Attachment:
    case ChatContentType::ContactCard:
    case ChatContentType::CryptoTx:
      break;
    default:
      return false;
  }
  return (thread.kind == ThreadKind::Direct && thread.channel == ThreadChannel::E2ePublic) ||
         (thread.kind == ThreadKind::Group && thread.group_id.has_value());
}

bool StoredFactResendAllowed(const Thread& thread, const ThreadMessage& message, const std::string& own_account) {
  const MessageKind* kind = KindOf(message);
  if (kind == nullptr || kind->category != MessageCategory::Fact || CarrierOf(*kind) != MessageCarrier::Stream) {
    return false;
  }
  const bool ours = message.sender_contact_id == kLocalSelfContactId ||
                    (!own_account.empty() && message.sender_contact_id == own_account);
  if (!ours || message.sender_device || !message.relay_visible) {
    return false;
  }
  if (const auto payload = TryParseObject(message.payload_json); !payload || payload->contains(kStoredShortKey)) {
    return false; // the row keeps less than was sent: sending it again would send less
  }
  return (thread.kind == ThreadKind::Direct && thread.channel == ThreadChannel::E2ePublic) ||
         (thread.kind == ThreadKind::Group && thread.group_id.has_value());
}

QueuedResumePlan PlanQueuedResume(const IThreadStore& store, const int64_t now_ms, const int64_t started_ms,
                                  const std::function<bool(const std::string& message_id)>& under_way,
                                  const std::string& own_account) {
  QueuedResumePlan plan;
  std::vector<std::pair<int64_t, QueuedRow>> resend; // with the time each was written: sent again in that order
  auto queued = store.ListPendingOutbox();
  if (!queued) {
    return plan;
  }
  for (const auto& [message_id, thread_id] : *queued) {
    if (under_way && under_way(message_id)) {
      continue; // already on its way in this process: never a second send beside it
    }
    auto thread = store.GetThread(thread_id);
    auto row = store.GetMessage(thread_id, message_id);
    if (!thread || !*thread || !row || !*row || (*row)->delivery != MessageDelivery::Pending ||
        (*row)->timestamp >= started_ms) {
      continue;
    }
    const bool fact = StoredFactResendAllowed(**thread, **row, own_account);
    if (!fact && !StoredResendAllowed(**thread, **row)) {
      continue;
    }
    // A Fact must arrive or expire at its lifetime (MessageKinds); a message the person sees, within a day.
    const MessageKind* kind = fact ? KindOf(**row) : nullptr;
    const int64_t max_age_ms = kind != nullptr ? RetryWindowMsOf(*kind) : kResumeQueuedMaxAgeMs;
    QueuedRow entry{.thread_id = thread_id, .message_id = message_id};
    if (now_ms - (*row)->timestamp > max_age_ms) {
      plan.give_up.push_back(std::move(entry));
    } else {
      resend.emplace_back((*row)->timestamp, std::move(entry));
    }
  }
  // The outbox lists by when each record was last written (a resend rewrites it): the chat's order is the messages'
  // own (they arrive in the order they were sent).
  std::stable_sort(resend.begin(), resend.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  for (auto& [at, row] : resend) {
    plan.resend.push_back(std::move(row));
  }
  return plan;
}

} // namespace pp::messaging
