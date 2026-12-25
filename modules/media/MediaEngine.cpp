#include "media/MediaEngine.h"
#include "media/AudioOwner.h"
#include "media/AudioIo.h"
#include "media/MediaThreadStage.h"
#include "media/AutoreleasePool.h"
#include "media/MediaThreadName.h"
#include "common/ThreadExecutor.h"

#include "mesh/types/MediaChannel.h"
#include "media/VideoLevelProfile.h"

#include "media/AudioSession.h"
#include "media/AudioCaptureClock.h"
#include "media/AudioPlayout.h"
#include "media/CameraCaptureOrientation.h"
#include "media/CaptureStarvePolicy.h"
#include "media/DecodeStallPolicy.h"
#include "media/GuardedVideoCodec.h"
#include "media/VideoArrivalStats.h"
#include "common/Metrics.h"
#include "media/types/IVideoCodec.h"
#include "media/MicPermission.h"
#include "media/HearingMeter.h"
#include "media/MediaDeviceArbiter.h"
#include "media/NoiseSuppressor.h"
#include "media/RemoteVideoLimit.h"
#include "media/types/IMediaSessionEngine.h"
#include "media/PlatformLog.h"
#include "media/VideoYuv.h"
#include "common/Utilities.h"
#include "common/LogText.h"

#include <opus.h>

#include <optional>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <random>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include "media/types/Names.h"

namespace pp::media {
namespace {

using audio_io::kChannels;
using audio_io::kFrameBytes;
using audio_io::kFrameMs;
using audio_io::kFrameSamples;
using audio_io::kSampleRate;

/**
 * A random, nonzero media sender instance (the media frame nonce's, A029 H2): unique, not secret. pp-cpp-mesh's
 * NewMediaSenderInstance is the same, out of lib/'s reach (mesh/types/ only).
 */
uint64_t NewSenderInstance() {
  std::random_device rd;
  uint64_t v = 0;
  while (v == 0) {
    v = (static_cast<uint64_t>(rd()) << 32) ^ rd();
  }
  return v;
}

using audio_io::kPacketMs;
using audio_io::kPacketSamples;
/**
 * V067: a call's liveness is an audio frame every packet length from start to stop, silence included. When the capture
 * thread has sent nothing for this long (held by device work: an open behind the OS mic prompt, a reopen, an audio
 * rebuild, a route change — up to the open budget), the keeper sends silence in its place. Past the capture thread's
 * own starve rule (it sends silence after 500 ms without PCM), so the two never take turns.
 */
constexpr int64_t kSilenceKeeperAfterMs = 1000;
/** The longest Opus packet (120 ms): room for one decoded packet. */
constexpr int kMaxPacketSamples = kSampleRate * 120 / 1000;
/** +6 dB on the voice-processing (VPIO) path: the OS attenuates call output there by design and
 *  the Mac speaker was noticeably quieter than other apps. Soft-kneed, so peaks don't clip. */
constexpr float kVoicePlayoutGain = 2.0f;
// Calls' video sends at 15 fps (with VideoLevelProfile's 250 kbit/s at level 1): with audio and overhead it
// fits a phone's thin uplink, about 600 kbit/s, with room to spare (lab video_*_narrow, 2026-11-03).
constexpr int kVideoFps = 15;
/**
 * The camera runs at the send rate: every frame it gives is sent and shown in the self-view. A faster camera (30 fps
 * was tried) costs the sensor's power and converts frames only the self-view shows; at 15 fps, drawn as each frame
 * comes (IMediaView::SetOnVideoFrame), the self-view is smooth enough. A frame is still encoded only once a send
 * interval has passed, so a camera that gives more than it was asked for is sent at the send rate.
 */
constexpr int kCameraFps = kVideoFps;
/** A frame is encoded once this long has passed since the last encode (a send period, less camera jitter). */
constexpr auto kEncodeInterval = std::chrono::milliseconds(1000 / kVideoFps - 8);
/** How often a session waiting for a busy or stuck device asks the arbiter again (L016). */
constexpr auto kDeviceRetryPoll = std::chrono::milliseconds(100);
/** CameraFailure details (the log's words; the screen words the failure from its kind). */
constexpr const char* kCameraBusyMessage = "Camera is busy — video turns on when it's free";
constexpr const char* kCameraStuckMessage = "Camera isn't responding — restart the app to use it";
/** A hardware codec that stops responding is replaced this many times per camera request / stream. */
constexpr int kMaxCodecRestarts = 3;
constexpr const char* kEncoderStuckMessage = "Video isn't responding — restart the app to send video";
/** Soft stall: keep last frame; UI may show Reconnecting… */
constexpr int64_t kRemoteVideoStallSoftMs = 2000;
/** Hard stall: drop last frame so the tile does not freeze forever. */
constexpr int64_t kRemoteVideoStallHardMs = 5000;
/** A getter waiting this long for the media mutex is logged, at most kMaxLockWaitWarns per session. */
constexpr int64_t kLockWaitWarnMs = 50;
constexpr int kMaxLockWaitWarns = 10;
/** A Stop() step (thread join, decoder hand-off, audio teardown) longer than this is a WARN. */
constexpr int64_t kSlowStopStepMs = 500;

/** For Impl, which is not the Module (same channel as MediaEngine::log()). */
logging::Logger& EngineLog() {
  static logging::Logger log = logging::getLogger("MediaEngine");
  return log;
}

int64_t MsSince(std::chrono::steady_clock::time_point since) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - since).count();
}

int64_t SteadyNowMs() {
  return MediaSteadyNowMs();
}

} // namespace

/**
 * What outlives one media session: the engine's settings and its device source. Each session holds
 * it, so a retired session cleaning up on its own thread keeps it alive.
 */
struct MediaEngine::Shared {
  std::mutex mu;
  /** SetOnVideoFrame's callback (every session's frames); called after a frame is published, outside its lock. */
  std::mutex on_video_frame_mu;
  std::function<void()> on_video_frame;
  /** Under `mu`; a session takes a copy when it starts. */
  std::function<std::unique_ptr<IVideoCodec>()> make_video_codec = CreatePlatformVideoCodec;
  /**
   * Remote video is decoded here, never on the thread that received it (that is the mesh's io lane, and a decode waits
   * on the hardware codec for up to its budget). One thread for the engine: each stream's access units are decoded in
   * order (RemoteDecoder::pending). ~MediaEngine stops it first, so no session is ever released on it.
   */
  std::unique_ptr<pp::ThreadExecutor> video_decode = std::make_unique<pp::ThreadExecutor>();
  /** Where devices come from: `own_devices` (constructor) or `test_devices` (skip-open); under `mu`. */
  MediaDeviceArbiter* devices = nullptr;
  MediaDeviceArbiter* own_devices = nullptr;
  std::unique_ptr<MediaDeviceArbiter> test_devices;
  /** Test fixtures: skip SDL mic/camera open (silence TX only). */
  std::atomic<bool> skip_device_open_for_test{false};
  /** Tests: -1 the platform decides whether a route change closes the mic first; 0 / 1 forced. */
  std::atomic<int> capture_closes_before_route_for_test{-1};
  /** SetHearingCheck: each remote stream's played audio goes through a HearingMeter (tests and lab nodes only). */
  std::atomic<bool> hearing_check{false};
  /**
   * A route change (a speaker tap) that a retired session had not run yet: the next session of the same call runs it
   * (a media restart must not lose it); a session of another call drops it.
   */
  std::mutex carried_route_mu;
  AudioIo::PendingRoute carried_route;
  /** Under `mu`; a session takes a copy when it starts. Test-only: sees each outgoing audio frame before encode. */
  std::function<void(const int16_t*, size_t)> encode_input_for_test;
  /** Under `mu`; a session takes a copy when it starts. */
  HardwareLimits limits;
  std::atomic<int64_t> last_uplink_bps{0};
  std::atomic<int64_t> adaptation_target_video_bps{0};
  std::atomic<int64_t> adaptation_target_audio_bps{MediaTargets::kDefaultAudioBps};
  /** The level outgoing video is sent at. */
  std::atomic<uint8_t> video_level{mesh::kDefaultVideoLevel};
  /** Set by SetVideoLevel: the level's profile sizes the encode and sets its bitrate (broadcast). */
  std::atomic<bool> video_level_profile{false};
};

/** Sessions that retired and still clean up (join their threads, release devices) on their own threads. */
struct MediaEngine::Retirements {
  std::mutex mu;
  std::condition_variable cv;
  size_t running = 0;
};

struct MediaEngine::Impl final : AudioIoClient {
  explicit Impl(std::shared_ptr<Shared> settings)
      : shared(std::move(settings)),
        last_uplink_bps(shared->last_uplink_bps),
        skip_device_open_for_test(shared->skip_device_open_for_test),
        hearing_check(shared->hearing_check),
        adaptation_target_video_bps(shared->adaptation_target_video_bps),
        video_level(shared->video_level),
        video_level_profile(shared->video_level_profile),
        adaptation_target_audio_bps(shared->adaptation_target_audio_bps),
        remote_video_ceiling(::pp::media::RemoteVideoCeiling()) {
    std::lock_guard lock(shared->mu);
    devices = shared->devices;
    // Every hardware codec runs behind a guard: a call into it waits at most its budget (L016).
    limits = shared->limits;
    encode_input_for_test = shared->encode_input_for_test;
    make_video_codec = [make = shared->make_video_codec, budgets = limits.codecs](VideoCodecRole role) {
      return MakeGuardedVideoCodec(make, role, budgets);
    };
    audio_io = std::make_unique<AudioIo>(
        AudioIo::Options{devices, &shared->skip_device_open_for_test, &shared->capture_closes_before_route_for_test},
        *this);
  }
  ~Impl() override = default;
  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;

  std::shared_ptr<Shared> shared;
  /** Stopped (or replaced by a newer session): it only cleans up now, and reports nothing. */
  std::atomic<bool> retired{false};
  std::recursive_mutex mutex;
  std::string session_id;
  std::atomic<bool> active{false};
  std::atomic<bool> connected{false};
  std::atomic<bool> muted{false};
  std::atomic<bool> camera_enabled{false};
  std::atomic<bool> has_remote_video{false};
  std::atomic<bool> ever_had_remote_video{false};
  std::atomic<int64_t> started_at_ms{0};
  std::atomic<int64_t> last_remote_video_ms{0};
  std::atomic<int64_t>& last_uplink_bps;
  std::mutex video_refresh_mu;
  std::unordered_set<uint32_t> pending_video_refresh_streams;
  std::unordered_map<uint32_t, int64_t> last_video_refresh_note_ms;
  std::string connection_state = "idle";

  bool packet_mode = false;
  std::atomic<bool>& skip_device_open_for_test;
  std::atomic<bool>& hearing_check;
  std::function<void(const int16_t*, size_t)> encode_input_for_test;
  /** Shared so SoftMigrate can replace the callback while capture/video still invoke the old one. */
  std::shared_ptr<PacketSendFn> packet_send;
  /**
   * Held around (*packet_send)(...) in capture/video threads. StartDuplex takes this after swapping the
   * callback so SoftMigrate ReleaseDirectTransport cannot Detach while an old send is mid-write
   * (Linux: malloc unaligned tcache / Aborted right after 2nd join).
   */
  std::mutex packet_send_call_mu;
  std::atomic<uint32_t> tx_audio_seq{0};
  std::atomic<uint32_t> tx_video_seq{0};
  /** Picked with the counters above (they start here and only count up): the sender instance of every packet. */
  const uint64_t tx_instance = NewSenderInstance();
  /** Where this sender session's capture times count from (MediaPacket::capture_ts), with the instance. */
  const std::chrono::steady_clock::time_point tx_origin = std::chrono::steady_clock::now();
  /** The sent audio's capture times; numbered and stamped under packet_send_call_mu (the capture thread, the keeper). */
  AudioCaptureClock tx_audio_clock;
  /** When the capture thread last sent an audio packet (or the session started), ms since tx_origin. */
  std::atomic<int64_t> capture_sent_ms{0};

  /** `at` in ms since this sender session started (tx_origin). */
  int64_t SessionMs(const std::chrono::steady_clock::time_point at) const {
    return std::chrono::duration_cast<std::chrono::milliseconds>(at - tx_origin).count();
  }
  /**
   * When the first sample of a packet taken now was captured, by the steady clock (ms since the session started):
   * `queued_samples` of audio, up to the packet's end, were read before now (what `pending` held; a paced silence
   * frame stands for the last packet's length).
   */
  int64_t FirstSampleMs(const size_t queued_samples) const {
    const int64_t queued_ms = static_cast<int64_t>(queued_samples) * 1000 / kSampleRate;
    return SessionMs(std::chrono::steady_clock::now()) - queued_ms;
  }
  std::atomic<bool> video_need_keyframe{false};
  std::atomic<bool> adaptation_send_video{true};
  std::atomic<int64_t>& adaptation_target_video_bps;
  std::atomic<uint8_t>& video_level;
  std::atomic<bool>& video_level_profile;

  /** The camera's geometry, sized by the level's profile when one was set. */
  CameraGeometry EncodeGeometry(CameraGeometry geometry) const {
    if (video_level_profile.load(std::memory_order_relaxed)) {
      const VideoLevelProfile profile = ProfileForVideoLevel(video_level.load(std::memory_order_relaxed));
      geometry.encode_width = profile.width;
      geometry.encode_height = profile.height;
    }
    return geometry;
  }
  std::atomic<int64_t>& adaptation_target_audio_bps;
  /** How many remote video decoders this device runs at once (RemoteVideoCeiling); fixed when the session starts. */
  const size_t remote_video_ceiling;
  std::atomic<double> path_pressure{0.0};
  std::atomic<uint64_t> outbound_drops{0};
  std::atomic<uint64_t> playout_ticks{0};
  std::atomic<uint64_t> rx_audio_frames{0};
  std::atomic<uint64_t> tx_audio_frames{0};
  std::atomic<int64_t> last_rx_audio_ms{0};
  std::atomic<int64_t> last_tx_audio_ms{0};
  std::atomic<uint64_t> rx_video_frames{0};
  std::atomic<uint64_t> tx_video_frames{0};
  /**
   * The video send, this session (the `video.tx` line): keyframes among tx_video_frames; frames due to go out that
   * adaptation held back; frames that did not go out for want of an encoder, an encoded frame or a send path.
   */
  std::atomic<uint64_t> tx_video_keyframes{0};
  std::atomic<uint64_t> tx_video_held{0};
  std::atomic<uint64_t> tx_video_unsent{0};
  /** Frames shown in the self-view, and the encoder's time per frame (sum, count, slowest), this session. */
  std::atomic<uint64_t> preview_frames{0};
  std::atomic<int64_t> encode_us_total{0};
  std::atomic<uint64_t> encodes{0};
  std::atomic<int64_t> encode_us_max{0};
  std::atomic<int64_t> last_rx_video_ms{0};
  std::atomic<uint64_t> playout_underruns_total{0};
  std::atomic<uint64_t> plc_frames_total{0};
  std::atomic<uint64_t> fec_frames_total{0};
  /** Samples played from concealment or FEC (MediaEngineHealth::concealed_ms). */
  std::atomic<uint64_t> concealed_samples_total{0};

#ifdef PP_CALL_DENOISE
  NoiseSuppressor denoise;
  int64_t last_denoise_log_ms = 0;
#endif

