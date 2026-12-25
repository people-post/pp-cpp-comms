#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <utility>

namespace pp::messaging {

/** One device is sent a copy of one message it asks for again no sooner than this (as long as a mark of it is kept). */
inline constexpr int64_t kCopyAnswerGapMs = 3 * 60 * 60 * 1000;
/** One account's devices are sent at most this many copies they ask for, and about this much, in kCopyAnswerDayMs. */
inline constexpr size_t kCopyAnswersPerDay = 250;
inline constexpr size_t kCopyAnswerBytesPerDay = 4 * 1024 * 1024;
inline constexpr int64_t kCopyAnswerDayMs = 24 * 60 * 60 * 1000;

/**
 * Whether to send a device the copy of a message it asks for (`copy_ask`): the same message to the same device once in
 * kCopyAnswerGapMs, and to its account no more than a day's part. Each account has its own, so none takes another's.
 * Counted before the copy is made; the tries of one that no relay takes yet are the same one. A refused ask leaves no
 * trace and puts nothing off.
 *
 * What is kept is what was sent, each until its time is over: for an account no more than two days' parts, where one day
 * ends and the next begins. Pure: the caller locks and gives the monotonic clock.
 */
class CopyAnswerGate {
public:
  /** True when `device` of `account` is to be sent its copy of `message_id` now (and it is counted). */
  bool Allow(const std::string& account, const std::string& device, const std::string& message_id, int64_t mono_ms);
  /** An earlier run had sent that copy: it goes out of the day's part, and is asked for in vain until its time is over. */
  void SentBefore(const std::string& account);
  /** That copy took `bytes` on a relay. */
  void Took(const std::string& account, size_t bytes);
  size_t Accounts() const { return days_.size(); }

private:
  struct Day {
    int64_t since_ms = 0;
    size_t copies = 0;
    size_t bytes = 0;
    std::map<std::pair<std::string, std::string>, int64_t> sent; // by message and device: when
  };
  std::map<std::string, Day> days_;
};

/**
 * What stands for "sent `device` its copy of `message_id`", kept under the asking account beside the ids of its control
 * messages (IControlLaneSeenStore) for as long as that keeps an entry: it outlives this run, which the gate does not. No
 * id can be one (CardShownMark).
 */
std::string CopySentMark(const std::string& message_id, const std::string& device);

} // namespace pp::messaging
