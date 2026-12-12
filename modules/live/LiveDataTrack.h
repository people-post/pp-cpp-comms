#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {

/**
 * The live session's data track (pp-specs traffic-classes TC009; contracts/media MEDIA_FRAMES § Data frames): an
 * application's small messages, each with a lifetime, on data channels 0–15 beside the session's audio and video. A lost
 * message is asked for again until its lifetime passes, then reported lost; messages are handed over as they come, never
 * held for one another. This file is the track's logic, on the caller's clock and with no I/O: the sender's numbering
 * and kept frames, the receiver's gaps. The session's paths seal, send and open.
 */

/** A message's bytes at most (the frame stays one small packet), and its lifetime's bounds. */
inline constexpr size_t kLiveDataMaxMessageBytes = 4096;
inline constexpr uint16_t kLiveDataMinLifetimeMs = 1;
inline constexpr uint16_t kLiveDataMaxLifetimeMs = 60000;

/** The plaintext a data frame seals: the message's lifetime (u16, big endian), then the message. */
std::vector<uint8_t> EncodeLiveDataPayload(uint16_t lifetime_ms, std::span<const uint8_t> message);

struct LiveDataPayload {
  uint16_t lifetime_ms = 0;
  std::vector<uint8_t> message;
};
/** None for a payload too short, a lifetime out of bounds, or a message too long. */
std::optional<LiveDataPayload> DecodeLiveDataPayload(std::span<const uint8_t> plain);

/** The track's pace: how long a gap may be a reorder, how often it is asked again, when a last message goes again. */
struct LiveDataTiming {
  /** A gap is asked for once this long passed without it (a frame merely reordered comes meanwhile). */
  int64_t reorder_wait_ms = 20;
  /** Asked again this often while missing. */
  int64_t reask_ms = 150;
  /** A channel's last frame goes once more this long after it, when nothing followed (its loss shows no gap). */
  int64_t tail_resend_ms = 100;
  /** The sender keeps at most this many bytes of frames for resend (the oldest go first). */
  size_t send_budget_bytes = 256 * 1024;
};

/**
 * The sending end of one path: each data channel's numbering (from 1, one per message) and its frames, sealed, kept
 * for their lifetime within the timing's budget, to send again when asked. Thread-safe.
 */
class LiveDataSender {
public:
  explicit LiveDataSender(LiveDataTiming timing = {}) : timing_(timing) {}

  /** The next message's seq on data channel `channel` (0–15). */
  uint32_t NextSeq(uint8_t channel);
  /** Keep `frame` (the sealed frame's bytes, as sent) for its lifetime. */
  void Keep(uint8_t channel, uint32_t seq, uint16_t lifetime_ms, std::vector<uint8_t> frame, int64_t now_ms);
  /** The kept frames of `seqs` on `channel` (those still within their lifetime), to send again. */
  std::vector<std::vector<uint8_t>> Resend(uint8_t channel, const std::vector<uint32_t>& seqs, int64_t now_ms);
  /** Each channel's last frame not followed for tail_resend_ms (once per frame), to send again. */
  std::vector<std::vector<uint8_t>> TailResends(int64_t now_ms);
  /** When TailResends next has one; nullopt: none waits. */
  std::optional<int64_t> NextDueMs() const;
  size_t KeptBytes() const;

private:
  struct Kept {
    uint8_t channel = 0;
    uint32_t seq = 0;
    int64_t sent_ms = 0;
    int64_t expires_ms = 0;
    std::vector<uint8_t> frame;
  };
  struct Channel {
    uint32_t next_seq = 1;
    /** The last frame's seq and when it went; the tail resend went for it. */
    uint32_t last_seq = 0;
    int64_t last_ms = 0;
    bool tail_sent = true;
  };
  void EvictLocked(int64_t now_ms);

  const LiveDataTiming timing_;
  mutable std::mutex mu_;
  std::map<uint8_t, Channel> channels_;
  std::vector<Kept> kept_; // oldest first
  size_t kept_bytes_ = 0;
};

/** Seqs of one sender's data channel to ask for again. */
struct LiveDataAsk {
  uint32_t stream_id = 0;
  uint8_t channel = 0;
  std::vector<uint32_t> seqs;
};

/** A message given up: its lifetime passed while it was missing. */
struct LiveDataLoss {
  uint32_t stream_id = 0;
  uint8_t channel = 0;
  uint32_t seq = 0;
};

/**
 * The receiving end: per sender (stream and instance) and data channel, which seqs came and which are missing. A new
 * message is handed over at once; a gap is asked for after the reorder wait and again while missing, and reported lost
 * once its lifetime (the frame's that showed it) has passed. A sender's first frame here starts its count (nothing
 * before it is asked for); another instance of the sender starts it again. Thread-safe.
 */
class LiveDataReceiver {
public:
  explicit LiveDataReceiver(LiveDataTiming timing = {}) : timing_(timing) {}

  /** A frame that opened: true when its message is new (hand it over), false for a duplicate or one given up. */
  bool OnFrame(uint32_t stream_id, uint8_t channel, uint64_t instance, uint32_t seq, uint16_t lifetime_ms,
               int64_t now_ms);

  struct Step {
    std::vector<LiveDataAsk> ask;
    std::vector<LiveDataLoss> lost;
  };
  /** What is due now: gaps to ask for (at most 64 seqs per ask), messages given up. */
  Step Tick(int64_t now_ms);
  std::optional<int64_t> NextDueMs() const;
  /**
   * `stream_id`'s `channel` counts from its first seq, not from where it is first heard: what came before its first
   * frame here is asked for (a joiner's first messages, sent before this device subscribed). Heard already: no change.
   */
  void FromFirst(uint32_t stream_id, uint8_t channel);
  /** `stream_id`'s sender left: its counts go. */
  void Forget(uint32_t stream_id);
  /** Missing seqs now, across senders (tests, health). */
  size_t Missing() const;

  /** A sender's channel holds at most this many gaps; beyond them the oldest are given up at once. */
  static constexpr size_t kMaxGapsPerChannel = 256;

private:
  struct Gap {
    int64_t noticed_ms = 0;
    int64_t asked_ms = 0; // 0: not yet
    uint16_t lifetime_ms = 0;
  };
  struct Track {
    uint64_t instance = 0;
    uint32_t highest = 0;
    /** Not heard yet, and asked from its first seq (FromFirst). */
    bool from_first = false;
    /** Seqs below `highest` still missing: one of them coming is new; any other seq below is a repeat or given up. */
    std::map<uint32_t, Gap> gaps;
  };
  /** (stream, channel) → its track. */
  using Key = uint64_t;
  static Key KeyOf(uint32_t stream_id, uint8_t channel) { return (uint64_t{stream_id} << 8) | channel; }

  const LiveDataTiming timing_;
  mutable std::mutex mu_;
  std::map<Key, Track> tracks_;
  std::vector<LiveDataLoss> overflow_lost_; // given up at once (too many gaps), reported at the next Tick
};

} // namespace pp::live
