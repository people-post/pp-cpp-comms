#include "messaging/CopyAnswerGate.h"

namespace pp::messaging {

bool CopyAnswerGate::Allow(const std::string& account, const std::string& device, const std::string& message_id,
                           const int64_t mono_ms) {
  for (auto entry = days_.begin(); entry != days_.end();) {
    Day& day = entry->second;
    std::erase_if(day.sent, [mono_ms](const auto& sent) { return mono_ms - sent.second >= kCopyAnswerGapMs; });
    if (mono_ms - day.since_ms >= kCopyAnswerDayMs) {
      day.copies = 0;
      day.bytes = 0;
      day.since_ms = mono_ms;
    }
    entry = day.copies == 0 && day.sent.empty() ? days_.erase(entry) : std::next(entry);
  }
  const auto known = days_.find(account);
  if (known != days_.end()) {
    const Day& day = known->second;
    if (day.copies >= kCopyAnswersPerDay || day.bytes >= kCopyAnswerBytesPerDay ||
        day.sent.contains({message_id, device})) {
      return false;
    }
  }
  Day& day = known != days_.end() ? known->second : days_[account];
  if (day.copies == 0) {
    day.since_ms = mono_ms;
  }
  ++day.copies;
  day.sent[{message_id, device}] = mono_ms;
  return true;
}

void CopyAnswerGate::SentBefore(const std::string& account) {
  if (const auto day = days_.find(account); day != days_.end() && day->second.copies > 0) {
    --day->second.copies;
  }
}

void CopyAnswerGate::Took(const std::string& account, const size_t bytes) {
  if (const auto day = days_.find(account); day != days_.end()) {
    day->second.bytes += bytes;
  }
}

std::string CopySentMark(const std::string& message_id, const std::string& device) {
  return "copy_sent/" + message_id + "/" + device;
}

} // namespace pp::messaging
