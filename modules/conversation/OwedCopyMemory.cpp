#include "conversation/OwedCopyMemory.h"

#include <algorithm>
#include <utility>
#include "conversation/types/Names.h"

namespace pp::conversation {
namespace {

bool Older(const OwedCopy& a, const OwedCopy& b) {
  return std::tie(a.sent_at, a.message_id, a.account_id, a.device) <
         std::tie(b.sent_at, b.message_id, b.account_id, b.device);
}

} // namespace

Roe<void> OwedCopyMemory::Put(const OwedCopy& copy) const {
  if (copy.account_id.empty() || copy.device.empty() || copy.message_id.empty()) {
    return Error("an owed copy names its account, device and message");
  }
  std::lock_guard lock(mutex_);
  if (!rows_.try_emplace(KeyOf(copy), copy).second) {
    return {};
  }
  const auto keep_newest = [this](const size_t most, const auto& counts) {
    std::vector<OwedCopy> kept;
    for (const auto& [key, row] : rows_) {
      if (counts(row)) {
        kept.push_back(row);
      }
    }
    std::sort(kept.begin(), kept.end(), Older);
    for (size_t n = 0; n + most < kept.size(); ++n) {
      rows_.erase(KeyOf(kept[n]));
    }
  };
  keep_newest(kMaxOwedToDevice,
              [&](const OwedCopy& row) { return row.account_id == copy.account_id && row.device == copy.device; });
  if (rows_.size() > kMaxOwedCopies) {
    keep_newest(kMaxOwedCopies, [](const OwedCopy&) { return true; });
  }
  return {};
}

Roe<std::vector<OwedCopy>> OwedCopyMemory::ListFor(const std::string& account_id) const {
  std::vector<OwedCopy> out;
  std::lock_guard lock(mutex_);
  for (const auto& [key, row] : rows_) {
    if (row.account_id == account_id) {
      out.push_back(row);
    }
  }
  std::sort(out.begin(), out.end(), Older);
  return out;
}

Roe<std::vector<std::string>> OwedCopyMemory::ListAccounts() const {
  std::vector<std::string> out;
  std::lock_guard lock(mutex_);
  for (const auto& [key, row] : rows_) { // by account first
    if (out.empty() || out.back() != row.account_id) {
      out.push_back(row.account_id);
    }
  }
  return out;
}

Roe<void> OwedCopyMemory::Forget(const OwedCopy& copy) const {
  std::lock_guard lock(mutex_);
  rows_.erase(KeyOf(copy));
  return {};
}

Roe<void> OwedCopyMemory::ForgetBefore(const int64_t before_ms) const {
  std::lock_guard lock(mutex_);
  std::erase_if(rows_, [&](const auto& entry) { return entry.second.sent_at < before_ms; });
  return {};
}

} // namespace pp::conversation
