#include "messaging/CardShowGate.h"

namespace pp::messaging {

bool CardShowGate::ShownTo(const std::string& account, const int64_t card_at, const int64_t mono_ms) const {
  const auto shown = shown_.find(account);
  return shown != shown_.end() && card_at <= shown->second.card_at && mono_ms - shown->second.at_ms < kCardShowGapMs;
}

bool CardShowGate::Allow(const std::string& account, const bool tied, const int64_t card_at, const int64_t mono_ms) {
  std::erase_if(shown_, [mono_ms](const auto& entry) { return mono_ms - entry.second.at_ms >= kCardShowGapMs; });
  while (!untied_ms_.empty() && mono_ms - untied_ms_.front() >= kCardShowWindowMs) {
    untied_ms_.pop_front();
  }
  if (ShownTo(account, card_at, mono_ms)) {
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

std::string CardShownMark(const int64_t card_at, const int64_t now_ms) {
  return "card_shown/" + std::to_string(card_at) + "/" + std::to_string(now_ms / kCardShowGapMs);
}

} // namespace pp::messaging
