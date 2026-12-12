#pragma once
// A call between engines in one process for the audio-resilience tests (B1, B3): each participant is a MediaEngine on
// its own FaultDeviceBackend, its mic playing its own test tone, and each one's packets reach every other one as a
// relay would (its own stream id). The hearing check reads who hears whom; the fault scripts break their devices.

#include "media/MediaDeviceArbiter.h"
#include "media/MediaEngine.h"
#include "media/testing/FaultDeviceBackend.h"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace pp::media::media_testing {

class AudioCallRig {
public:
  struct Participant {
    FaultScript script;
    std::unique_ptr<MediaDeviceArbiter> devices;
    std::unique_ptr<MediaEngine> engine;
    /** Its tone (kHearingToneHz[index]) and the stream id the others receive it on. */
    int tone_hz = 0;
    uint32_t stream_id = 0;
  };

  /** `count` participants (2..8); none started. */
  explicit AudioCallRig(size_t count, FaultBackendOptions options = {});
  ~AudioCallRig();
  AudioCallRig(const AudioCallRig&) = delete;
  AudioCallRig& operator=(const AudioCallRig&) = delete;

  Participant& At(size_t index) { return *participants_[index]; }
  size_t Size() const { return participants_.size(); }

  /** Starts participant `index`'s duplex session (session id "call:<index>"); returns its error, empty on success. */
  std::string Start(size_t index);
  /** Starts every participant. */
  std::string StartAll();
  /** Stops participant `index` (a hang-up) and waits, at most `budget`, for its cleanup. */
  bool Stop(size_t index, std::chrono::milliseconds budget = std::chrono::seconds(5));

  /** `listener` hears `speaker`'s tone now (the hearing check of `listener`'s stream from `speaker`). */
  bool Hears(size_t listener, size_t speaker) const;
  /** Waits until Hears(listener, speaker) is `heard`, at most `within`. */
  bool WaitHears(size_t listener, size_t speaker, std::chrono::milliseconds within, bool heard = true) const;
  /** Every pair hears each other, within `within`. */
  bool WaitAllHearEachOther(std::chrono::milliseconds within) const;

private:
  struct Delivery {
    size_t from = 0;
    MediaPacket packet;
  };

  void Deliver();

  FaultBackendOptions options_;
  std::vector<std::unique_ptr<Participant>> participants_;
  std::mutex mu_;
  std::condition_variable cv_;
  std::deque<Delivery> queue_;
  bool stopping_ = false;
  std::thread relay_;
};

} // namespace pp::media::media_testing
