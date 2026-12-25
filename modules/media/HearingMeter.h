#pragma once
// The hearing check's read-out (audio-resilience B1, AR003): whether a remote stream's decoded audio carries one of
// the test tones, and how loud it is. A test or a lab node sends a tone per participant (kHearingToneHz); the other
// side's meter tells "hears A" from "packets flow". Reads one frequency's energy against the window's, and the level;
// nothing of the audio is kept or leaves the process.

#include <array>
#include <cstddef>
#include <cstdint>

namespace pp::media {

/** The test tones, one per participant: exact 10 Hz bins of a 100 ms window at 48 kHz, apart from each other. */
inline constexpr std::array<int, 8> kHearingToneHz{440, 560, 680, 800, 920, 1040, 1160, 1280};

class HearingMeter {
public:
  /** A window is 100 ms; a tone not seen for this long is no longer heard (a tone sent in bursts stays heard). */
  static constexpr int64_t kHoldMs = 600;

  struct Reading {
    /** The tone heard (one of kHearingToneHz), 0: none. */
    int tone_hz = 0;
    /** The last window's RMS, 0..1 of full scale. */
    float level = 0.f;
    /** Since when `tone_hz` has been what it is (util::MonotonicNowMs; 0: never fed). */
    int64_t since_ms = 0;
  };

  /**
   * Feeds 48 kHz mono samples, decoded or concealed, as they are played. After a gap with nothing fed for kHoldMs or
   * more, the meter starts afresh: the tone heard before the gap is no longer heard, and only a window of the new audio
   * can say a tone is.
   */
  void Feed(const int16_t* pcm, size_t samples, int64_t now_ms);
  /**
   * What is heard at `now_ms`. With nothing fed for kHoldMs the tone is no longer heard: the last one before the audio
   * stopped (a process the system suspended) is not read as heard until new audio comes.
   */
  Reading Read(int64_t now_ms) const;

private:
  static constexpr int kRate = 48000;
  static constexpr size_t kWindow = 4800;

  void EndWindow(int64_t now_ms);

  std::array<double, kHearingToneHz.size()> s1_{};
  std::array<double, kHearingToneHz.size()> s2_{};
  double energy_ = 0.0;
  size_t count_ = 0;
  int64_t last_seen_ms_ = 0;
  /** When samples were last fed (0: never). */
  int64_t last_fed_ms_ = 0;
  Reading reading_;
};

} // namespace pp::media
