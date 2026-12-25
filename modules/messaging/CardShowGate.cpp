#include "messaging/CardShowGate.h"

#include "messaging/types/Names.h"

namespace pp::messaging {

bool CardShowGate::Allow(const std::string& account, const bool tied, const int64_t card_at, const int64_t mono_ms) {
  std::erase_if(shown_, [mono_ms](const auto& entry) { return mono_ms - entry.second.at_ms >= kCardShowGapMs; });
  while (!untied_ms_.empty() && mono_ms - untied_ms_.front() >= kCardShowWindowMs) {
    untied_ms_.pop_front();
  }
  if (const auto shown = shown_.find(account); shown != shown_.end() && card_at <= shown->second.card_at) {
    return false;
  }
  if (!tied) {
    if (untied_ms_.size() >= kUntiedCardShowsPerWindow) {
      return false;
    }
    untied_ms_.push_back(mono_ms);
  }
  shown_[account] = {.at_ms = mono_ms, .card_at = card_at};
  return true;
}

} // namespace pp::messaging
