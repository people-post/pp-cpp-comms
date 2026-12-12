#pragma once

#include "amp/L1/Clock.h"
#include "live/LiveDataTrack.h"

#include <atomic>

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {

/** The path a data frame came on: a repair of its sender's messages goes back on it. */
enum class LiveDataVia : uint8_t { Relay, Pair };

/** One message of the data track, handed over as it came (never held for another). */
struct LiveDataMessage {
  /** Its sender's stream (the participant's, LiveSession::StreamIdOf). */
  uint32_t stream_id = 0;
  /** The application's data channel, 0–15. */
  uint8_t channel = 0;
  uint32_t seq = 0;
  std::vector<uint8_t> message;
};

/**
 * A session's data track as its paths share it (pp-specs traffic-classes TC009): the data channels the application
 * uses (they are subscribed and asked of the relay), the receiving end's gaps across both paths, and the application's
 * handlers. The paths open frames and hand them here (data threads); the owner steps it for its asks and losses.
 * Thread-safe; a handler runs on the thread that called (a data thread for a message, the owner for a loss), outside
 * the plane's lock.
 */
class LiveDataPlane {
public:
  using OnMessage = std::function<void(const LiveDataMessage&)>;
  using OnLost = std::function<void(const LiveDataLoss&)>;

  explicit LiveDataPlane(LiveDataTiming timing = {}) : timing_(timing), receiver_(timing) {}

  /**
   * The clock every time of the receiving end is on (lent; it outlives the plane). Without one, the times callers pass
   * are used (tests); with one, a path's own clock never mixes in.
   */
  void SetClock(const pp::adp::Clock* clock) { clock_.store(clock); }

  const LiveDataTiming& Timing() const { return timing_; }
  void SetHandlers(OnMessage on_message, OnLost on_lost);
  /** Told (any thread, once until the next Tick) when a frame left a gap: the owner should step soon. */
  void SetOnDue(std::function<void()> on_due);

  /** The application uses data channel `channel` (0–15): its frames are subscribed on each stream and carried. */
  void Enable(uint8_t channel);
  std::vector<uint8_t> Channels() const;
  bool Any() const;

  /**
   * A path opened a frame of data channel `channel` from `stream_id`: its payload (`plain`) decoded, a new message
   * handed to the application. False when it was no message (malformed, a duplicate, one given up).
   */
  bool OnFrame(LiveDataVia via, uint32_t stream_id, uint8_t channel, uint64_t instance, uint32_t seq,
               std::span<const uint8_t> plain, int64_t now_ms);

  /** What the owner's step sends: the gaps to ask for, by the path their senders' frames came on. */
  struct Asks {
    std::vector<LiveDataAsk> relay;
    std::vector<LiveDataAsk> pair;
  };
  /** The asks due now; the messages given up go to the application. `now_ms` is used only with no clock set. */
  Asks Tick(int64_t now_ms = 0);
  std::optional<int64_t> NextDueMs() const;
  /** How long until Tick has something to do (its clock's; with none, from `now_ms`). */
  std::optional<int64_t> NextDueInMs(int64_t now_ms = 0) const;
  /** `stream_id`'s `channel` is read from its first message on (LiveDataReceiver::FromFirst). */
  void FromFirst(uint32_t stream_id, uint8_t channel) { receiver_.FromFirst(stream_id, channel); }
  /** `stream_id`'s sender left. */
  void Forget(uint32_t stream_id);
  size_t Missing() const { return receiver_.Missing(); }

private:
  int64_t Now(const int64_t fallback) const {
    const pp::adp::Clock* clock = clock_.load();
    return clock ? clock->NowMs() : fallback;
  }

  const LiveDataTiming timing_;
  std::atomic<const pp::adp::Clock*> clock_{nullptr};
  LiveDataReceiver receiver_;
  mutable std::mutex mu_;
  OnMessage on_message_;
  OnLost on_lost_;
  std::function<void()> on_due_;
  bool due_told_ = false;
  std::set<uint8_t> channels_;
  std::map<uint32_t, LiveDataVia> via_;
};

} // namespace pp::live
