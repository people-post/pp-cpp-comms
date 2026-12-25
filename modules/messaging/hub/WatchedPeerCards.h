#pragma once

#include "core/people/PeerCards.h"

#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include "messaging/types/Names.h"

namespace pp::messaging {

/**
 * The kept cards' rows with one place that sees a card change what we know of an account, whichever way it came (a
 * message, the directory, a contact card, a group's bundle). Everything else goes to the rows as it is.
 */
class WatchedPeerCards final : public IPeerCardStore {
public:
  /** `rows` must outlive this. */
  explicit WatchedPeerCards(IPeerCardStore& rows) : rows_(rows) {}

  /**
   * `wants(account)` is asked first, and only for an account it wants is the row read and compared; `changed(account)`
   * then runs once the new row is kept. Both run under the kept cards' lock: quick, and never back into the cards (post).
   */
  void Watch(std::function<bool(const std::string& account_id)> wants,
             std::function<void(const std::string& account_id)> changed) {
    std::lock_guard lock(mutex_);
    wants_ = std::move(wants);
    changed_ = std::move(changed);
  }

  Roe<std::optional<PeerCardRecord>> Get(const std::string& account_id) const override { return rows_.Get(account_id); }
  Roe<std::vector<PeerCardRecord>> List() const override { return rows_.List(); }
  Roe<void> Put(const PeerCardRecord& record) override {
    std::lock_guard lock(mutex_); // held across the calls: Watch({}, {}) returns once none runs
    const std::string& account = record.keys.account_id;
    if (!wants_ || !wants_(account)) {
      return rows_.Put(record);
    }
    const auto before = rows_.Get(account);
    auto put = rows_.Put(record);
    if (put && changed_ && !(before && *before && **before == record)) {
      changed_(account);
    }
    return put;
  }
  Roe<int64_t> Floor(const std::string& account_id) const override { return rows_.Floor(account_id); }
  Roe<void> RaiseFloors(const std::vector<PeerCardFloor>& floors) override { return rows_.RaiseFloors(floors); }
  Roe<std::vector<PeerCardFloor>> Floors() const override { return rows_.Floors(); }

private:
  IPeerCardStore& rows_;
  std::mutex mutex_;
  std::function<bool(const std::string&)> wants_;
  std::function<void(const std::string&)> changed_;
};

} // namespace pp::messaging
