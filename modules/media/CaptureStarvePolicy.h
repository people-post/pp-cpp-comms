#pragma once

#include <cstdint>
#include <optional>
#include "media/types/Names.h"

namespace pp::media {

/**
 * When a mic that delivers no PCM gets reopened (device test 2026-09-29).
 *
 * After ~500 ms without PCM the capture loop sends silence either way. An SDL device is reopened
 * then too (a wedged Android AudioRecord never recovers by itself). Voice processing (Apple VPIO)
 * starts slowly: opening takes 1.3–2.5 s on macOS and the first input can lag more than 500 ms.
 * Reopening it at 500 ms restarted it before it warmed up, and each reopen cost another ~2 s —
 * a loop that left the Mac mic silent for 15–60 s at the start of a session.
 */
struct CaptureStarvePolicy {
  /** No PCM this long: send silence (and reopen an SDL device). */
  static constexpr int64_t kSilenceAfterMs = 500;
  /** Voice processing gets this long after an open before a gap counts as starved. */
  static constexpr int64_t kVoiceWarmupMs = 3000;
  /** Past warm-up, a voice-processing gap this long is a stall (it delivers every ~85 ms). */
  static constexpr int64_t kVoiceStallMs = 1000;
  /** Starvation reopens only count as "in a row" until the unit has run this long after one. */
  static constexpr int64_t kVoiceHealthyMs = 5000;
  /** Starvation reopens are more than this apart: a reopen in flight takes a while to deliver PCM. */
  static constexpr int64_t kReopenMinGapMs = 2000;
  /** This many starvation reopens in a row: give up on voice processing for the session. */
  static constexpr int kVoiceMaxReopens = 3;
  /** A device with a mic of its own (AudioSession::HasOwnMic): exact zeros this long mean a silent mic, not a quiet
   *  room (a real mic is never exactly zero; mute is the engine's, the mic keeps recording). */
  static constexpr int64_t kSilentAfterMs = 2000;

  /**
   * Exact zeros for `zeros_ms`, `since_open_ms` after the device was (re)opened, `signal_since_open` whether any frame
   * since that open held a signal: a silent mic (G5: Android's AudioRecord after a route or mode change, or in the
   * background). Voice processing (projects/audio-resilience AR012) gates its output — while the far end talks, a
   * listener's capture can be exact zeros, and a reopen rebuilds the unit: a chop in what is heard. So its zeros count
   * only when it has given no signal at all since it opened (R4: a unit opened in the background gives zeros for its
   * life), past its warm-up.
   */
  static bool Silent(bool voice_processing, int64_t zeros_ms, bool signal_since_open, int64_t since_open_ms) {
    if (zeros_ms < kSilentAfterMs) {
      return false;
    }
    return !voice_processing || (!signal_since_open && since_open_ms >= kVoiceWarmupMs);
  }

  /** How long without PCM before a reopen, given how long ago the device was (re)opened. */
  static int64_t ReopenAfterMs(bool voice_processing, int64_t since_open_ms) {
    if (!voice_processing) {
      return kSilenceAfterMs;
    }
    return since_open_ms < kVoiceWarmupMs ? kVoiceWarmupMs : kVoiceStallMs;
  }

  /**
   * Whether a voice-processing unit RUNS is its callbacks' cadence, apart from what its input contains (the warm-up
   * above is about content: AR012's zeros before any signal). A unit that started without an error and has called
   * neither its render nor its input callback for this long is not running, whatever the warm-up (G19: the session
   * deactivated under it). A gating unit still calls back, so this never mistakes AR012's gate for a stop.
   */
  static constexpr int64_t kVoiceCallbackGapMs = 250;
  /** A unit that has not called back once since its start: not running after this long (a start's own lag). */
  static constexpr int64_t kVoiceFirstCallbackMs = 1000;

  /**
   * Whether the unit runs: `since_start_ms` after its start, its last callback `since_callback_ms` ago (none: not since
   * the start). True: it does not run; false: it runs; none: not known yet (no callback since a start that is younger
   * than kVoiceFirstCallbackMs).
   */
  static std::optional<bool> VoiceUnitStopped(const int64_t since_start_ms,
                                              const std::optional<int64_t> since_callback_ms) {
    if (!since_callback_ms) {
      return since_start_ms >= kVoiceFirstCallbackMs ? std::optional<bool>(true) : std::nullopt;
    }
    return *since_callback_ms >= kVoiceCallbackGapMs;
  }

  /** PCM arriving this long after an open ends a run of starvation reopens. */
  static bool HealthyAfterOpen(int64_t since_open_ms) { return since_open_ms >= kVoiceHealthyMs; }
};

} // namespace pp::media
