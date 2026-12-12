#pragma once
// Where a media thread is, for a join that does not return (the engine's threads and the audio I/O's): its stage and
// since when, and a join that logs the stage once it has waited too long.

#include <atomic>
#include <cstdint>
#include <functional>
#include <thread>

namespace pp::media {

/** Where a media thread is (Stop hung joining one; which session was it in?). */
enum class MediaThreadStage : uint8_t {
  Idle,
  OpenDevices, // capture: audio leases open / reopen
  WaitCamera,  // video: no camera wanted / open yet
  OpenCamera,
  ConfigureEncoder,
  ResetEncoder,
  CloseCamera,
  SetBitrate,
  WaitFrame,
  Convert, // video: orient / crop / preview
  ReadMic,
  Encode,
  LockMedia, // waiting for the media mutex
  Mix,       // playout: decode + mix, under the media mutex
  Send,
  Sleep,
  Exiting,
};

const char* MediaThreadStageName(MediaThreadStage stage);

/** Steady clock, ms. */
int64_t MediaSteadyNowMs();

/** One media thread's current stage and since when (steady ms); relaxed stores from that thread. */
struct MediaThreadStageTracker {
  std::atomic<uint8_t> stage{static_cast<uint8_t>(MediaThreadStage::Idle)};
  std::atomic<int64_t> since_ms{0};

  void Set(MediaThreadStage next) {
    if (stage.load(std::memory_order_relaxed) == static_cast<uint8_t>(next)) {
      return;
    }
    stage.store(static_cast<uint8_t>(next), std::memory_order_relaxed);
    since_ms.store(MediaSteadyNowMs(), std::memory_order_relaxed);
  }
  const char* Name() const {
    return MediaThreadStageName(static_cast<MediaThreadStage>(stage.load(std::memory_order_relaxed)));
  }
  int64_t MsInStage() const { return MediaSteadyNowMs() - since_ms.load(std::memory_order_relaxed); }
  bool In(MediaThreadStage s) const { return stage.load(std::memory_order_relaxed) == static_cast<uint8_t>(s); }
};

/**
 * Joins `thread`. If it is still running after 1 s, runs `stuck` (once; e.g. lets the devices it is stuck in go); after
 * 2 s, logs the stage it is in ("<context> join_<name> slow stage=… since_ms=…", the MediaEngine log). Keeps waiting —
 * never detaches: the media threads use their owner's state, which the caller may free next.
 */
void JoinThreadWatched(std::thread& thread, const char* context, const char* name, const MediaThreadStageTracker& stage,
                       const std::function<void()>& stuck = nullptr);

} // namespace pp::media
