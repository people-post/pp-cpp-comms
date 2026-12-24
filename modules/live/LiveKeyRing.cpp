#include "live/LiveKeyRing.h"

#include <algorithm>
#include <utility>
#include "live/types/Names.h"

namespace pp::live {

void LiveKeyRing::Install(const uint32_t epoch, ByteVector key, const int64_t now_ms,
                          const std::vector<uint32_t>& hold_for) {
  std::lock_guard lock(mutex_);
  if (key.empty() ||
      std::any_of(keys_.begin(), keys_.end(), [&key](const Held& held) { return held.key.key == key; })) {
    return;
  }
  Prune(now_ms);
  const bool first = keys_.empty();
  const uint64_t id = ++last_id_;
  keys_.push_back(Held{Key{epoch, std::move(key), id}});
  if (first) {
    sealing_id_ = id;
    return;
  }
  if (hold_for.empty()) {
    SealWith(id, now_ms);
    return;
  }
  // Ours: the old key seals on until the others hold this one (a newer rotation's hold replaces an older one's).
  hold_ = Hold{id, now_ms + kSealHoldMaxMs, std::set<uint32_t>(hold_for.begin(), hold_for.end())};
}

LiveKeyRing::Key LiveKeyRing::Current(const int64_t now_ms) {
  std::lock_guard lock(mutex_);
  MaybeEndHold(now_ms);
  for (const Held& held : keys_) {
    if (held.key.id == sealing_id_) {
      return held.key;
    }
  }
  return {};
}

std::vector<LiveKeyRing::Key> LiveKeyRing::ForOpen(const int64_t now_ms) const {
  std::lock_guard lock(mutex_);
  std::vector<Key> keys;
  for (auto it = keys_.rbegin(); it != keys_.rend(); ++it) {
    if (now_ms < it->open_until_ms) {
      keys.push_back(it->key);
    }
  }
  return keys;
}

void LiveKeyRing::NoteOpened(const uint32_t stream_id, const uint64_t key_id, const int64_t now_ms) {
  std::lock_guard lock(mutex_);
  if (!hold_ || key_id < hold_->key_id) {
    return;
  }
  hold_->waiting.erase(stream_id);
  MaybeEndHold(now_ms);
}

void LiveKeyRing::MaybeEndHold(const int64_t now_ms) {
  if (hold_ && (hold_->waiting.empty() || now_ms >= hold_->until_ms)) {
    SealWith(hold_->key_id, now_ms);
  }
}

void LiveKeyRing::SealWith(const uint64_t key_id, const int64_t now_ms) {
  hold_.reset();
  sealing_id_ = key_id;
  for (Held& held : keys_) {
    if (held.key.id < key_id && held.open_until_ms == kOpen) {
      held.open_until_ms = now_ms + kPreviousEpochGraceMs;
    }
  }
  Prune(now_ms);
  while (keys_.size() > kKeysKept && keys_.front().key.id < sealing_id_) {
    keys_.erase(keys_.begin());
  }
}

void LiveKeyRing::Prune(const int64_t now_ms) {
  keys_.erase(
      std::remove_if(keys_.begin(), keys_.end(), [&](const Held& held) { return held.open_until_ms <= now_ms; }),
      keys_.end());
}

} // namespace pp::live