  OpusEncoder* encoder = nullptr;
  /** Where this session's devices come from (the engine's, when it started). */
  MediaDeviceArbiter* devices = nullptr;

  struct RemoteAudioTrack {
    OpusDecoder* decoder = nullptr;
    AudioJitterBuffer jitter;
    /** Decoded samples not yet played: a 40 ms packet plays over two 20 ms slots. */
    std::vector<int16_t> decoded;
    /** The last packet's length (samples): what a lost packet is concealed as. */
    int packet_samples = kFrameSamples;
    uint64_t rx_frames = 0;
    int64_t last_rx_ms = 0;
    float peak_level = 0.f;
    /** What is played of it, when the hearing check is on (SetHearingCheck). */
    HearingMeter hearing;
    ~RemoteAudioTrack() {
      if (decoder) {
        opus_decoder_destroy(decoder);
        decoder = nullptr;
      }
    }
  };
  /** Per publisher stream_id (V032). Guarded by mutex (decode + playout mix). */
  std::unordered_map<uint32_t, std::unique_ptr<RemoteAudioTrack>> audio_tracks;
  bool audio_track_cap_logged = false;
  /** First OnInboundPacket log per stream; cleared on SoftMigrate send-swap / StartDuplex. */
  std::mutex rx_log_mu;
  std::unordered_set<uint32_t> rx_logged_streams;

  /** Local encoder: created, configured, fed and bitrate-adjusted by the video thread only
   *  (reset by TearDown after that thread joined). */
  std::unique_ptr<IVideoCodec> video_codec;
  /** Local encoder + remote decoders come from here (platform HW; tests inject a stub), guarded. */
  std::function<std::unique_ptr<IVideoCodec>(VideoCodecRole)> make_video_codec;
  HardwareLimits limits;
  /** Encoders dropped for not responding since the camera opened (video thread only). */
  int encoder_restarts = 0;
  /** Decoders dropped for not responding, per stream; a stream past the cap shows no video. Under `mutex`. */
  std::unordered_map<uint32_t, int> decoder_restarts;
  /**
   * One remote stream's decoder. Decoding runs outside `mutex` (a hung codec held it 1.5-5 s per step and stalled
   * playout and capture); `decode_mu` keeps one decode at a time on it (two readers can deliver a stream while a path
   * migrates). Shared: Stop or a stuck-decoder drop may take it out of the map mid-decode.
   */
  struct RemoteDecoder {
    std::mutex decode_mu;
    std::unique_ptr<IVideoCodec> codec;
    /** Access units received and not yet decoded, oldest first; `draining`: a drain is posted or running. */
    std::mutex queue_mu;
    std::deque<std::vector<uint8_t>> pending;
    bool draining = false;
  };
  /** Access units a stream may have waiting: past it the stream is behind (about a second of video). */
  static constexpr size_t kMaxQueuedVideo = 30;
  std::atomic<int> video_behind_logs{0};
  std::unordered_map<uint32_t, std::shared_ptr<RemoteDecoder>> remote_decoders;
  /**
   * Under `mutex`. The streams whose video is decoded (SetWantedRemoteVideo; at most remote_video_ceiling): any other's
   * is dropped before decode. None: the first streams to send, up to kDefaultRemoteVideoDecoders.
   */
  std::optional<std::unordered_set<uint32_t>> wanted_remote_video;
  /** Per remote video stream: how its frames reached us, before decoding (the transport's share of smoothness). */
  std::unordered_map<uint32_t, VideoArrivalStats> video_arrivals;
  /** Per remote video stream: when a stalled decoder is rebuilt. Cleared with the decoders. */
  std::unordered_map<uint32_t, DecoderResetBudget> decoder_resets;
  std::atomic<int> video_decode_fail_logs{0};
  /** Getter waits for `mutex` over kLockWaitWarnMs logged this session (is decode holding it?). */
  std::atomic<int> lock_wait_warns{0};
  /**
   * Display rotation read on the UI thread: at SetCameraEnabled (for the open) and live via
   * UpdateCameraDisplayRotation (per-frame rotation).
   */
  std::atomic<int> camera_display_rotation{0};
  void NotifyVideoFrame() {
    std::function<void()> cb;
    {
      std::lock_guard lock(shared->on_video_frame_mu);
      cb = shared->on_video_frame;
    }
    if (cb) {
      cb();
    }
  }
  /** Facing the next camera open asks for: front at each session's start, turned over by FlipCamera. */
  std::atomic<bool> camera_prefer_front{true};
  /** FlipCamera asked the video thread to release the open camera and take the other facing. */
  std::atomic<bool> camera_reopen_requested{false};
  /** Facing of the camera the video thread last opened (CameraGeometry.front_facing). */
  std::atomic<bool> camera_front_facing{false};
  /** The video thread holds an open camera lease (false while an open is pending or after a release). */
  std::atomic<bool> camera_open{false};
  /** Wanted, but held by another holder or not responding: opened when the arbiter can grant it (L016). */
  std::atomic<bool> camera_waiting{false};
  /** Why the last requested camera did not open; taken by the UI (TakeCameraFailure). */
  std::mutex camera_failure_mu;
  std::optional<CameraFailure> camera_failure;

  std::thread video_thread;
  /** Sends silence while the capture thread cannot (kSilenceKeeperAfterMs); capturing sessions only. */
  std::thread keeper_thread;
  std::atomic<bool> keeper_running{false};
  /** Halves of the running session; written under `mutex` in Start, read by the device thread. */
  SessionSpec spec = SessionSpec::Duplex();
  std::atomic<bool> video_running{false};
  /** Where each media thread is, for a join that does not return. */
  MediaThreadStageTracker video_stage;
  MediaThreadStageTracker keeper_stage;
  /**
   * Steady ms at which the video thread entered the camera's frame fetch (0: not inside one). The stage tracker cannot
   * tell "stuck in NextFrame" from "no frame, slept 5 ms, asked again": it keeps the first time for a repeated stage.
   */
  std::atomic<int64_t> video_fetch_since_ms{0};
  /** How long a wanted microphone has had no open device; read-only, fed by HealthSnapshot (MicMissingClock). */
  MicMissingClock mic_missing_clock;
  std::atomic<float> local_input_level{0.f};
  std::atomic<float> remote_output_level{0.f};
  std::atomic<int64_t> remote_level_ms{0};

  mutable std::mutex video_frame_mutex;
  VideoTileFrame local_video_frame;
  VideoTileFrame remote_video_frame;
  std::unordered_map<uint32_t, VideoTileFrame> remote_video_by_stream;
  std::unordered_map<uint32_t, int64_t> last_video_ms_by_stream;
  uint64_t local_video_seq = 0;
  uint64_t remote_video_seq = 0;

  static float FramePeakLevel(const int16_t* pcm, int samples) {
    int peak = 0;
    for (int i = 0; i < samples; ++i) {
      peak = std::max(peak, std::abs(static_cast<int>(pcm[i])));
    }
    return std::clamp(static_cast<float>(peak) / 32768.f, 0.f, 1.f);
  }

  static void SmoothLevel(std::atomic<float>& level, float instant) {
    const float cur = level.load(std::memory_order_relaxed);
    const float next = instant >= cur ? instant : (cur * 0.82f + instant * 0.18f);
    level.store(std::clamp(next, 0.f, 1.f), std::memory_order_relaxed);
  }

  static void SmoothLevel(float& level, float instant) {
    const float next = instant >= level ? instant : (level * 0.82f + instant * 0.18f);
    level = std::clamp(next, 0.f, 1.f);
  }

  /** Update connection fields only. Never invoke on_state_changed here — callers may
   *  already hold `mutex`, and callbacks (ActiveSessionId / SFU migrate) re-enter the engine. */
  void ApplyStateLocked(const std::string& state) {
    connection_state = state;
    const bool now_connected = (state == "connected");
    connected = now_connected;
    if (state == "failed" || state == "closed") {
      ClearRemoteVideoFrames();
    }
  }

  void PublishLocalPreview(const VideoFrameRgba& frame, bool mirror) {
    VideoFrameRgba copy = frame;
    if (mirror) {
      MirrorRgbaInPlace(copy);
    }
    PremultiplyRgbaInPlace(copy.rgba);
    {
      std::lock_guard lock(video_frame_mutex);
      local_video_frame.width = copy.width;
      local_video_frame.height = copy.height;
      local_video_frame.rgba = std::move(copy.rgba);
      local_video_frame.seq = ++local_video_seq;
    }
    NotifyVideoFrame();
  }

  /**
   * A public getter's hold on `mutex` (the UI thread polls several every frame; does decode keep it waiting?). Times
   * the wait; a long one is logged after the lock is released.
   */
  class TimedGetterLock {
  public:
    TimedGetterLock(Impl& impl, const char* getter)
        : impl_(impl),
          getter_(getter),
          since_(std::chrono::steady_clock::now()),
          lock_(impl.mutex),
          waited_ms_(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - since_)
                         .count()) {}
    ~TimedGetterLock() {
      if (waited_ms_ <= kLockWaitWarnMs || impl_.lock_wait_warns.fetch_add(1) >= kMaxLockWaitWarns) {
        return;
      }
      const std::string session = impl_.session_id;
      lock_.unlock();
      EngineLog().warning << "media lock wait getter=" << getter_ << " waited_ms=" << waited_ms_
                          << " session=" << pp::logging::LogId(session);
    }
    TimedGetterLock(const TimedGetterLock&) = delete;
    TimedGetterLock& operator=(const TimedGetterLock&) = delete;

