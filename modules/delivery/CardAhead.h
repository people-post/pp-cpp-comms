#pragma once

#include "delivery/RelayRecords.h"
#include "delivery/types/RelayEnvelope.h"

#include "common/Error.h"

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {

/**
 * Our account card in a record of its own, to go before a message that has no room for it (RelayEnvelope::ahead): the
 * `device_list` notice, kept by a relay as long as a message. A device checks a message with its sender's card and
 * drops one it has no card for, so wherever the message goes the notice goes first, and into the same mailbox: whoever
 * hands an envelope to a relay or over a link hands over the pair (SendWithAhead).
 */
class CardAhead {
public:
  explicit CardAhead(RelayEnvelope notice) : notice_(std::move(notice)) {}
  const RelayEnvelope& Notice() const { return notice_; }
  /**
   * Leaves the notice at the relay `key` by `send`, unless it is there: a later try of the message, or another part of
   * it, does not leave it again. One at a time for each relay, so parts that go at once share one.
   */
  Roe<void> LeaveAt(const std::string& key, const std::function<Roe<void>(const RelayEnvelope&)>& send);

private:
  struct Place {
    std::mutex mutex; // held while the notice goes there
    bool left = false;
  };

  const RelayEnvelope notice_;
  std::mutex mutex_;                    // of the map alone
  std::map<std::string, Place> places_; // by relay; none is ever erased
};

/**
 * Hands `envelope` to the relay `key` by `send`, the notice ahead of it first unless that relay has it. The first
 * refusal is the answer, the notice's too: the message is not sent then.
 */
Roe<void> SendWithAhead(const RelayEnvelope& envelope, const std::string& key,
                        const std::function<Roe<void>(const RelayEnvelope&)>& send);

/**
 * A message's records (InRelayRecords), with our card beside its copies as `build(part, card_shown = false)` puts it, or,
 * when one of them is over what a relay keeps, all of them without it and with `card_ahead` before them. As
 * they are when even that does not make them fit, or `card_ahead` has none.
 */
Roe<std::vector<RelayEnvelope>> InRecordsWithCardAhead(
    size_t copies, const std::function<Roe<RelayEnvelope>(CopyRange part, bool card_shown)>& build,
    const std::function<Roe<std::shared_ptr<CardAhead>>()>& card_ahead);

} // namespace pp::delivery
