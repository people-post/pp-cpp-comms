#include "delivery/CardAhead.h"

#include "delivery/RelayRecords.h"
#include "delivery/types/MessagingJson.h"
#include "delivery/types/MessagingLimits.h"

#include <algorithm>
#include "delivery/types/Names.h"

namespace pp::delivery {

Roe<void> CardAhead::LeaveAt(const std::string& key, const std::function<Roe<void>(const RelayEnvelope&)>& send) {
  Place& place = [&]() -> Place& {
    std::lock_guard lock(mutex_);
    return places_[key];
  }();
  std::lock_guard lock(place.mutex);
  if (place.left) {
    return {};
  }
  auto sent = send(notice_);
  place.left = static_cast<bool>(sent);
  return sent;
}

Roe<void> SendWithAhead(const RelayEnvelope& envelope, const std::string& key,
                        const std::function<Roe<void>(const RelayEnvelope&)>& send) {
  if (envelope.ahead) {
    if (auto left = envelope.ahead->LeaveAt(key, send); !left) {
      return left;
    }
  }
  return send(envelope);
}

Roe<std::vector<RelayEnvelope>> InRecordsWithCardAhead(
    const size_t copies, const std::function<Roe<RelayEnvelope>(CopyRange part, bool card_shown)>& build,
    const std::function<Roe<std::shared_ptr<CardAhead>>()>& card_ahead) {
  auto beside = InRelayRecords(copies, [&build](const CopyRange part) { return build(part, false); });
  const auto over = [](const RelayEnvelope& record) { return RelayRecordBytes(record) > kMaxRelayRecordBytes; };
  if (!beside || std::none_of(beside->begin(), beside->end(), over) ||
      std::none_of(beside->begin(), beside->end(),
                   [](const RelayEnvelope& record) { return record.body.e2e.sender_card.has_value(); })) {
    return beside;
  }
  auto without = InRelayRecords(copies, [&build](const CopyRange part) { return build(part, true); });
  if (!without || std::any_of(without->begin(), without->end(), over)) {
    return beside;
  }
  const auto ahead = card_ahead();
  if (!ahead) {
    return beside;
  }
  for (RelayEnvelope& record : *without) {
    record.ahead = *ahead;
  }
  return without;
}

} // namespace pp::delivery