  private:
    Impl& impl_;
    const char* getter_;
    std::chrono::steady_clock::time_point since_;
    std::unique_lock<std::recursive_mutex> lock_;
    int64_t waited_ms_;
  };

  void NoteVideoRefreshNeeded(uint32_t stream_id) {
    const int64_t now = util::MonotonicNowMs();
    std::lock_guard lock(video_refresh_mu);
    auto it = last_video_refresh_note_ms.find(stream_id);
    if (it != last_video_refresh_note_ms.end() && now - it->second < 2000) {
      return;
    }
    last_video_refresh_note_ms[stream_id] = now;
    pending_video_refresh_streams.insert(stream_id);
  }

  void PublishRemoteFrame(uint32_t stream_id, VideoFrameRgba&& frame) {
    StoreRemoteFrame(stream_id, std::move(frame));
    NotifyVideoFrame();
  }

  void StoreRemoteFrame(uint32_t stream_id, VideoFrameRgba&& frame) {
    PremultiplyRgbaInPlace(frame.rgba);
    const int64_t now = util::MonotonicNowMs();
    std::lock_guard lock(video_frame_mutex);
    remote_video_frame.width = frame.width;
    remote_video_frame.height = frame.height;
    remote_video_frame.rgba = frame.rgba;
    remote_video_frame.seq = ++remote_video_seq;
    VideoTileFrame tile;
    tile.width = frame.width;
    tile.height = frame.height;
    tile.rgba = std::move(frame.rgba);
    tile.seq = remote_video_frame.seq;
    remote_video_by_stream[stream_id] = std::move(tile);
    last_video_ms_by_stream[stream_id] = now;
    has_remote_video.store(true, std::memory_order_relaxed);
    ever_had_remote_video.store(true, std::memory_order_relaxed);
    last_remote_video_ms.store(now, std::memory_order_relaxed);
    last_rx_video_ms.store(now, std::memory_order_relaxed);
    rx_video_frames.fetch_add(1, std::memory_order_relaxed);
  }

  /**
   * One remote stream's state, all of it (its publisher left): the audio track and its decoder, the video decoder
   * (destroyed on its own thread: GuardedVideoCodec) and its counters, its frames. A later packet starts it again.
   * False when the session held nothing of it.
   */
  bool ReleaseRemoteStream(const uint32_t stream_id) {
    bool held = false;
    std::shared_ptr<RemoteDecoder> decoder; // a decode may still hold it: it goes with the last holder
    {
      std::lock_guard lock(mutex);
      held = audio_tracks.erase(stream_id) > 0;
      decoder = TakeRemoteVideoLocked(stream_id);
      held = held || decoder;
    }
    {
      std::lock_guard lock(rx_log_mu);
      rx_logged_streams.erase(stream_id);
    }
    return ForgetRemoteVideoFrames(stream_id) || held;
  }

  /**
   * Under `mutex`: the stream's video decoder taken out (handed back: a decode may still hold it, and it goes with the
   * last holder) and its counters cleared. A later packet starts it again, if the stream may be decoded.
   */
  std::shared_ptr<RemoteDecoder> TakeRemoteVideoLocked(const uint32_t stream_id) {
    std::shared_ptr<RemoteDecoder> decoder;
    if (auto it = remote_decoders.find(stream_id); it != remote_decoders.end()) {
      decoder = std::move(it->second);
      remote_decoders.erase(it);
    }
    video_arrivals.erase(stream_id);
    decoder_resets.erase(stream_id);
    decoder_restarts.erase(stream_id);
    return decoder;
  }

  /** Not under `mutex`: the stream's key frame asks and its frames go. False when it had no frame. */
  bool ForgetRemoteVideoFrames(const uint32_t stream_id) {
    {
      std::lock_guard lock(video_refresh_mu);
      pending_video_refresh_streams.erase(stream_id);
      last_video_refresh_note_ms.erase(stream_id);
    }
    std::lock_guard lock(video_frame_mutex);
    const bool held = remote_video_by_stream.erase(stream_id) > 0;
    last_video_ms_by_stream.erase(stream_id);
    return held;
  }

  /**
   * Which streams' video is decoded from now on (MediaEngine::SetWantedRemoteVideo): the first remote_video_ceiling of
   * `streams`, or none (first come). Returns the streams whose decoder went (no longer wanted): their audio stays.
   */
  std::vector<uint32_t> SetWantedRemoteVideo(const std::optional<std::vector<uint32_t>>& streams) {
    std::optional<std::unordered_set<uint32_t>> wanted;
    if (streams) {
      wanted.emplace();
      for (const uint32_t stream : *streams) {
        if (wanted->size() >= remote_video_ceiling) {
          break;
        }
        if (stream != 0) {
          wanted->insert(stream);
        }
      }
    }
    std::vector<uint32_t> dropped;
    std::vector<std::shared_ptr<RemoteDecoder>> decoders; // let go of after the lock
    {
      std::lock_guard lock(mutex);
      if (wanted) {
        for (const auto& [stream, decoder] : remote_decoders) {
          if (!wanted->contains(stream)) {
            dropped.push_back(stream);
          }
        }
        for (const uint32_t stream : dropped) {
          decoders.push_back(TakeRemoteVideoLocked(stream));
        }
      }
      wanted_remote_video = std::move(wanted);
    }
    for (const uint32_t stream : dropped) {
      (void)ForgetRemoteVideoFrames(stream);
    }
    return dropped;
  }

  void ClearRemoteVideoFrames() {
    std::lock_guard lock(video_frame_mutex);
    remote_video_frame = {};
    remote_video_by_stream.clear();
    last_video_ms_by_stream.clear();
    remote_video_seq = 0;
    has_remote_video.store(false, std::memory_order_relaxed);
    last_remote_video_ms.store(0, std::memory_order_relaxed);
  }

  void ClearVideoFrames() {
    std::lock_guard lock(video_frame_mutex);
    local_video_frame = {};
    remote_video_frame = {};
    remote_video_by_stream.clear();
    last_video_ms_by_stream.clear();
    local_video_seq = 0;
    remote_video_seq = 0;
    has_remote_video.store(false, std::memory_order_relaxed);
    ever_had_remote_video.store(false, std::memory_order_relaxed);
    last_remote_video_ms.store(0, std::memory_order_relaxed);
  }

  /** Ask the video thread to release the camera (it resets the encoder and clears the preview).
   *  Never joins: the video thread takes `mutex` to read the send callback. */
  void RequestCameraOffLocked() {
    camera_enabled.store(false, std::memory_order_relaxed);
    camera_waiting.store(false, std::memory_order_relaxed);
    camera_reopen_requested.store(false, std::memory_order_relaxed); // a flip in flight dies with the camera
  }

  void ClearLocalPreview() {
    std::lock_guard lock(video_frame_mutex);
    local_video_frame = {};
    local_video_frame.seq = ++local_video_seq;
  }

  void NoteCameraFailure(const CameraFailure::Kind kind, const std::string& detail) {
    std::lock_guard lock(camera_failure_mu);
    camera_failure = CameraFailure{.kind = kind, .detail = detail};
  }

  void ClearAudioTracksLocked() { audio_tracks.clear(); }

  /** The audio half: device leases, the Opus encoder, remote tracks, counters. Not the OS session. */
  void ReleaseAudioLocked() {
    audio_io->Release(); // the devices; a route change not yet run never runs after the session
    RequestCameraOffLocked();
    if (encoder) {
      opus_encoder_destroy(encoder);
      encoder = nullptr;
    }
    ClearAudioTracksLocked();
    local_input_level.store(0.f, std::memory_order_relaxed);
    remote_output_level.store(0.f, std::memory_order_relaxed);
    remote_level_ms.store(0, std::memory_order_relaxed);
    path_pressure.store(0.0, std::memory_order_relaxed);
    outbound_drops.store(0, std::memory_order_relaxed);
    playout_ticks.store(0, std::memory_order_relaxed);
    rx_audio_frames.store(0, std::memory_order_relaxed);
    tx_audio_frames.store(0, std::memory_order_relaxed);
    playout_underruns_total.store(0, std::memory_order_relaxed);
    plc_frames_total.store(0, std::memory_order_relaxed);
    fec_frames_total.store(0, std::memory_order_relaxed);
    concealed_samples_total.store(0, std::memory_order_relaxed);
    last_rx_audio_ms.store(0, std::memory_order_relaxed);
    last_tx_audio_ms.store(0, std::memory_order_relaxed);
  }

  void JoinKeeperThread(const char* context) {
    keeper_running = false;
    JoinThreadWatched(keeper_thread, context, "keeper", keeper_stage);
  }

  /**
   * One 20 ms playout slot for one track into `mix`: from the samples a packet left (a 40 ms packet plays over two
   * slots), else from the next packet popped and decoded (DecodeNextPacketLocked).
   */
  void PopAndDecodeTrackLocked(RemoteAudioTrack& track, std::vector<int16_t>& mix, bool& any) {
    if (!track.decoder) {
      return;
    }
    if (track.decoded.size() < static_cast<size_t>(kFrameSamples)) {
      DecodeNextPacketLocked(track);
    }
    const size_t n = std::min(track.decoded.size(), static_cast<size_t>(kFrameSamples));
    if (n == 0) {
      return;
    }
    std::vector<int16_t> pcm(track.decoded.begin(), track.decoded.begin() + static_cast<std::ptrdiff_t>(n));
    track.decoded.erase(track.decoded.begin(), track.decoded.begin() + static_cast<std::ptrdiff_t>(n));
    SmoothLevel(track.peak_level, FramePeakLevel(pcm.data(), static_cast<int>(n)));
    if (hearing_check.load(std::memory_order_relaxed)) {
      track.hearing.Feed(pcm.data(), n, util::MonotonicNowMs());
    }
    MixPcmSat(mix, pcm);
    any = true;
  }

  /**
   * Appends one packet's audio to `track.decoded`: Packet decoded / FEC-on-Gap / PLC-on-Gap at the lost packet's
   * length / PLC-on-Empty for one slot. Catch-up is never heard (V065): when the buffer is over its adaptive target, a
   * decoded Packet that turns out to be silence is dropped and the next one popped/decoded instead — one per slot, or
   * as many as the buffer holds past its cap. Over the cap with no silence at its head, speech is cut to the cap
   * (oldest first, counted as speech drops).
   */
  void DecodeNextPacketLocked(RemoteAudioTrack& track) {
    std::vector<int16_t> pcm(static_cast<size_t>(kMaxPacketSamples), 0);
    const auto plc = [&](int samples) {
      const int n = opus_decode(track.decoder, nullptr, 0, pcm.data(), samples, 0);
      if (n > 0) {
        plc_frames_total.fetch_add(1, std::memory_order_relaxed);
        concealed_samples_total.fetch_add(static_cast<uint64_t>(n), std::memory_order_relaxed);
      }
      return n;
    };
    int decoded = 0;
    const size_t silence_skips = track.jitter.ExcessOverCap() + 1;
    for (size_t pass = 0;; ++pass) {
      const uint64_t underruns_before = track.jitter.underruns();
      AudioPlayoutPop pop = track.jitter.PopForPlayout();
      decoded = 0;
      switch (pop.kind) {
        case AudioPlayoutPop::Kind::Packet:
          decoded = opus_decode(track.decoder, pop.payload.data(), static_cast<int>(pop.payload.size()), pcm.data(),
                                kMaxPacketSamples, 0);
          if (decoded > 0) {
            track.packet_samples = decoded;
          }
          break;
        case AudioPlayoutPop::Kind::Gap:
          // The next packet's in-band FEC (LBRR) only covers the packet right before it; earlier
          // missing packets of a wider hole are PLC. PLC also if the FEC decode fails. Either is
          // asked for exactly the lost packet's length, as libopus requires.
          if (pop.fec_usable) {
            decoded = opus_decode(track.decoder, pop.payload.data(), static_cast<int>(pop.payload.size()), pcm.data(),
                                  track.packet_samples, 1);
          }
          if (decoded > 0) {
            // libopus returns >0 both for a real FEC frame and for a PLC-like frame it synthesises
            // when the packet carried no FEC data — counting both as fec= is accepted (diagnostic).
            fec_frames_total.fetch_add(1, std::memory_order_relaxed);
            concealed_samples_total.fetch_add(static_cast<uint64_t>(decoded), std::memory_order_relaxed);
          } else {
            decoded = plc(track.packet_samples);
          }
          break;
        case AudioPlayoutPop::Kind::Empty:
          // Priming (buffer hasn't reached target depth yet) also returns Empty but is not a real
          // underrun — only count/PLC it when this pop actually incremented the cumulative counter.
          // One slot of PLC: the next slot asks the buffer again.
          if (track.jitter.underruns() > underruns_before) {
            playout_underruns_total.fetch_add(1, std::memory_order_relaxed);
            decoded = plc(kFrameSamples);
          }
          break;
      }
      if (pass < silence_skips && pop.kind == AudioPlayoutPop::Kind::Packet && decoded > 0 &&
          track.jitter.OverTarget() && IsCatchUpSilence(pcm, static_cast<size_t>(decoded))) {
        track.jitter.NoteSilenceDrop();
        continue; // catch up: pop and decode the next packet instead of playing this silent one
      }
      break;
    }
    track.jitter.CutToCap(); // still past the cap: no silence was left to skip
    if (decoded > 0) {
      track.decoded.insert(track.decoded.end(), pcm.begin(), pcm.begin() + decoded);
    }
  }

  /**
   * The playout thread's mix (AudioIoClient): up to `slots` 20 ms frames into `frames`, each from every track's
   * samples or its next packet (PopAndDecodeTrackLocked); the voice unit's output gets its gain. Nothing to play
   * without tracks.
   */
  int MixPlayout(int slots, const bool has_output, const bool voice_out, int16_t* frames) override {
    MediaThreadStageTracker& stage = audio_io->PlayoutStage();
    double pressure = 0.0;
    {
      stage.Set(MediaThreadStage::LockMedia);
      std::lock_guard lock(mutex);
      stage.Set(MediaThreadStage::Mix);
      if (audio_tracks.empty()) {
        slots = 0; // nothing to pop or put; don't inflate playout_ticks (Pressure window)
      }
      for (int s = 0; s < slots; ++s) {
        std::fill(playout_mix.begin(), playout_mix.end(), int16_t{0});
        bool any = false;
        const uint64_t ticks = playout_ticks.fetch_add(1, std::memory_order_relaxed) + 1;
        for (auto& [id, track] : audio_tracks) {
          (void)id;
          if (!track) {
            continue;
          }
          PopAndDecodeTrackLocked(*track, playout_mix, any);
          pressure = std::max(pressure, track->jitter.Pressure(std::max<uint64_t>(ticks, 1)));
        }
        if (has_output && any) {
          if (voice_out) {
            ApplySoftGain(playout_mix, kVoicePlayoutGain);
          }
          SmoothLevel(remote_output_level, FramePeakLevel(playout_mix.data(), kFrameSamples));
          remote_level_ms.store(util::MonotonicNowMs(), std::memory_order_relaxed);
        }
        // A silent frame too: it keeps the device clock fed while all streams are priming.
        std::copy(playout_mix.begin(), playout_mix.end(), frames + static_cast<std::ptrdiff_t>(s) * kFrameSamples);
      }
      if (slots == 0) {
        // Still report pressure from buffer fill when we skipped (no pops this tick).
        for (auto& [id, track] : audio_tracks) {
          (void)id;
          if (track) {
            pressure = std::max(pressure, track->jitter.Pressure(std::max<uint64_t>(playout_ticks.load(), 1)));
          }
        }
      }
    }
    const double drop_p = std::min(1.0, static_cast<double>(outbound_drops.load(std::memory_order_relaxed)) / 50.0);
    path_pressure.store(std::clamp(std::max(pressure, drop_p * 0.5), 0.0, 1.0), std::memory_order_relaxed);
    return slots;
  }
  /** The playout thread's mix of one 20 ms frame. */
  std::vector<int16_t> playout_mix = std::vector<int16_t>(static_cast<size_t>(kFrameSamples), 0);

  Roe<void> EnsureOpusCodecs() {
    if (encoder) {
      return {};
    }
    int err = 0;
    encoder = opus_encoder_create(kSampleRate, kChannels, OPUS_APPLICATION_VOIP, &err);
    if (!encoder || err != OPUS_OK) {
      return Error("opus_encoder_create failed");
    }
    const int64_t bps = adaptation_target_audio_bps.load(std::memory_order_relaxed);
    opus_encoder_ctl(encoder, OPUS_SET_BITRATE(static_cast<int>(bps > 0 ? bps : 24000)));
    opus_encoder_ctl(encoder, OPUS_SET_INBAND_FEC(1));
    opus_encoder_ctl(encoder, OPUS_SET_PACKET_LOSS_PERC(10));
    opus_encoder_ctl(encoder, OPUS_SET_COMPLEXITY(AudioSession::OpusEncoderComplexity()));
    return {};
  }

  RemoteAudioTrack* EnsureRemoteTrackLocked(uint32_t stream_id) {
    auto it = audio_tracks.find(stream_id);
    if (it != audio_tracks.end() && it->second) {
      return it->second.get();
    }
    if (audio_tracks.size() >= MediaEngine::kMaxRemoteAudioTracks) {
      if (!audio_track_cap_logged) {
        audio_track_cap_logged = true;
        EngineLog().warning << "remote audio stream " << stream_id << " dropped: already " << audio_tracks.size()
                            << " tracks (cap " << MediaEngine::kMaxRemoteAudioTracks << ")";
      }
      return nullptr;
    }
    auto track = std::make_unique<RemoteAudioTrack>();
    int err = 0;
    track->decoder = opus_decoder_create(kSampleRate, kChannels, &err);
    if (!track->decoder || err != OPUS_OK) {
      return nullptr;
    }
    RemoteAudioTrack* raw = track.get();
    audio_tracks[stream_id] = std::move(track);
    return raw;
  }

  MediaDeviceArbiter& DeviceArbiter() { return *devices; }

  // AudioIoClient: the io thread's capture, encoded and sent here.

  /** The level of the remote audio falls once nothing has played for 40 ms. */
  void DecayRemoteLevel() {
    if (util::MonotonicNowMs() - remote_level_ms.load(std::memory_order_relaxed) > 40) {
      SmoothLevel(remote_output_level, 0.f);
    }
  }

  bool MicMuted() const override { return muted.load(std::memory_order_relaxed); }

  bool OnCaptured(const CapturedAudio& audio) override {
    MediaThreadStageTracker& stage = audio_io->IoStage();
    std::shared_ptr<PacketSendFn> send_fn;
    OpusEncoder* enc = nullptr;
    bool can_send = false;
    {
      stage.Set(MediaThreadStage::LockMedia);
      std::lock_guard lock(mutex);
      enc = encoder;
      can_send = spec.capture && packet_mode && static_cast<bool>(packet_send) && enc;
      if (can_send) {
        send_fn = packet_send;
      }
    }
    capture_pcm.assign(audio.pcm, audio.pcm + kPacketSamples);
    // The packet's first sample by the steady clock, when it came from the microphone (else: a silence frame).
    std::optional<int64_t> first_sample_ms;
    if (audio.kind == CapturedAudio::Kind::Mic) {
      first_sample_ms = FirstSampleMs(audio.queued_samples);
      // While the OS has the session (another phone call), the mic may still hear that call: send silence whatever
      // the mute flag says — the UI's mute follows later and may be late (V060).
      if (muted.load(std::memory_order_relaxed) || audio.os_has_session) {
        std::fill(capture_pcm.begin(), capture_pcm.end(), int16_t{0});
        SmoothLevel(local_input_level, 0.f);
        if (audio.os_has_session) {
          if (!interruption_silence_logged) {
            EngineLog().info << "outgoing audio is silence: the OS has the audio session";
            interruption_silence_logged = true;
          }
        } else {
          interruption_silence_logged = false;
        }
      } else {
        interruption_silence_logged = false;
#ifdef PP_CALL_DENOISE
        if (!audio.voice) { // voice processing suppresses noise itself
          denoise.Process(capture_pcm.data(), capture_pcm.size());
          const int64_t now_ms = util::MonotonicNowMs();
          if (now_ms - last_denoise_log_ms >= 5000) {
            last_denoise_log_ms = now_ms;
            PlatformLog("MediaEngine: noise_floor_dbfs=%.1f", denoise.last_noise_floor_dbfs());
          }
        }
#endif
        SmoothLevel(local_input_level, FramePeakLevel(capture_pcm.data(), kPacketSamples));
      }
    } else if (!muted.load(std::memory_order_relaxed) || audio.kind == CapturedAudio::Kind::NoDevice) {
      SmoothLevel(local_input_level, 0.f);
    }
    DecayRemoteLevel();
    if (!can_send || !enc) {
      return false;
    }
    if (const int64_t want_bps = adaptation_target_audio_bps.load(std::memory_order_relaxed);
        want_bps > 0 && (enc != bitrate_enc || want_bps != applied_audio_bps)) {
      // Opus encoders are not thread-safe: bitrate changes (ApplyTargets, any thread) are applied here, on the thread
      // that encodes, right before the next frame.
      opus_encoder_ctl(enc, OPUS_SET_BITRATE(static_cast<int>(want_bps)));
      bitrate_enc = enc;
      applied_audio_bps = want_bps;
    }
    stage.Set(MediaThreadStage::Encode);
    if (encode_input_for_test) {
      encode_input_for_test(capture_pcm.data(), static_cast<size_t>(kPacketSamples));
    }
    const int encoded = opus_encode(enc, capture_pcm.data(), kPacketSamples, capture_opus.data(),
                                    static_cast<int>(capture_opus.size()));
    if (encoded <= 0) {
      return false;
    }
    if (send_fn) {
      MediaPacket pkt;
      pkt.payload.assign(capture_opus.data(), capture_opus.data() + encoded);
      const int64_t first_ms = first_sample_ms.value_or(FirstSampleMs(kPacketSamples));
      try {
        stage.Set(MediaThreadStage::Send);
        std::lock_guard send_lock(packet_send_call_mu);
        if (!retired.load(std::memory_order_acquire)) { // a retired session never sends (Retire drains)
          SendAudioLocked(*send_fn, pkt, first_ms);
          capture_sent_ms.store(SessionMs(std::chrono::steady_clock::now()), std::memory_order_release);
        }
      } catch (...) {
      }
    }
    return true;
  }

  void OnCaptureQuiet() override {
    if (!muted.load(std::memory_order_relaxed)) {
      SmoothLevel(local_input_level, 0.f);
    }
    DecayRemoteLevel();
  }

  void OnCaptureOpened() override {
#ifdef PP_CALL_DENOISE
    denoise.Reset();
#endif
  }

  // The io thread's encode state (that thread only).
  std::vector<int16_t> capture_pcm;
  std::vector<unsigned char> capture_opus = std::vector<unsigned char>(4000);
  OpusEncoder* bitrate_enc = nullptr;
  int64_t applied_audio_bps = 0;
  /** Once per interruption: a stuck flag shows in the log. */
  bool interruption_silence_logged = false;

  /**
   * Under packet_send_call_mu: number, stamp and send one audio packet (the capture thread's or the keeper's: one
   * sequence and one capture clock for both).
   */
  void SendAudioLocked(const PacketSendFn& send, MediaPacket& pkt, const int64_t first_sample_ms) {
    pkt.channel_id = mesh::kMediaChannelAudio;
    pkt.seq = tx_audio_seq.fetch_add(1) + 1;
    pkt.instance = tx_instance;
    pkt.capture_ts = tx_audio_clock.Stamp(first_sample_ms, kPacketMs);
    send(pkt);
    tx_audio_frames.fetch_add(1, std::memory_order_relaxed);
    last_tx_audio_ms.store(util::MonotonicNowMs(), std::memory_order_relaxed);
  }

  /** One packet of encoded silence, from an encoder of the keeper's own (Opus encoders are not thread-safe). */
  static std::vector<uint8_t> EncodeSilencePacket() {
    int err = 0;
    OpusEncoder* enc = opus_encoder_create(kSampleRate, kChannels, OPUS_APPLICATION_VOIP, &err);
    if (!enc || err != OPUS_OK) {
      return {};
    }
    const std::vector<int16_t> pcm(static_cast<size_t>(kPacketSamples), int16_t{0});
    std::vector<unsigned char> out(4000);
    const int n = opus_encode(enc, pcm.data(), kPacketSamples, out.data(), static_cast<int>(out.size()));
    opus_encoder_destroy(enc);
    return n > 0 ? std::vector<uint8_t>(out.begin(), out.begin() + n) : std::vector<uint8_t>{};
  }

  /** V067: a capturing session's keeper (kSilenceKeeperAfterMs). Started after the capture loop. */
  void StartKeeperLoop() {
    keeper_running = true;
    capture_sent_ms.store(SessionMs(std::chrono::steady_clock::now()), std::memory_order_release);
    keeper_stage.Set(MediaThreadStage::Idle);
    keeper_thread = std::thread([this]() {
      SetMediaThreadName("pp.keeper");
      RunKeeperLoop();
      keeper_stage.Set(MediaThreadStage::Exiting);
    });
  }

  void RunKeeperLoop() {
    const std::vector<uint8_t> silence = EncodeSilencePacket();
    if (silence.empty()) {
      EngineLog().warning << "the call's silence keeper has no Opus encoder";
      return;
    }
    bool covering = false;
    while (keeper_running.load(std::memory_order_acquire)) {
      keeper_stage.Set(MediaThreadStage::Sleep);
      std::this_thread::sleep_for(std::chrono::milliseconds(kPacketMs));
      const int64_t quiet_ms =
          SessionMs(std::chrono::steady_clock::now()) - capture_sent_ms.load(std::memory_order_acquire);
      const bool cover = quiet_ms >= kSilenceKeeperAfterMs;
      if (cover != covering) {
        covering = cover;
        EngineLog().info << (cover ? "outgoing audio kept alive with silence: the capture thread is at "
                                   : "the capture thread sends again; the silence keeper stops (it was at ")
                         << audio_io->IoStage().Name() << (cover ? "" : ")");
      }
      if (cover) {
        keeper_stage.Set(MediaThreadStage::Send);
        SendKeeperSilence(silence);
      }
    }
  }

  void SendKeeperSilence(const std::vector<uint8_t>& silence) {
    std::shared_ptr<PacketSendFn> send_fn;
    {
      std::lock_guard lock(mutex);
      if (spec.capture && packet_mode && packet_send) {
        send_fn = packet_send;
      }
    }
    if (!send_fn) {
      return;
    }
    MediaPacket pkt;
    pkt.payload = silence;
    try {
      std::lock_guard send_lock(packet_send_call_mu);
      const int64_t now = SessionMs(std::chrono::steady_clock::now());
      // The capture thread may have sent while we waited for the lock: then it carries the call again.
      if (retired.load(std::memory_order_acquire) ||
          now - capture_sent_ms.load(std::memory_order_acquire) < kSilenceKeeperAfterMs) {
        return;
      }
      SendAudioLocked(*send_fn, pkt, FirstSampleMs(kPacketSamples));
    } catch (...) {
    }
  }

  void StartVideoLoop() {
    video_running = true;
    video_stage.Set(MediaThreadStage::Idle);
    video_thread = std::thread([this]() {
      SetMediaThreadName("pp.video");
      RunVideoLoop();
    });
  }

  void JoinVideoThread(const char* context) {
    video_running = false;
    JoinThreadWatched(video_thread, context, "video", video_stage);
  }

  /**
   * Video thread only: take the camera lease (open runs on the device thread). A failed open drops
   * the request and records why; a request withdrawn while opening releases the lease again.
   */
  std::unique_ptr<CameraDeviceLease> OpenCameraLease() {
    CameraLeaseRequest request;
    {
      std::lock_guard lock(mutex);
      request.holder = session_id;
    }
    request.format.display_rotation_deg = camera_display_rotation.load(std::memory_order_relaxed);
    request.format.fps = kCameraFps;
    request.format.prefer_front_facing = camera_prefer_front.load(std::memory_order_relaxed);
    auto lease = DeviceArbiter().AcquireCamera(request);
    if (!lease && !DeviceArbiter().CanAcquire(MediaDeviceKind::Camera)) {
      // Held by another holder, or the camera is not responding (stuck on an earlier close): stay
      // wanted and open when it is free again — told once.
      if (CameraStuckTooLong()) {
        GiveUpCamera(kCameraStuckMessage);
        return nullptr;
      }
      // The reason is noted before the wait shows (whoever sees CameraWaitingForDevice finds why). Only this
      // thread sets the wait; the UI only clears it (a turn-off), so the read and the store need no exchange.
      if (!camera_waiting.load(std::memory_order_acquire)) {
        EngineLog().info << "camera waiting for the device: " << lease.error().message;
        NoteCameraFailure(CameraFailure::Kind::Busy, kCameraBusyMessage);
        camera_waiting.store(true, std::memory_order_release);
      }
      return nullptr;
    }
    camera_waiting.store(false, std::memory_order_relaxed);
    if (!lease) {
      // Noted before video goes off, as a refused permission is: whoever sees it off finds why.
      NoteCameraFailure(CameraFailure::Kind::Failed, lease.error().message);
      camera_prefer_front.store(true, std::memory_order_relaxed); // a failed facing is not asked for again
      camera_enabled.store(false, std::memory_order_release);
      PlatformLog("MediaEngine: camera: %s", lease.error().message.c_str());
      return nullptr;
    }
    if (!camera_enabled.load(std::memory_order_relaxed)) {
      return nullptr;
    }
    return std::move(*lease);
  }

  /** Video thread only. */
  void ConfigureLocalEncoder(const CameraGeometry& geometry) {
    // Created with the camera, not the session: playback-only and audio-only sessions never open a
    // hardware encoder (media-client-layers l3a).
    if (!video_codec) {
      video_codec = make_video_codec(VideoCodecRole::Encoder);
    }
    if (!video_codec) {
      return;
    }
    if (auto cfg = video_codec->ConfigureEncoder(geometry.encode_width, geometry.encode_height, kVideoFps); !cfg) {
      PlatformLog("MediaEngine: video encode unavailable: %s — local preview may still work; voice continues",
                  cfg.error().message.c_str());
    }
  }

  /** Video thread only: bitrate changes (ApplyTargets, any thread) land right before an encode. */
  void ApplyVideoBitrate(int64_t& applied_bps) {
    int64_t want = adaptation_target_video_bps.load(std::memory_order_relaxed);
    if (want <= 0 && video_level_profile.load(std::memory_order_relaxed)) {
      want = ProfileForVideoLevel(video_level.load(std::memory_order_relaxed)).target_bps;
    }
    if (video_codec && want > 0 && want != applied_bps) {
      video_codec->SetTargetBitrate(want);
      applied_bps = want;
    }
  }

  static VideoFrameRgba OrientFrame(VideoFrameRgba frame, int rotate_cw) {
    VideoFrameRgba rotated;
    if (rotate_cw == 90 && RotateRgba90Cw(frame, rotated)) {
      return rotated;
    }
    if (rotate_cw == 270 && RotateRgba90Ccw(frame, rotated)) {
      return rotated;
    }
    VideoFrameRgba twice;
    if (rotate_cw == 180 && RotateRgba90Cw(frame, rotated) && RotateRgba90Cw(rotated, twice)) {
      return twice;
    }
    return frame;
  }

  /** Video thread only: orient + crop → preview (mirrored like FaceTime / WhatsApp self-view, Kenneth
   *  2026-11-03 "视频显示自己是反的"); encode the un-mirrored frame → send on channel 1. */
  /** `capture_ts`: when the camera gave the frame (ms since the session started, MediaPacket::capture_ts). */
  void EncodeAndSend(VideoFrameRgba captured, const CameraGeometry& geometry, bool& need_keyframe, const bool encode,
                     const uint32_t capture_ts) {
    // Rotation follows the display turning mid-call (iOS: the phone's physical orientation); the
    // encode size stays the one chosen at open — ScaleCenterCropRgba cover-crops the rest.
    const CameraCaptureTransform opened{.rotate_cw = geometry.rotate_cw,
                                        .encode_width = geometry.encode_width,
                                        .encode_height = geometry.encode_height,
                                        .front_facing = geometry.front_facing};
    const int rotate_cw = CameraFrameRotateCw(opened, camera_display_rotation.load(std::memory_order_relaxed));
    // The local preview is drawn on this device's screen: upright relative to the screen's own orientation (iOS: the
    // interface, which an iPad turns to landscape), in the shape that orientation gives. It is a frame of its own when
    // it differs from the sent one (the phone turned under a locked screen, or an iPad in landscape).
    const int preview_rotate_cw = CameraPreviewRotateCw(opened);
    int preview_w = geometry.encode_width;
    int preview_h = geometry.encode_height;
    CameraPreviewSize(opened, preview_rotate_cw, preview_w, preview_h);
    const bool preview_apart =
        preview_rotate_cw != rotate_cw || preview_w != geometry.encode_width || preview_h != geometry.encode_height;
    if (preview_apart) {
      VideoFrameRgba preview_fitted;
      if (ScaleCenterCropRgba(OrientFrame(captured, preview_rotate_cw), preview_w, preview_h, preview_fitted)) {
        PublishLocalPreview(preview_fitted, geometry.mirror_preview);
        preview_frames.fetch_add(1, std::memory_order_relaxed);
      }
    }
    const VideoFrameRgba oriented = OrientFrame(std::move(captured), rotate_cw);
    VideoFrameRgba fitted;
    if (!ScaleCenterCropRgba(oriented, geometry.encode_width, geometry.encode_height, fitted)) {
      return;
    }
    if (!preview_apart) {
      PublishLocalPreview(fitted, geometry.mirror_preview);
      preview_frames.fetch_add(1, std::memory_order_relaxed);
    }
    if (!encode) {
      return; // a self-view frame between two sends
    }
    VideoFrameI420 i420;
    if (!RgbaToI420(fitted.rgba.data(), fitted.width, fitted.height, fitted.width * 4, true, i420)) {
      return;
    }
    if (!adaptation_send_video.load(std::memory_order_relaxed)) {
      need_keyframe = true; // the path cannot carry video now: nothing goes out; a keyframe starts it again
      tx_video_held.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    if (!video_codec || !video_codec->HasEncoder()) {
      tx_video_unsent.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    video_stage.Set(MediaThreadStage::Encode);
    const auto encode_started = std::chrono::steady_clock::now();
    auto encoded = video_codec->Encode(i420, need_keyframe);
    NoteEncodeTime(std::chrono::steady_clock::now() - encode_started);
    if (!encoded || encoded->annex_b.empty()) {
      tx_video_unsent.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    need_keyframe = false;
    std::shared_ptr<PacketSendFn> send_fn;
    {
      video_stage.Set(MediaThreadStage::LockMedia);
      std::lock_guard lock(mutex);
      if (packet_mode && packet_send) {
        send_fn = packet_send;
      }
    }
    if (!send_fn) {
      tx_video_unsent.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    MediaPacket pkt;
    pkt.channel_id = mesh::VideoChannel(video_level.load(std::memory_order_relaxed));
    pkt.seq = tx_video_seq.fetch_add(1) + 1;
    pkt.instance = tx_instance;
    pkt.capture_ts = capture_ts;
    pkt.mark = encoded->keyframe ? 1 : 0;
    pkt.payload = std::move(encoded->annex_b);
    try {
      video_stage.Set(MediaThreadStage::Send);
      std::lock_guard send_lock(packet_send_call_mu);
      if (!retired.load(std::memory_order_acquire)) { // a retired session never sends (Retire drains)
        const bool keyframe = pkt.mark != 0;
        (*send_fn)(pkt);
        tx_video_frames.fetch_add(1, std::memory_order_relaxed);
        if (keyframe) {
          tx_video_keyframes.fetch_add(1, std::memory_order_relaxed);
        }
      }
    } catch (...) {
    }
  }

  void NoteEncodeTime(const std::chrono::steady_clock::duration took) {
    const int64_t us = std::chrono::duration_cast<std::chrono::microseconds>(took).count();
    encode_us_total.fetch_add(us, std::memory_order_relaxed);
    encodes.fetch_add(1, std::memory_order_relaxed);
    int64_t max = encode_us_max.load(std::memory_order_relaxed);
    while (us > max && !encode_us_max.compare_exchange_weak(max, us, std::memory_order_relaxed)) {
    }
  }

  /** The camera lease lives on this thread: open when wanted, release when not, frames in between. */
  void RunVideoLoop() {
    const auto frame_period = std::chrono::milliseconds(1000 / kCameraFps);
    std::optional<std::chrono::steady_clock::time_point> last_encode;
    std::unique_ptr<CameraDeviceLease> camera;
    CameraGeometry geometry;
    bool need_keyframe = true;
    int64_t applied_bps = 0;
    // Camera start timing (video start took 4-6 s on device, 2026-09-29): request → lease (device thread queue + open)
    // → first frame. Steady clock: an NTP step must not skew it.
    std::optional<std::chrono::steady_clock::time_point> camera_requested;
    int64_t camera_lease_ms = 0;
    auto ms_since = [](std::chrono::steady_clock::time_point t) {
      return static_cast<int64_t>(
          std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t).count());
    };
    while (video_running.load()) {
      AutoreleasePoolScope pool; // this thread has no pool of its own: drain per turn (frame read, encode)
      if (video_need_keyframe.exchange(false, std::memory_order_acq_rel)) {
        need_keyframe = true;
      }
      const bool wanted = camera_enabled.load(std::memory_order_relaxed);
      if (!wanted) {
        camera_requested.reset();
      }
      // FlipCamera: release the open camera like a turn-off (the preview keeps its last frame);
      // the open below takes the other facing. A flip pending when the camera is off is dropped.
      if (camera_reopen_requested.exchange(false, std::memory_order_acq_rel) && wanted && camera) {
        video_stage.Set(MediaThreadStage::CloseCamera);
        camera.reset();
        camera_open.store(false, std::memory_order_release);
        camera_requested.reset(); // the open below is timed on its own (camera.start lease_ms)
        if (video_codec) {
          video_stage.Set(MediaThreadStage::ResetEncoder);
          video_codec->ResetEncoder();
        }
      }
      if (wanted && !camera && camera_waiting.load(std::memory_order_acquire) &&
          !DeviceArbiter().CanAcquire(MediaDeviceKind::Camera)) {
        video_stage.Set(MediaThreadStage::WaitCamera);
        if (CameraStuckTooLong()) {
          GiveUpCamera(kCameraStuckMessage);
          continue;
        }
        std::this_thread::sleep_for(kDeviceRetryPoll);
        continue;
      }
      if (wanted && !camera) {
        if (!camera_requested) {
          camera_requested = std::chrono::steady_clock::now();
        }
        video_stage.Set(MediaThreadStage::OpenCamera);
        camera = OpenCameraLease();
        if (camera) {
          camera_lease_ms = ms_since(*camera_requested);
          geometry = EncodeGeometry(camera->Geometry());
          camera_front_facing.store(geometry.front_facing, std::memory_order_relaxed);
          camera_open.store(true, std::memory_order_release);
          video_stage.Set(MediaThreadStage::ConfigureEncoder);
          encoder_restarts = 0; // each camera request gets its own replacements
          ConfigureLocalEncoder(geometry);
          (void)DropStuckEncoder();
          applied_bps = 0;
          need_keyframe = true;
        }
      } else if (!wanted && camera) {
        video_stage.Set(MediaThreadStage::CloseCamera);
        camera.reset();
        camera_open.store(false, std::memory_order_release);
        if (video_codec) {
          video_stage.Set(MediaThreadStage::ResetEncoder);
          video_codec->ResetEncoder();
        }
        ClearLocalPreview();
      }
      if (!camera) {
        video_stage.Set(MediaThreadStage::WaitCamera);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        continue;
      }
      const auto t0 = std::chrono::steady_clock::now();
      if (!video_codec && encoder_restarts > 0) {
        // The last encoder stopped responding: a new one, and an IDR to start its stream.
        video_stage.Set(MediaThreadStage::ConfigureEncoder);
        ConfigureLocalEncoder(geometry);
        applied_bps = 0;
        need_keyframe = true;
        if (DropStuckEncoder()) {
          continue;
        }
      }
      video_stage.Set(MediaThreadStage::SetBitrate);
      ApplyVideoBitrate(applied_bps);
      if (DropStuckEncoder()) {
        continue;
      }
      video_stage.Set(MediaThreadStage::WaitFrame);
      video_fetch_since_ms.store(SteadyNowMs(), std::memory_order_relaxed);
      auto frame = camera->NextFrame();
      video_fetch_since_ms.store(0, std::memory_order_relaxed);
      if (!frame) {
        if (camera->PermissionDenied()) {
          // No frame will ever come: say so, with where to allow it, instead of a camera that is "on" and black (a
          // phone that never showed the prompt again). The next turn of the loop closes the lease like the person
          // turning video off. The reason is noted before video goes off (whoever sees it off finds why), and only the
          // refused request is withdrawn: a switch the person flips at the same moment stays.
          EngineLog().info << "camera permission denied by the OS";
          NoteCameraFailure(CameraFailure::Kind::PermissionDenied, "camera permission denied");
          bool refused = true;
          (void)camera_enabled.compare_exchange_strong(refused, false, std::memory_order_acq_rel);
          continue;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        continue;
      }
      if (camera_requested) {
        logging::MetricsLine("camera.start")
            .Add("lease_ms", camera_lease_ms)
            .Add("first_frame_ms", ms_since(*camera_requested))
            .Emit();
        camera_requested.reset();
      }
      video_stage.Set(MediaThreadStage::Convert);
      const auto now = std::chrono::steady_clock::now();
      const bool encode = !last_encode || now - *last_encode >= kEncodeInterval;
      if (encode) {
        last_encode = now;
      }
      EncodeAndSend(std::move(*frame), geometry, need_keyframe, encode, static_cast<uint32_t>(SessionMs(now)));
      (void)DropStuckEncoder();
      const auto elapsed = std::chrono::steady_clock::now() - t0;
      video_stage.Set(MediaThreadStage::Sleep);
      if (elapsed < frame_period) {
        std::this_thread::sleep_for(frame_period - elapsed);
      }
    }
    // Leaving the loop closes the camera (the lease's destructor, device thread) — the step a stop
    // waits on here.
    video_stage.Set(MediaThreadStage::Exiting);
  }

  void OnRemoteOpusFrame(const MediaPacket& in) {
    const size_t size = in.payload.size();
    if (size == 0) {
      return;
    }
    const uint8_t* data = in.payload.data();
    RemoteAudioTrack* track = EnsureRemoteTrackLocked(in.stream_id);
    if (!track || !track->decoder) {
      return;
    }
    // Decoded at playout (packet-level jitter buffer: FEC on a gap needs the next packet).
    const int64_t recv_ms = util::MonotonicNowMs();
    // Steady clock for the jitter estimator (AudioPacket.recv_ms): a wall-clock (NTP) step would otherwise look like
    // packet lateness. rx_age / health compare MonotonicNowMs (recv_ms).
    const int64_t recv_mono_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count();
    ++track->rx_frames;
    track->last_rx_ms = recv_ms;
    AudioPacket packet;
    packet.seq = in.seq;
    packet.capture_ts = in.capture_ts;
    packet.instance = in.instance;
    packet.recv_ms = recv_mono_ms;
    if (const int samples = opus_packet_get_nb_samples(data, static_cast<opus_int32>(size), kSampleRate); samples > 0) {
      packet.duration_ms = samples * 1000 / kSampleRate;
    }
    packet.payload.assign(data, data + size);
    track->jitter.Push(std::move(packet));
    rx_audio_frames.fetch_add(1, std::memory_order_relaxed);
    last_rx_audio_ms.store(recv_ms, std::memory_order_relaxed);
  }

  /** Under `mutex`: the stream's decoder, made on its first packet; none past the limits. */
  std::shared_ptr<RemoteDecoder> RemoteDecoderLocked(uint32_t stream_id) {
    if (auto it = remote_decoders.find(stream_id); it != remote_decoders.end()) {
      return it->second;
    }
    if (wanted_remote_video) {
      if (!wanted_remote_video->contains(stream_id)) {
        return nullptr; // not among the streams wanted: dropped before decode
      }
    } else if (remote_decoders.size() >= std::min(kDefaultRemoteVideoDecoders, remote_video_ceiling)) {
      return nullptr; // first come: a stream past the default waits for a slot to free (ReleaseRemoteStream)
    }
    if (const auto restarts = decoder_restarts.find(stream_id);
        restarts != decoder_restarts.end() && restarts->second > kMaxCodecRestarts) {
      return nullptr; // its decoders kept hanging: no video from this stream this call
    }
    // Its codec is made on the decode thread (DecodeRemoteVideo): making a hardware codec waits on it, up to its create
    // budget, and this runs on the receiving thread under the media lock.
    auto decoder = std::make_shared<RemoteDecoder>();
    remote_decoders.emplace(stream_id, decoder);
    return decoder;
  }

  /** Under `mutex`: whether `decoder` is still the stream's (Stop / a drop / a migration did not replace it). */
  bool StillTheDecoderLocked(uint32_t stream_id, const std::shared_ptr<RemoteDecoder>& decoder) const {
    auto it = remote_decoders.find(stream_id);
    return it != remote_decoders.end() && it->second == decoder;
  }

  /** Not under `mutex`: one access unit through the stream's decoder, the frame to the screen. */
  /**
   * The receiving thread's part (the mesh's io lane, a relay reader): the access unit joins the stream's queue and the
   * decode thread decodes the queue in order. A stream past kMaxQueuedVideo is behind: what waits is dropped and a fresh
   * IDR asked for, as after a loss, so the picture catches up rather than lagging further.
   */
  void QueueRemoteVideo(const std::shared_ptr<Impl>& self, uint32_t stream_id, std::shared_ptr<RemoteDecoder> decoder,
                        const std::vector<uint8_t>& payload) {
    bool post = false;
    bool behind = false;
    {
      std::lock_guard lock(decoder->queue_mu);
      if (decoder->pending.size() >= kMaxQueuedVideo) {
        decoder->pending.clear();
        behind = true;
      }
      decoder->pending.push_back(payload);
      post = !std::exchange(decoder->draining, true);
    }
    if (behind) {
      if (video_behind_logs.fetch_add(1, std::memory_order_relaxed) < 5) {
        EngineLog().warning << "remote video decode behind stream=" << stream_id << ": " << kMaxQueuedVideo
                            << " access units dropped, asking for an IDR";
      }
      NoteVideoRefreshNeeded(stream_id);
    }
    if (post) {
      shared->video_decode->Post(
          [self, stream_id, decoder = std::move(decoder)]() { self->DrainRemoteVideo(stream_id, decoder); });
    }
  }

  /** Decode thread: the stream's queue, in order, until it is empty or the decoder is no longer the stream's. */
  void DrainRemoteVideo(uint32_t stream_id, const std::shared_ptr<RemoteDecoder>& decoder) {
    for (;;) {
      bool current = false;
      {
        std::lock_guard lock(mutex);
        current = active && StillTheDecoderLocked(stream_id, decoder);
      }
      std::vector<uint8_t> unit;
      {
        std::lock_guard lock(decoder->queue_mu);
        if (!current) {
          decoder->pending.clear(); // stopped, dropped or replaced: nothing left here to show
        }
        if (decoder->pending.empty()) {
          decoder->draining = false;
          return;
        }
        unit = std::move(decoder->pending.front());
        decoder->pending.pop_front();
      }
      DecodeRemoteVideo(stream_id, decoder, reinterpret_cast<const std::byte*>(unit.data()), unit.size());
    }
  }

  void DecodeRemoteVideo(uint32_t stream_id, const std::shared_ptr<RemoteDecoder>& decoder, const std::byte* data,
                         size_t size) {
    std::lock_guard decode(decoder->decode_mu);
    if (!decoder->codec) {
      {
        std::lock_guard lock(mutex);
        if (!active || !StillTheDecoderLocked(stream_id, decoder)) {
          return; // stopped (or dropped) since the drain looked: no codec to make for it
        }
      }
      decoder->codec = make_video_codec(VideoCodecRole::Decoder);
      if (!decoder->codec) {
        ForgetUnmadeDecoder(stream_id, decoder); // the next packet tries again
        return;
      }
    }
    IVideoCodec& codec = *decoder->codec;
    if (!codec.HasDecoder()) {
      if (auto configured = codec.ConfigureDecoder(); !configured) {
        if (codec.NotResponding()) {
          DropStuckDecoder(stream_id, decoder);
          return;
        }
        static std::atomic<bool> logged_cfg{false};
        if (!logged_cfg.exchange(true)) {
          PlatformLog("MediaEngine: ConfigureDecoder failed: %s", configured.error().message.c_str());
        }
        return;
      }
    }
    auto decoded = codec.Decode(reinterpret_cast<const uint8_t*>(data), size);
    if (!decoded && codec.NotResponding()) {
      DropStuckDecoder(stream_id, decoder);
      return;
    }
    if (!decoded) {
      // In the app log (SDL_Log never reaches the phone's log file), a few per call.
      if (video_decode_fail_logs.fetch_add(1, std::memory_order_relaxed) < 5) {
        EngineLog().warning << "remote H264 decode failed stream=" << stream_id << " size=" << size << ": "
                            << decoded.error().message;
      }
      NoteVideoRefreshNeeded(stream_id);
      if (decoded.error().message == kDecoderStalledError) {
        ResetStalledDecoder(stream_id, decoder);
      }
      return;
    }
    if (!decoded->has_value()) {
      // No frame to show yet (decoder filling its pipeline / waiting for an IDR): not an error.
      return;
    }
    {
      std::lock_guard lock(mutex);
      // Stopped, or the stream's decoder replaced while this one decoded: the frame is not this session's to show.
      if (!active || !StillTheDecoderLocked(stream_id, decoder)) {
        return;
      }
      if (auto it = decoder_resets.find(stream_id); it != decoder_resets.end()) {
        it->second.NoteFrame();
      }
    }
    PublishRemoteFrame(stream_id, std::move(**decoded));
  }

  /** Decode thread: the stream's codec could not be made; the entry goes so the next packet makes one again. */
  void ForgetUnmadeDecoder(uint32_t stream_id, const std::shared_ptr<RemoteDecoder>& decoder) {
    std::lock_guard lock(mutex);
    if (StillTheDecoderLocked(stream_id, decoder)) {
      remote_decoders.erase(stream_id);
    }
  }

  /**
   * A decoder that stopped responding (L016) is dropped — destroyed on its own thread when it lets
   * go — and the next packet makes a new one; it asks the sender for an IDR. Past kMaxCodecRestarts
   * the stream shows no video for the rest of the call.
   */
  void DropStuckDecoder(uint32_t stream_id, const std::shared_ptr<RemoteDecoder>& decoder) {
    std::lock_guard lock(mutex);
    if (!StillTheDecoderLocked(stream_id, decoder)) {
      return; // already dropped (or replaced): counted once
    }
    remote_decoders.erase(stream_id);
    decoder_resets.erase(stream_id);
    const int restarts = ++decoder_restarts[stream_id];
    EngineLog().warning << "remote H264 decoder not responding; dropped stream=" << stream_id
                        << " restarts=" << restarts << (restarts > kMaxCodecRestarts ? " (no more this call)" : "")
                        << " session=" << pp::logging::LogId(session_id);
    NoteVideoRefreshNeeded(stream_id);
  }

  /**
   * Video thread: the local encoder stopped responding (L016) — drop it (destroyed on its own thread
   * when it lets go); the next frame makes a new one. Past kMaxCodecRestarts the camera is given up
   * on. True when it was dropped.
   */
  bool DropStuckEncoder() {
    if (!video_codec || !video_codec->NotResponding()) {
      return false;
    }
    video_codec.reset();
    ++encoder_restarts;
    EngineLog().warning << "video encoder not responding; dropped restarts=" << encoder_restarts;
    if (encoder_restarts > kMaxCodecRestarts) {
      GiveUpCamera(kEncoderStuckMessage);
    }
    return true;
  }

  /** The camera cannot work this session: off, the person told why (and the roster withdrawn). */
  void GiveUpCamera(const char* message) {
    EngineLog().warning << "camera given up: " << message;
    // Noted before video goes off (whoever sees it off finds why).
    NoteCameraFailure(CameraFailure::Kind::NotResponding, message);
    camera_waiting.store(false, std::memory_order_relaxed);
    camera_enabled.store(false, std::memory_order_release);
  }

  /** A camera that waits for its device gives up once that device has been stuck device_give_up_after. */
  bool CameraStuckTooLong() {
    return DeviceArbiter().Health(MediaDeviceKind::Camera).stuck_ms >= limits.device_give_up_after.count();
  }

  /**
   * A decoder that stays stalled is rebuilt — two stalls in a row, at most twice per call, ten seconds apart. The
   * budget is kept under the media lock; the rebuild runs under the decoder's own (the caller holds it), not the media
   * lock. The next packet configures it again; it shows nothing until an IDR, which the stall has already asked for.
   */
  void ResetStalledDecoder(uint32_t stream_id, const std::shared_ptr<RemoteDecoder>& decoder) {
    const auto started = std::chrono::steady_clock::now();
    int resets = 0;
    bool exhausted = false;
    {
      std::lock_guard lock(mutex);
      // Stop / SoftMigrate may have dropped the decoder (and the budgets) since Decode returned — then
      // there is nothing to rebuild and no budget to start.
      if (!StillTheDecoderLocked(stream_id, decoder)) {
        return;
      }
      DecoderResetBudget& budget = decoder_resets[stream_id];
      const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(started.time_since_epoch()).count();
      if (!budget.NoteStall(now_ms)) {
        return;
      }
      resets = budget.Resets();
      exhausted = budget.Exhausted();
    }
    decoder->codec->ResetDecoder();
    const auto took_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    EngineLog().warning << "remote H264 decoder stalled; rebuilt stream=" << stream_id << " resets=" << resets
                        << (exhausted ? " (no more rebuilds this call)" : "") << " took_ms=" << took_ms;
  }

  /**
   * Stopped, or replaced by a newer session: from here this session only cleans up (FinishRetired,
   * on its own thread) and reports nothing. Never waits on a media thread or a device. Returns
   * whether anything ran (an idle session has nothing to clean up).
   */
  /**
   * Under `mutex`, as the session stops: what this session's video send did (`video.tx`), when the camera gave it
   * anything to send. With `video.rx` on the other side, a stream nobody received is told apart from one never sent.
   */
  void EmitVideoSendLocked() const {
    const uint64_t sent = tx_video_frames.load(std::memory_order_relaxed);
    const uint64_t held = tx_video_held.load(std::memory_order_relaxed);
    const uint64_t unsent = tx_video_unsent.load(std::memory_order_relaxed);
    if (sent + held + unsent == 0) {
      return;
    }
    logging::MetricsLine("video.tx")
        .Add("frames", static_cast<int64_t>(sent))
        .Add("keyframes", static_cast<int64_t>(tx_video_keyframes.load(std::memory_order_relaxed)))
        .Add("held", static_cast<int64_t>(held))
        .Add("unsent", static_cast<int64_t>(unsent))
        .Emit();
  }

  /** Under `mutex`, as the session stops: one metrics line per remote video stream (Send diagnostics carries it). */
  void EmitVideoArrivalsLocked() const {
    for (const auto& [stream_id, stats] : video_arrivals) {
      const VideoArrivalSummary a = stats.Summary();
      logging::MetricsLine("video.rx")
          .Add("stream", static_cast<int64_t>(stream_id))
          .Add("frames", static_cast<int64_t>(a.frames))
          .Add("lost", static_cast<int64_t>(a.lost))
          .Add("gap_p50_ms", a.gap_p50_ms)
          .Add("gap_p95_ms", a.gap_p95_ms)
          .Add("gap_max_ms", a.gap_max_ms)
          .Add("stalls", static_cast<int64_t>(a.stalls))
          .Add("bunched", static_cast<int64_t>(a.bunched))
          .Emit();
    }
  }

  bool BeginRetire() {
    retired.store(true, std::memory_order_release);
    std::lock_guard lock(mutex);
    const bool running =
        active || packet_mode || audio_io->ThreadsJoinable() || video_thread.joinable() || keeper_thread.joinable();
    if (running) {
      EngineLog().info << "media stop begin session=" << pp::logging::LogId(session_id);
      EmitVideoSendLocked();
      EmitVideoArrivalsLocked();
    }
    active = false;
    muted.store(false, std::memory_order_relaxed);
    RequestCameraOffLocked();
    started_at_ms.store(0, std::memory_order_relaxed);
    retired_send = std::move(packet_send);
    packet_send = nullptr;
    packet_mode = false;
    audio_io->SignalStop();
    video_running = false;
    keeper_running = false;
    ApplyStateLocked("closed");
    return running;
  }

  /**
   * Wait out a send already inside the callback (the transport's Detach unblocks a blocking write),
   * then drop the callback: from here no thread of this session calls it — they check `retired`
   * under the same lock. So the owner may destroy what the callback reaches as soon as Stop returns.
   */
  void DrainSend() {
    std::shared_ptr<PacketSendFn> abandoned;
    std::lock_guard drain(packet_send_call_mu);
    std::lock_guard lock(mutex);
    abandoned = std::move(retired_send);
  }

  /**
   * A retired session's cleanup, on its own thread: join its media threads, release the devices,
   * tear the codecs down. A step that hangs (a wedged OS device or hardware codec) holds only this
   * thread — and the devices this session still holds, which the arbiter hands to the next holder
   * once they are released (L016). The audio devices go before the video thread is joined, so a
   * stuck camera or encoder keeps no microphone.
   */
  void FinishRetired() {
    const auto stop_from = std::chrono::steady_clock::now();
    std::string stopping_session;
    {
      std::lock_guard lock(mutex);
      stopping_session = session_id;
    }
    // Which step of a stop hangs (codec teardown vs. capture / playout / camera joins).
    const auto timed_step = [&stopping_session](const char* step, const auto& run) {
      const auto from = std::chrono::steady_clock::now();
      run();
      const int64_t ms = MsSince(from);
      if (ms > kSlowStopStepMs) {
        EngineLog().warning << "media stop slow step=" << step << " ms=" << ms
                            << " session=" << pp::logging::LogId(stopping_session);
      } else {
        EngineLog().info << "media stop step=" << step << " ms=" << ms;
      }
    };
    timed_step("join_capture", [&] { audio_io->JoinIo("media stop"); });
    timed_step("join_keeper", [&] { JoinKeeperThread("media stop"); });
    timed_step("join_playout", [&] { audio_io->JoinPlayout("media stop"); });
    timed_step("release_audio", [&] {
      {
        std::lock_guard lock(mutex);
        ReleaseAudioLocked();
      }
      audio_io->DrainBeforeRouteReset();
      audio_io->ReleaseSession();
    });
    timed_step("join_video", [&] { JoinVideoThread("media stop"); });
    // Destroying a hardware codec can take ~1 s on a phone (or block for good when the vendor codec is wedged): taken
    // out under the lock, destroyed after it.
    timed_step("codecs", [&] {
      std::unique_ptr<IVideoCodec> codec;
      std::unordered_map<uint32_t, std::shared_ptr<RemoteDecoder>> decoders;
      {
        std::lock_guard lock(mutex);
        codec = std::move(video_codec);
        decoders.swap(remote_decoders);
        decoder_resets.clear();
        ClearVideoFrames();
        session_id.clear();
      }
    });
    EngineLog().info << "media stop done session=" << pp::logging::LogId(stopping_session)
                     << " ms=" << MsSince(stop_from);
  }

  /** The send callback a retired session dropped, released once no thread is inside it. */
  std::shared_ptr<PacketSendFn> retired_send;
  /** The session's audio devices (AR011). Last: destroyed first, joining what still runs while the rest is alive. */
  std::unique_ptr<AudioIo> audio_io;
};

MediaEngine::MediaEngine() : MediaEngine(MediaDeviceArbiter::Default()) {}

MediaEngine::MediaEngine(MediaDeviceArbiter& devices)
    : shared_(std::make_shared<Shared>()), retirements_(std::make_shared<Retirements>()) {
  redirectLogger("MediaEngine");
  shared_->own_devices = &devices;
  shared_->devices = &devices;
  impl_ = std::make_shared<Impl>(shared_);
  // An OS audio interruption (iOS) stops the audio units; reopen once the session is back (a no-op unless capturing).
  // That reopen also tries voice processing again: a reopen racing the interruption may have fallen back to SDL.
  interruption_handler_ = AudioSession::AddInterruptionEndedHandler([this]() {
    const std::shared_ptr<Impl> impl = Session();
    if (impl->audio_io->Running()) {
      impl->audio_io->RequestReopen(/*retry_voice=*/true);
    }
  });
}

MediaEngine::~MediaEngine() {
  AudioSession::RemoveInterruptionEndedHandler(interruption_handler_);
  Stop();
  // Before anything else lets go of the engine's state: a decode still queued is dropped here, and no session can be
  // released on the decode thread (its Stop joins it, which it cannot do from there).
  shared_->video_decode->Stop();
  // Product quit / owner teardown: give retired sessions a moment; one stuck on a device is left to
  // the process exit (it keeps what it uses alive).
  if (!WaitForRetiredSessions(kRetiredWaitOnDestroy)) {
    log().warning << "media engine destroyed while a stopped session still cleans up";
  }
}

std::shared_ptr<MediaEngine::Impl> MediaEngine::Session() const {
  std::lock_guard lock(session_mu_);
  return impl_;
}

std::shared_ptr<MediaEngine::Impl> MediaEngine::ReplaceSession() {
  auto fresh = std::make_shared<Impl>(shared_);
  std::lock_guard lock(session_mu_);
  return std::exchange(impl_, std::move(fresh));
}

bool MediaEngine::Retire(std::shared_ptr<Impl> session) {
  if (!session || !session->BeginRetire()) {
    return false;
  }
  if (AudioIo::PendingRoute pending = session->audio_io->TakePendingRoute(); pending.apply) {
    std::lock_guard lock(shared_->carried_route_mu);
    shared_->carried_route = std::move(pending);
  }
  session->DrainSend();
  {
    std::lock_guard lock(retirements_->mu);
    ++retirements_->running;
  }
  std::thread([retirements = retirements_, session = std::move(session)]() mutable {
    session->FinishRetired();
    session.reset();
    {
      std::lock_guard lock(retirements->mu);
      --retirements->running;
    }
    retirements->cv.notify_all();
  }).detach();
  return true;
}

bool MediaEngine::WaitForRetiredSessions(const std::chrono::milliseconds budget) {
  std::unique_lock lock(retirements_->mu);
  return retirements_->cv.wait_for(lock, budget, [this]() { return retirements_->running == 0; });
}

void MediaEngine::SetHardwareLimits(const HardwareLimits& limits) {
  {
    std::lock_guard lock(shared_->mu);
    shared_->limits = limits;
  }
  RefreshIdleSession();
}

void MediaEngine::WaitForVideoDecodeForTest() {
  // The decode thread is serial: a task posted now runs once every drain posted before it has emptied its queue.
  auto done = std::make_shared<std::promise<void>>();
  auto decoded = done->get_future();
  shared_->video_decode->Post([done] { done->set_value(); });
  (void)decoded.wait_for(std::chrono::seconds(10));
}

void MediaEngine::SetVideoCodecFactoryForTest(std::function<std::unique_ptr<IVideoCodec>()> make) {
  {
    std::lock_guard lock(shared_->mu);
    shared_->make_video_codec = std::move(make);
  }
  RefreshIdleSession();
}

void MediaEngine::SetEncodeInputObserverForTest(std::function<void(const int16_t* pcm, size_t samples)> observe) {
  {
    std::lock_guard lock(shared_->mu);
    shared_->encode_input_for_test = std::move(observe);
  }
  RefreshIdleSession();
}

void MediaEngine::SetHearingCheck(const bool on) {
  shared_->hearing_check.store(on, std::memory_order_relaxed);
}

void MediaEngine::SetSkipDeviceOpenForTest(bool skip) {
  shared_->skip_device_open_for_test.store(skip, std::memory_order_relaxed);
  {
    std::lock_guard lock(shared_->mu);
    if (skip && !shared_->test_devices) {
      shared_->test_devices = std::make_unique<MediaDeviceArbiter>(CreateNullMediaDeviceBackend());
    }
    shared_->devices = skip ? shared_->test_devices.get() : shared_->own_devices;
  }
  RefreshIdleSession();
}

void MediaEngine::RefreshIdleSession() {
  // Settings a session copies when made (devices, codec factory) are set before Start: an idle
  // session is replaced so it has them; a running one keeps what it started with.
  if (!Session()->active.load(std::memory_order_acquire)) {
    (void)Retire(ReplaceSession());
  }
}

Roe<void> MediaEngine::StartDuplex(const std::string& session_id, PacketSendFn send) {
  return Start(session_id, SessionSpec::Duplex(), std::move(send));
}

MediaEngine::SessionSpec MediaEngine::ActiveSpec() const {
  const std::shared_ptr<Impl> impl = Session();
  Impl::TimedGetterLock lock(*impl, "ActiveSpec");
  return impl->spec;
}

Roe<void> MediaEngine::Start(const std::string& session_id, const SessionSpec spec, PacketSendFn send) {
  if (session_id.empty()) {
    return Error("session id required");
  }
  if (!spec.capture && !spec.playback) {
    return Error("media session needs capture or playback");
  }
  auto next_send = std::make_shared<PacketSendFn>(std::move(send));
  if (spec.capture && !*next_send) {
    return Error("SFU send callback required");
  }
  const std::shared_ptr<Impl> current = Session();
  std::shared_ptr<PacketSendFn> abandoned_send;
  bool send_swap = false;
  {
    std::lock_guard lock(current->mutex);
    if (current->active && current->session_id == session_id && current->packet_mode && current->spec == spec) {
      // SoftMigrate from libp2p→media_relay: swap callback; capture may still hold old shared_ptr.
      abandoned_send = std::move(current->packet_send);
      current->packet_send = std::move(next_send);
      send_swap = true;
    }
  }
  if (send_swap) {
    SwapSend(*current, std::move(abandoned_send));
    return {};
  }
  // Anything else is a new session: the one before (idle, or another call's) retires and cleans up
  // on its own thread — this never waits for its threads or devices.
  (void)Retire(ReplaceSession());
  const std::shared_ptr<Impl> impl = Session();
  {
    std::lock_guard lock(impl->mutex);
    if (auto codecs = impl->EnsureOpusCodecs(); !codecs) {
      impl->ReleaseAudioLocked();
      return codecs.error();
    }
    impl->packet_mode = true;
    impl->spec = spec;
    impl->packet_send = spec.capture ? std::move(next_send) : nullptr;
    impl->session_id = session_id;
    impl->active = true;
    impl->started_at_ms.store(util::MonotonicNowMs(), std::memory_order_relaxed);
    impl->ApplyStateLocked("connected");
    // The devices for both halves (and the playout's clock); this session encodes only when capturing.
    impl->audio_io->Start(AudioIo::Spec{spec.capture, spec.playback}, session_id);
    if (spec.capture) {
      impl->StartKeeperLoop(); // V067: never a call without a frame every packet length
    }
  }
  RunCarriedRoute(*impl, session_id);
  return {};
}

/** The route change a retired session of this call had not run: queued here (or applied, when nothing captures). */
void MediaEngine::RunCarriedRoute(Impl& impl, const std::string& session_id) {
  AudioIo::PendingRoute carried;
  {
    std::lock_guard lock(shared_->carried_route_mu);
    carried = std::exchange(shared_->carried_route, AudioIo::PendingRoute{});
  }
  if (!carried.apply) {
    return;
  }
  if (carried.holder != session_id) {
    EngineLog().info << "audio route change dropped: asked in another call";
    return;
  }
  EngineLog().info << "audio route change carried over the media restart";
  if (!impl.audio_io->RequestRouteChange(carried.apply)) {
    carried.apply(); // nothing captures: no recording stream for the OS to take
  }
}

void MediaEngine::SwapSend(Impl& impl, std::shared_ptr<PacketSendFn> abandoned_send) {
  // Drain any capture/video thread still inside the old send before the caller Detach's that
  // stream — otherwise SoftMigrate races into heap corruption.
  {
    std::lock_guard drain(impl.packet_send_call_mu);
    abandoned_send = nullptr;
  }
  // 1:1 libp2p also uses StartDuplex with stream_id=0 packets. SoftMigrate to media_relay must
  // drop that zombie track or it PLC-underruns forever and confuses stream_count (dogfood).
  // Do NOT wipe live media_relay RX tracks on duplicate StartDuplex send-swap (reattach storm).
  {
    std::lock_guard lock(impl.mutex);
    impl.audio_tracks.erase(0);
    {
      std::lock_guard lg(impl.rx_log_mu);
      impl.rx_logged_streams.erase(0);
    }
  }
  // Android speaker / communication-mode route changes around SoftMigrate can leave the open
  // SDL recording device feeding zeros while encode still runs (mic_lvl→0, tx_frames rising).
  // Desktop SoftMigrate send-swap must not close/reopen SDL (malloc/double-free on Leave).
  if (AudioSession::CaptureReopenSettleDelayMs() > 0) {
    RequestAudioDeviceReopen();
  }
  RequestVideoKeyframe();
}

void MediaEngine::OnInboundPacket(const MediaPacket& packet) {
  const std::shared_ptr<Impl> impl = Session();
  // Audio is taken under mutex: ReleaseAudioLocked (stop, a failed Start) destroys the remote tracks' Opus decoders
  // while the media_relay client reader can already deliver frames (guest attach dogfood crash). Video is decoded after
  // it, on the engine's decode thread (this runs on the mesh's io lane): only its decoder is found under it, and the
  // access unit is queued.
  std::shared_ptr<Impl::RemoteDecoder> video_decoder;
  {
    std::unique_lock lock(impl->mutex);
    if (!impl->active || !impl->packet_mode || !impl->spec.playback || packet.payload.empty()) {
      return;
    }
    // PublisherStreamIdForIdentity("") == 1. Never a real media_relay publisher — only the
    // inbound 1:1 path with a missing peer_key. Drop so SoftMigrate cannot leave a PLC zombie.
    if (packet.stream_id == 1u) {
      return;
    }
    {
      // Log the first packet per stream_id per process (PreferLocal multi-peer RX).
      // Cleared on SoftMigrate StartDuplex send-swap so post-migrate RX is visible again.
      bool log_this = false;
      {
        std::lock_guard lg(impl->rx_log_mu);
        log_this = impl->rx_logged_streams.insert(packet.stream_id).second;
      }
      if (log_this) {
        log().info << "OnInboundPacket first stream=" << packet.stream_id << " ch=" << packet.channel_id
                   << " seq=" << packet.seq << " bytes=" << packet.payload.size()
                   << " session=" << pp::logging::LogId(impl->session_id);
      }
    }
    if (mesh::IsAudioChannel(packet.channel_id)) {
      impl->OnRemoteOpusFrame(packet);
    } else if (mesh::IsVideoChannel(packet.channel_id)) {
      impl->video_arrivals[packet.stream_id].Note(
          packet.seq,
          std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
              .count(),
          packet.mark != 0);
      video_decoder = impl->RemoteDecoderLocked(packet.stream_id);
    }
  }
  if (video_decoder) {
    impl->QueueRemoteVideo(impl, packet.stream_id, std::move(video_decoder), packet.payload);
  }
}

void MediaEngine::ReleaseRemoteStream(const uint32_t stream_id) {
  const std::shared_ptr<Impl> impl = Session();
  if (impl->ReleaseRemoteStream(stream_id)) {
    log().info << "remote stream released stream=" << stream_id << " session=" << pp::logging::LogId(ActiveSessionId());
  }
}

void MediaEngine::SetWantedRemoteVideo(std::optional<std::vector<uint32_t>> streams) {
  const std::shared_ptr<Impl> impl = Session();
  std::string wanted = "first_come";
  if (streams) {
    wanted.clear();
    for (const uint32_t stream : *streams) {
      wanted += (wanted.empty() ? "" : ",") + std::to_string(stream);
    }
    wanted = "[" + wanted + "]";
  }
  const std::vector<uint32_t> dropped = impl->SetWantedRemoteVideo(streams);
  std::string dropped_text;
  for (const uint32_t stream : dropped) {
    dropped_text += (dropped_text.empty() ? "" : ",") + std::to_string(stream);
  }
  log().info << "remote video wanted=" << wanted << " ceiling=" << impl->remote_video_ceiling << " dropped=["
             << dropped_text << "] session=" << pp::logging::LogId(ActiveSessionId());
}

std::size_t MediaEngine::RemoteVideoCeiling() const {
  return ::pp::media::RemoteVideoCeiling();
}

bool MediaEngine::IsPacketMode() const {
  const std::shared_ptr<Impl> impl = Session();
  Impl::TimedGetterLock lock(*impl, "IsPacketMode");
  return impl->packet_mode;
}

void MediaEngine::ApplyTargets(const MediaTargets& targets) {
  const std::shared_ptr<Impl> impl = Session();
  if (impl->adaptation_send_video.exchange(targets.send_video, std::memory_order_relaxed) != targets.send_video) {
    EngineLog().info << "video send " << (targets.send_video ? "resumed" : "paused") << " by adaptation";
  }
  impl->adaptation_target_video_bps.store(targets.video_bps, std::memory_order_relaxed);
  const int64_t audio_bps = targets.audio_bps > 0 ? targets.audio_bps : MediaTargets::kDefaultAudioBps;
  impl->adaptation_target_audio_bps.store(audio_bps, std::memory_order_relaxed);
  // Bitrates are applied by the threads that encode, right before their next frame (encoders are
  // not thread-safe — calling opus_encoder_ctl here raced opus_encode, TSan). A paused send is the
  // video thread's too: it keeps the camera and its preview, and skips the encode.
}

double MediaEngine::PathPressure() const {
  const std::shared_ptr<Impl> impl = Session();
  return impl->path_pressure.load(std::memory_order_relaxed);
}

void MediaEngine::NoteOutboundDrop() {
  const std::shared_ptr<Impl> impl = Session();
  impl->outbound_drops.fetch_add(1, std::memory_order_relaxed);
}

MediaEngineHealth MediaEngine::HealthSnapshot() const {
  const std::shared_ptr<Impl> impl = Session();
  MediaEngineHealth h;
  h.active = impl->active.load(std::memory_order_relaxed);
  // Started and not stopped — also while running without an audio device (RX muted, device still
  // opening); a stopped engine's counters are not the call's.
  h.engine_running = h.active;
  h.muted = impl->muted.load(std::memory_order_relaxed);
  h.path_pressure = impl->path_pressure.load(std::memory_order_relaxed);
  h.opus_target_bps = impl->adaptation_target_audio_bps.load(std::memory_order_relaxed);
  h.outbound_drops = impl->outbound_drops.load(std::memory_order_relaxed);
  h.playout_underruns = impl->playout_underruns_total.load(std::memory_order_relaxed);
  h.plc_frames = impl->plc_frames_total.load(std::memory_order_relaxed);
  h.fec_frames = impl->fec_frames_total.load(std::memory_order_relaxed);
  h.concealed_ms = impl->concealed_samples_total.load(std::memory_order_relaxed) * 1000 / kSampleRate;
  h.rx_audio_frames = impl->rx_audio_frames.load(std::memory_order_relaxed);
  h.tx_audio_frames = impl->tx_audio_frames.load(std::memory_order_relaxed);
  h.last_rx_audio_ms = impl->last_rx_audio_ms.load(std::memory_order_relaxed);
  h.last_tx_audio_ms = impl->last_tx_audio_ms.load(std::memory_order_relaxed);
  h.rx_video_frames = impl->rx_video_frames.load(std::memory_order_relaxed);
  h.tx_video_frames = impl->tx_video_frames.load(std::memory_order_relaxed);
  h.tx_video_held = impl->tx_video_held.load(std::memory_order_relaxed);
  h.preview_frames = impl->preview_frames.load(std::memory_order_relaxed);
  if (impl->video_running.load(std::memory_order_relaxed)) {
    h.video_stage = impl->video_stage.Name();
    h.video_stage_ms = impl->video_stage.MsInStage();
    if (const int64_t since = impl->video_fetch_since_ms.load(std::memory_order_relaxed); since > 0) {
      h.video_fetch_ms = SteadyNowMs() - since;
    }
  }
  if (const uint64_t n = impl->encodes.load(std::memory_order_relaxed); n > 0) {
    h.encode_ms_avg =
        static_cast<double>(impl->encode_us_total.load(std::memory_order_relaxed)) / 1000.0 / static_cast<double>(n);
  }
  h.encode_ms_max = static_cast<double>(impl->encode_us_max.load(std::memory_order_relaxed)) / 1000.0;
  h.last_rx_video_ms = impl->last_rx_video_ms.load(std::memory_order_relaxed);
  h.video_target_bps = impl->adaptation_target_video_bps.load(std::memory_order_relaxed);
  h.local_level = impl->local_input_level.load(std::memory_order_relaxed);
  h.remote_level = impl->remote_output_level.load(std::memory_order_relaxed);
  MicWantedInputs mic_inputs;
  AudioIo::Health devices_health;
  {
    Impl::TimedGetterLock lock(*impl, "HealthSnapshot");
    devices_health = impl->audio_io->ReadHealth();
    h.audio_io = devices_health.audio_io;
    h.io_underruns = devices_health.io_underruns;
    h.stream_count = impl->audio_tracks.size();
    h.packet_mode = impl->packet_mode;
    h.capture_available = devices_health.capture_available;
    h.capture_lost = devices_health.capture_lost;
    h.mic_silent_ms = devices_health.mic_silent_ms;
    mic_inputs.engine_running = h.engine_running;
    mic_inputs.capture_wanted = impl->spec.capture;
    mic_inputs.muted = h.muted;
    mic_inputs.capture_device_open = devices_health.capture_device_open;
    for (const auto& [id, stats] : impl->video_arrivals) {
      h.video_arrivals.push_back(VideoStreamArrival{.stream_id = id, .arrival = stats.Summary()});
    }
    h.streams.reserve(impl->audio_tracks.size());
    for (const auto& [id, track] : impl->audio_tracks) {
      if (!track) {
        continue;
      }
      MediaStreamHealth s;
      s.stream_id = id;
      s.rx_frames = track->rx_frames;
      s.last_rx_ms = track->last_rx_ms;
      s.peak_level = track->peak_level;
      if (impl->hearing_check.load(std::memory_order_relaxed)) {
        const HearingMeter::Reading heard = track->hearing.Read(util::MonotonicNowMs());
        s.heard_tone_hz = heard.tone_hz;
        s.heard_level = heard.level;
        s.heard_since_ms = heard.since_ms;
      }
      h.streams.push_back(s);
      h.jitter_target_ms =
          std::max(h.jitter_target_ms, static_cast<int64_t>(track->jitter.TargetFrames()) * track->jitter.PacketMs());
      h.jitter_depth_ms = std::max(h.jitter_depth_ms, track->jitter.DepthMs());
      h.jitter_silence_drops += track->jitter.silence_drops();
      h.jitter_speech_drops += track->jitter.speech_drops();
      h.jitter_late_drops += track->jitter.drops_late();
    }
  }
  // Watch only. The OS facts are read here, outside the lock, and nothing below touches a device or a thread.
  mic_inputs.os_has_session = AudioSession::IsInterrupted();
  h.os_has_session = mic_inputs.os_has_session;
  if (const int64_t taken_since = AudioOwner::Instance().Read()->session_taken_since_ms; taken_since > 0) {
    h.session_taken_ms = std::max<int64_t>(1, util::MonotonicNowMs() - taken_since);
  }
  if (const std::optional<AudioSession::ReconcileReport> report = AudioSession::ReadReconcileReport()) {
    h.reconcile_device = report->device;
    h.reconcile_observed = report->observed;
    h.reconcile_ms = std::max<int64_t>(1, util::MonotonicNowMs() - report->since_ms);
  }
  mic_inputs.route_change_pending = devices_health.route_change_pending;
  if (MicWantedButNotOpen(mic_inputs)) {
    mic_inputs.permission_granted = AudioSession::RecordPermission() == MicPermission::Granted;
  }
  const bool missing = MicWantedButNotOpen(mic_inputs);
  const MicMissingClock::Reading mic =
      impl->mic_missing_clock.Step(missing, mic_inputs.capture_device_open, SteadyNowMs());
  // The engine itself opening or re-opening audio (read only: the capture thread's stage and its reopen flags) is
  // not a missing microphone for up to kMicOpenGraceMs; the spell's log lines below keep the raw time.
  const bool engine_opening = devices_health.opening;
  h.mic_missing_ms = MicMissingReportedMs(mic.missing_ms, engine_opening);
  h.mic_ever_open = mic.ever_open;
  if (mic.began) {
    EngineLog().info << "mic wanted but no capture device is open: began audio_io=" << h.audio_io;
  }
  if (mic.ended_after_ms > 0) {
    EngineLog().info << "mic wanted but no capture device is open: ended after_ms=" << mic.ended_after_ms
                     << " audio_io=" << h.audio_io << " device_open=" << (mic_inputs.capture_device_open ? 1 : 0);
  }
  return h;
}

void MediaEngine::Stop() {
  // The session's threads and devices are released on its own thread (FinishRetired): a stop never waits on hardware,
  // so the calls owner going on with the next invite cannot be held by it.
  (void)Retire(ReplaceSession());
}

void MediaEngine::SetMuted(bool muted) {
  const std::shared_ptr<Impl> impl = Session();
  impl->muted.store(muted, std::memory_order_relaxed);
  if (muted) {
    impl->local_input_level.store(0.f, std::memory_order_relaxed);
  }
}

bool MediaEngine::IsMuted() const {
  const std::shared_ptr<Impl> impl = Session();
  return impl->muted.load(std::memory_order_relaxed);
}

void MediaEngine::RequestAudioRouteChange(std::function<void()> apply) {
  if (!apply) {
    return;
  }
  const std::shared_ptr<Impl> impl = Session();
  if (impl->audio_io->RequestRouteChange(apply)) {
    return;
  }
  EngineLog().info << "audio route change applied at once (nothing captures)";
  apply(); // nothing captures: no recording stream for the OS to take
}

bool MediaEngine::AudioDevicesReopening() const {
  return Session()->audio_io->Reopening();
}

IMediaView::AudioRouteChange MediaEngine::AudioRouteChangeState() const {
  return Session()->audio_io->RouteChangeState();
}

void MediaEngine::SetCaptureClosesBeforeRouteChangeForTest(const bool closes) {
  shared_->capture_closes_before_route_for_test.store(closes ? 1 : 0, std::memory_order_relaxed);
}

void MediaEngine::RequestAudioDeviceReopen() {
  const std::shared_ptr<Impl> impl = Session();
  if (impl->audio_io->Running()) {
    impl->audio_io->RequestReopen();
  }
}

Roe<void> MediaEngine::SetCameraEnabled(bool enabled) {
  // Read on the caller's (UI) thread: iOS orientation is UIKit; the open itself runs elsewhere.
  return SetCameraEnabled(enabled, enabled ? CameraDisplayRotationDegrees() : 0);
}

Roe<void> MediaEngine::SetCameraEnabled(bool enabled, const int display_rotation) {
  const std::shared_ptr<Impl> impl = Session();
  std::lock_guard lock(impl->mutex);
  if (!impl->active) {
    return Error("Media session not active");
  }
  if (!enabled) {
    impl->RequestCameraOffLocked();
    return {};
  }
  if (!impl->spec.capture) {
    return Error("camera needs a capturing session");
  }
  if (impl->skip_device_open_for_test.load(std::memory_order_relaxed)) {
    return Error("camera skipped (test)");
  }
  // Async: the video thread takes the camera lease (opened on the media device thread). A failed
  // open flips IsCameraEnabled back to false and is reported through TakeCameraFailure.
  impl->camera_display_rotation.store(display_rotation, std::memory_order_relaxed);
  impl->camera_enabled.store(true, std::memory_order_relaxed);
  if (!impl->video_thread.joinable()) {
    impl->StartVideoLoop();
  }
  return {};
}

Roe<void> MediaEngine::FlipCamera() {
  const std::shared_ptr<Impl> impl = Session();
  std::lock_guard lock(impl->mutex);
  if (!impl->active) {
    return Error("Media session not active");
  }
  if (!impl->camera_enabled.load(std::memory_order_relaxed)) {
    return Error("camera is off");
  }
  if (!impl->camera_open.load(std::memory_order_acquire)) {
    return Error("camera is still opening"); // the facing is not known yet; a tap this early does nothing
  }
  if (impl->camera_reopen_requested.load(std::memory_order_acquire)) {
    return {}; // one flip is already on its way; a second tap does not undo it
  }
  // The video thread owns the lease: it releases the open camera and takes the other facing, with
  // the display rotation it already has (UpdateCameraDisplayRotation keeps that current). The target
  // is the opposite of the camera actually open, so a device that gave the same camera twice still flips.
  impl->camera_prefer_front.store(!impl->camera_front_facing.load(std::memory_order_relaxed),
                                  std::memory_order_relaxed);
  impl->camera_reopen_requested.store(true, std::memory_order_release);
  return {};
}

bool MediaEngine::CameraFrontFacing() const {
  const std::shared_ptr<Impl> impl = Session();
  return impl->camera_front_facing.load(std::memory_order_relaxed);
}

void MediaEngine::SetVideoLevel(const uint8_t level) {
  const std::shared_ptr<Impl> impl = Session();
  if (!mesh::IsVideoLevel(level)) {
    return;
  }
  impl->video_level.store(level, std::memory_order_relaxed);
  impl->video_level_profile.store(true, std::memory_order_relaxed);
}

uint8_t MediaEngine::VideoLevel() const {
  const std::shared_ptr<Impl> impl = Session();
  return impl->video_level.load(std::memory_order_relaxed);
}

void MediaEngine::UpdateCameraDisplayRotation(const int display_rotation_deg) {
  const std::shared_ptr<Impl> impl = Session();
  impl->camera_display_rotation.store(display_rotation_deg, std::memory_order_relaxed);
}

std::optional<CameraFailure> MediaEngine::TakeCameraFailure() {
  const std::shared_ptr<Impl> impl = Session();
  std::lock_guard lock(impl->camera_failure_mu);
  return std::exchange(impl->camera_failure, std::nullopt);
}

bool MediaEngine::IsCameraEnabled() const {
  const std::shared_ptr<Impl> impl = Session();
  return impl->camera_enabled.load(std::memory_order_acquire); // off after a failure: its reason is noted
}

bool MediaEngine::CameraWaitingForDevice() const {
  const std::shared_ptr<Impl> impl = Session();
  return impl->camera_enabled.load(std::memory_order_relaxed) && impl->camera_waiting.load(std::memory_order_acquire);
}

bool MediaEngine::HasRemoteVideo() const {
  const std::shared_ptr<Impl> impl = Session();
  return impl->has_remote_video.load(std::memory_order_relaxed);
}

bool MediaEngine::IsRemoteVideoStalling() const {
  const std::shared_ptr<Impl> impl = Session();
  if (!impl->has_remote_video.load(std::memory_order_relaxed)) {
    return false;
  }
  const int64_t last = impl->last_remote_video_ms.load(std::memory_order_relaxed);
  if (last <= 0) {
    return false;
  }
  const int64_t age = util::MonotonicNowMs() - last;
  return age >= kRemoteVideoStallSoftMs && age < kRemoteVideoStallHardMs;
}

bool MediaEngine::IsRemoteVideoLive(const int64_t within_ms) const {
  const std::shared_ptr<Impl> impl = Session();
  if (!impl->has_remote_video.load(std::memory_order_relaxed)) {
    return false;
  }
  const int64_t last = impl->last_remote_video_ms.load(std::memory_order_relaxed);
  return last > 0 && util::MonotonicNowMs() - last < within_ms;
}

bool MediaEngine::EverHadRemoteVideo() const {
  const std::shared_ptr<Impl> impl = Session();
  return impl->ever_had_remote_video.load(std::memory_order_relaxed);
}

void MediaEngine::ClearRemoteVideo() {
  const std::shared_ptr<Impl> impl = Session();
  impl->ClearRemoteVideoFrames();
}

void MediaEngine::RefreshRemoteVideoHealth() {
  const std::shared_ptr<Impl> impl = Session();
  if (!impl->active.load()) {
    return;
  }
  const int64_t now = util::MonotonicNowMs();
  std::string state;
  {
    Impl::TimedGetterLock lock(*impl, "RefreshRemoteVideoHealth");
    state = impl->connection_state;
  }
  if (state == "failed" || state == "closed") {
    impl->ClearRemoteVideoFrames();
    return;
  }
  if (!impl->has_remote_video.load(std::memory_order_relaxed)) {
    return;
  }
  std::lock_guard lock(impl->video_frame_mutex);
  int64_t newest_ms = 0;
  uint32_t newest_stream = 0;
  for (auto it = impl->last_video_ms_by_stream.begin(); it != impl->last_video_ms_by_stream.end();) {
    if (it->second > 0 && (now - it->second) >= kRemoteVideoStallHardMs) {
      EngineLog().debug << "remote video cleared stream_age_ms=" << (now - it->second);
      impl->remote_video_by_stream.erase(it->first);
      it = impl->last_video_ms_by_stream.erase(it);
      continue;
    }
    if (it->second >= newest_ms) {
      newest_ms = it->second;
      newest_stream = it->first;
    }
    ++it;
  }
  if (impl->last_video_ms_by_stream.empty()) {
    impl->remote_video_frame = {};
    impl->has_remote_video.store(false, std::memory_order_relaxed);
    impl->last_remote_video_ms.store(0, std::memory_order_relaxed);
    return;
  }
  impl->last_remote_video_ms.store(newest_ms, std::memory_order_relaxed);
  auto live = impl->remote_video_by_stream.find(newest_stream);
  if (live != impl->remote_video_by_stream.end()) {
    impl->remote_video_frame = live->second;
  }
}

bool MediaEngine::VideoEncoderAvailable() const {
  // Host capability, not session state: the local encoder only exists while the camera is on.
  return PlatformVideoEncoderSupported();
}

void MediaEngine::NoteUplinkBudget(int64_t per_user_up_bps) {
  const std::shared_ptr<Impl> impl = Session();
  impl->last_uplink_bps.store(per_user_up_bps, std::memory_order_relaxed);
}

int64_t MediaEngine::UplinkBudget() const {
  const std::shared_ptr<Impl> impl = Session();
  return impl->last_uplink_bps.load(std::memory_order_relaxed);
}

void MediaEngine::RequestVideoKeyframe() {
  const std::shared_ptr<Impl> impl = Session();
  impl->video_need_keyframe.store(true, std::memory_order_release);
}

std::vector<uint32_t> MediaEngine::TakePendingVideoRefreshStreamIds() {
  const std::shared_ptr<Impl> impl = Session();
  std::lock_guard lock(impl->video_refresh_mu);
  std::vector<uint32_t> out(impl->pending_video_refresh_streams.begin(), impl->pending_video_refresh_streams.end());
  impl->pending_video_refresh_streams.clear();
  return out;
}

std::vector<uint32_t> MediaEngine::PendingVideoRefreshStreamsForTest() const {
  const std::shared_ptr<Impl> impl = Session();
  std::lock_guard lock(impl->video_refresh_mu);
  return {impl->pending_video_refresh_streams.begin(), impl->pending_video_refresh_streams.end()};
}

bool MediaEngine::IsActive() const {
  const std::shared_ptr<Impl> impl = Session();
  return impl->active.load();
}

std::string MediaEngine::ActiveSessionId() const {
  const std::shared_ptr<Impl> impl = Session();
  Impl::TimedGetterLock lock(*impl, "ActiveSessionId");
  return impl->session_id;
}

int64_t MediaEngine::StartedAtMs() const {
  const std::shared_ptr<Impl> impl = Session();
  return impl->started_at_ms.load(std::memory_order_relaxed);
}

bool MediaEngine::HasLocalCapture() const {
  const std::shared_ptr<Impl> impl = Session();
  return impl->audio_io->CaptureAvailable();
}

float MediaEngine::LocalInputLevel() const {
  const std::shared_ptr<Impl> impl = Session();
  return impl->local_input_level.load(std::memory_order_relaxed);
}

float MediaEngine::RemoteOutputLevel() const {
  const std::shared_ptr<Impl> impl = Session();
  return impl->remote_output_level.load(std::memory_order_relaxed);
}

void MediaEngine::SetOnVideoFrame(std::function<void()> on_frame) {
  std::lock_guard lock(shared_->on_video_frame_mu);
  shared_->on_video_frame = std::move(on_frame);
}

bool MediaEngine::CopyLocalVideoFrame(VideoTileFrame& out) const {
  const std::shared_ptr<Impl> impl = Session();
  std::lock_guard lock(impl->video_frame_mutex);
  if (impl->local_video_frame.rgba.empty()) {
    return false;
  }
  out = impl->local_video_frame;
  return true;
}

bool MediaEngine::CopyRemoteVideoFrame(VideoTileFrame& out) const {
  const std::shared_ptr<Impl> impl = Session();
  std::lock_guard lock(impl->video_frame_mutex);
  if (impl->remote_video_frame.rgba.empty()) {
    return false;
  }
  out = impl->remote_video_frame;
  return true;
}

bool MediaEngine::CopyRemoteVideoFrameForStream(uint32_t stream_id, VideoTileFrame& out) const {
  const std::shared_ptr<Impl> impl = Session();
  std::lock_guard lock(impl->video_frame_mutex);
  auto it = impl->remote_video_by_stream.find(stream_id);
  if (it == impl->remote_video_by_stream.end() || it->second.rgba.empty()) {
    return false;
  }
  out = it->second;
  return true;
}

namespace {

/** Under the frame lock: `frame` copied to `out` only when it is not the caller's `last_seq`. */
IMediaView::FrameRead CopyFrameIfNewLocked(const IMediaView::VideoTileFrame& frame, const uint64_t last_seq,
                                           IMediaView::VideoTileFrame& out) {
  if (frame.rgba.empty()) {
    return IMediaView::FrameRead::None;
  }
  if (frame.seq == last_seq) {
    return IMediaView::FrameRead::Same;
  }
  out = frame;
  return IMediaView::FrameRead::New;
}

} // namespace

IMediaView::FrameRead MediaEngine::CopyLocalVideoFrameIfNew(const uint64_t last_seq, VideoTileFrame& out) const {
  const std::shared_ptr<Impl> impl = Session();
  std::lock_guard lock(impl->video_frame_mutex);
  return CopyFrameIfNewLocked(impl->local_video_frame, last_seq, out);
}

IMediaView::FrameRead MediaEngine::CopyRemoteVideoFrameIfNew(const uint64_t last_seq, VideoTileFrame& out) const {
  const std::shared_ptr<Impl> impl = Session();
  std::lock_guard lock(impl->video_frame_mutex);
  return CopyFrameIfNewLocked(impl->remote_video_frame, last_seq, out);
}

IMediaView::FrameRead MediaEngine::CopyRemoteVideoFrameForStreamIfNew(const uint32_t stream_id, const uint64_t last_seq,
                                                                      VideoTileFrame& out) const {
  const std::shared_ptr<Impl> impl = Session();
  std::lock_guard lock(impl->video_frame_mutex);
  auto it = impl->remote_video_by_stream.find(stream_id);
  if (it == impl->remote_video_by_stream.end()) {
    return FrameRead::None;
  }
  return CopyFrameIfNewLocked(it->second, last_seq, out);
}

bool MediaEngine::HasRemoteVideoForStream(uint32_t stream_id) const {
  const std::shared_ptr<Impl> impl = Session();
  std::lock_guard lock(impl->video_frame_mutex);
  auto it = impl->remote_video_by_stream.find(stream_id);
  return it != impl->remote_video_by_stream.end() && !it->second.rgba.empty();
}

} // namespace pp::media
