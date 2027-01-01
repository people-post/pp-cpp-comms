#pragma once

#include "conversation/types/IOwedCopyStore.h"

#include <map>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {

/** The owed copies in memory: what a device without a store of them has until it stops, and what tests use. */
class OwedCopyMemory : public IOwedCopyStore {
public:
  Roe<void> Put(const OwedCopy& copy) const override;
  Roe<std::vector<OwedCopy>> ListFor(const std::string& account_id) const override;
  Roe<std::vector<std::string>> ListAccounts() const override;
  Roe<void> Forget(const OwedCopy& copy) const override;
  Roe<void> ForgetBefore(int64_t before_ms) const override;

private:
  using Key = std::tuple<std::string, std::string, std::string>; // the account, the device, the message
  static Key KeyOf(const OwedCopy& copy) { return {copy.account_id, copy.device, copy.message_id}; }

  mutable std::mutex mutex_;
  mutable std::map<Key, OwedCopy> rows_;
};

} // namespace pp::conversation
