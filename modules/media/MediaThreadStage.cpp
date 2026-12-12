#include "media/MediaThreadStage.h"
#include "common/Logger.h"

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <utility>

namespace pp::media {

namespace {

/** A join still waiting after this runs its `stuck` step (inside I4's 2 s: no device hostage). */
constexpr auto kJoinStuckAfter = std::chrono::milliseconds(1000);
/** A join still waiting after this logs which stage the thread is in, then keeps waiting. */
constexpr auto kJoinStageWarnAfter = std::chrono::milliseconds(2000);

logging::Logger& EngineLog() {
  static logging::Logger log = logging::getLogger("MediaEngine");
  return log;
}

} // namespace

const char* MediaThreadStageName(const MediaThreadStage stage) {
  switch (stage) {
    case MediaThreadStage::Idle:
      return "idle";
    case MediaThreadStage::OpenDevices:
      return "open_devices";
    case MediaThreadStage::WaitCamera:
      return "wait_camera";
    case MediaThreadStage::OpenCamera:
      return "open_camera";
    case MediaThreadStage::ConfigureEncoder:
      return "configure_encoder";
    case MediaThreadStage::ResetEncoder:
      return "reset_encoder";
    case MediaThreadStage::CloseCamera:
      return "close_camera";
    case MediaThreadStage::SetBitrate:
      return "set_bitrate";
    case MediaThreadStage::WaitFrame:
      return "wait_frame";
    case MediaThreadStage::Convert:
      return "convert";
    case MediaThreadStage::ReadMic:
      return "read_mic";
    case MediaThreadStage::Encode:
      return "encode";
    case MediaThreadStage::LockMedia:
      return "lock_media";
    case MediaThreadStage::Mix:
      return "mix";
    case MediaThreadStage::Send:
      return "send";
    case MediaThreadStage::Sleep:
      return "sleep";
    case MediaThreadStage::Exiting:
      return "exiting";
  }
  return "unknown";
}

int64_t MediaSteadyNowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

void JoinThreadWatched(std::thread& thread, const char* context, const char* name, const MediaThreadStageTracker& stage,
                       const std::function<void()>& stuck) {
  if (!thread.joinable()) {
    return;
  }
  struct Done {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
  };
  auto done = std::make_shared<Done>();
  std::thread waiter([joining = std::move(thread), done]() mutable {
    joining.join();
    {
      std::lock_guard lock(done->mu);
      done->done = true;
    }
    done->cv.notify_all();
  });
  const auto waited = [&](const std::chrono::milliseconds budget) {
    std::unique_lock lock(done->mu);
    return done->cv.wait_for(lock, budget, [&] { return done->done; });
  };
  bool finished = waited(stuck ? kJoinStuckAfter : kJoinStageWarnAfter);
  if (!finished && stuck) {
    stuck();
    finished = waited(kJoinStageWarnAfter - kJoinStuckAfter);
  }
  if (!finished) {
    EngineLog().warning << context << " join_" << name << " slow stage=" << stage.Name()
                        << " since_ms=" << stage.MsInStage();
  }
  waiter.join();
}

} // namespace pp::media
