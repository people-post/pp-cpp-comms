#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <string>

namespace pp::messaging {

/** An account is sent our card on its word (a card ask, a lane message it could not read) again no sooner than this. */
inline constexpr int64_t kCardShowGapMs = 10 * 60 * 1000;
/** Accounts we have no tie with are sent it at most this many times per kCardShowWindowMs, all together. */
inline constexpr size_t kUntiedCardShowsPerWindow = 8;
inline constexpr int64_t kCardShowWindowMs = 60 * 1000;

/**
 * Whether to send an account our card because of what it sent us: once per account per kCardShowGapMs, and again at once
 * when ours is newer than the one it was sent. An account we have no tie with (not a contact, no group shared) also takes
 * one of kUntiedCardShowsPerWindow, which the others neither take nor wait for. Counted when the card is handed over: the
 * tries of one that no relay takes yet are the same one.
 *
 * An entry is forgotten when its gap is over, never before. So there are at most as many as accounts we have a tie with,
 * and of the rest as many as the window lets in within a gap. Pure: the caller locks and gives the monotonic clock.
 */
class CardShowGate {
public:
  /** True when `account` is to be sent our card, issued at `card_at`, now (and it is counted). */
  bool Allow(const std::string& account, bool tied, int64_t card_at, int64_t mono_ms);
  /** Whether `account` was sent that card within the gap: a first look that counts nothing. */
  bool ShownTo(const std::string& account, int64_t card_at, int64_t mono_ms) const;
  size_t Size() const { return shown_.size(); }

private:
  struct Shown {
    int64_t at_ms = 0;
    int64_t card_at = 0;
  };
  std::map<std::string, Shown> shown_;
  std::deque<int64_t> untied_ms_; // within the window, oldest first
};

/**
 * What stands for "sent our card issued at `card_at`" in the ten minutes of the wall clock around `now_ms`, kept under the
 * account beside the ids of its control messages (IControlLaneSeenStore): that outlives this run, which the gate does
 * not. A received message's id holds letters, digits, '-' and '_' (ParseRelayEnvelope), so none is ever a mark.
 *
 * With the clock set forward or back it is another ten minutes: a card more, or none until these are over.
 */
std::string CardShownMark(int64_t card_at, int64_t now_ms);

} // namespace pp::messaging
