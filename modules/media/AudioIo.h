#pragma once
// A media session's audio devices, apart from its data flow (audio-resilience AR011; DESIGN § The audio I/O). It owns
// the mic and speaker leases (the voice-processing pair or separate devices, and the fallback between them), the OS
// audio session's activation and its release, every open, reopen and rebuild (starvation, a reopen asked for, the
// devices free again), route changes around the mic, and the reaction to the OS holding the audio. Its io thread reads
// the mic and hands the call packets of capture (or paced silence, saying why); its playout thread keeps the speaker's
// queue fed with the frames the call mixes. The call (MediaEngine) encodes, sends, decodes and mixes.
//
// Lock order: AudioIo never calls its client while holding its own lock; the client may call AudioIo under its own.

#include "media/AudioOwner.h"
#include "media/AudioSession.h"
#include "media/MediaDeviceArbiter.h"
#include "common/Error.h"
#include "media/MediaThreadStage.h"
#include "media/types/IMediaView.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace pp::media {

/** The call's audio format: 48 kHz mono s16, 20 ms device frames, 40 ms packets (A029). */
namespace audio_io {
inline constexpr int kSampleRate = 48000;
inline constexpr int kChannels = 1;
inline constexpr int kFrameMs = 20;
inline constexpr int kFrameSamples = kSampleRate * kFrameMs / 1000;
/** Bytes of one 20 ms mono s16 frame on the speaker. */
inline constexpr int kFrameBytes = kFrameSamples * static_cast<int>(sizeof(int16_t));
/**
 * One sent Opus packet holds 40 ms (two 20 ms device frames): half the packets of 20 ms, and with them half the
 * per-packet headers — 41 kbit/s less on the wire per stream to the hop, for 20 ms more delay (A029). Playout still
 * runs in 20 ms slots and takes any packet length a peer sends (its Opus TOC says).
 */
inline constexpr int kPacketMs = 40;
inline constexpr int kPacketSamples = kSampleRate * kPacketMs / 1000;
/** Never more than this many playout slots per 20 ms wake-up (startup / after a stall). */
inline constexpr int kPlayoutMaxSlotsPerTick = 3;
} // namespace audio_io

/** One packet's worth (audio_io::kPacketSamples) of capture, handed to the call on the io thread. */
struct CapturedAudio {
  enum class Kind {
    /** The mic's samples. */
    Mic,
    /** Zeros: the mic gave nothing for a while (paced at the packet length when sent). */
    Starved,
    /** Zeros: no capture device (paced at the packet length when sent). */
    NoDevice,
  };
  Kind kind = Kind::Mic;
  /** kPacketSamples samples. */
  const int16_t* pcm = nullptr;
  /** Mic: samples read before now up to this packet's end (its first sample's time is that much before now). */
  size_t queued_samples = 0;
  /** The OS holds the audio session (AudioSession::IsInterrupted, read once per io step): send silence. */
  bool os_has_session = false;
  /** The capture runs on the voice-processing unit (it suppresses noise itself). */
  bool voice = false;
};

/** The call's side of AudioIo. */
class AudioIoClient {
public:
  virtual ~AudioIoClient() = default;

  /** io thread: a packet of capture. Returns whether the call sends it (a silence packet sent is then paced). */
  virtual bool OnCaptured(const CapturedAudio& audio) = 0;
  /** io thread: nothing captured this step (a read gave nothing; a playback-only session's frame time). */
  virtual void OnCaptureQuiet() = 0;
  /** io thread: the capture devices were (re)opened (the noise suppressor starts over). */
  virtual void OnCaptureOpened() {}
  /**
   * Playout thread, every 20 ms: mix up to `slots` frames of kFrameSamples into `frames`, as `voice_out` (the
   * voice-processing unit plays them) asks; `has_output`: a speaker will take them. Returns the frames mixed (0:
   * nothing to play). Called with no AudioIo lock held.
   */
  virtual int MixPlayout(int slots, bool has_output, bool voice_out, int16_t* frames) = 0;
  /** Any thread: the person muted the mic (a mic gone quiet while muted is not silent, DESIGN § Mic health). */
  virtual bool MicMuted() const { return false; }
};

class AudioIo {
public:
  struct Options {
    MediaDeviceArbiter* devices = nullptr;
    /** Tests: skip the device opens and the OS session (silence TX only). */
    const std::atomic<bool>* skip_device_open = nullptr;
    /** Tests: -1 the platform decides whether a route change closes the mic first; 0 / 1 forced. */
    const std::atomic<int>* capture_closes_before_route = nullptr;
  };
  struct Spec {
    bool capture = true;
    bool playback = true;
  };
  /** The device half of MediaEngineHealth / IMediaView. */
  struct Health {
    /** "vpio", "sdl" or "none". */
    const char* audio_io = "none";
    uint64_t io_underruns = 0;
    bool capture_available = false;
    bool capture_lost = false;
    bool capture_device_open = false;
    /** Opening or reopening the devices (or a reopen asked for): not a missing mic yet. */
    bool opening = false;
    bool route_change_pending = false;
    /** The mic's level has stayed below the silence floor this long, unmuted (DESIGN § Mic health is a level); 0: not. */
    int64_t mic_silent_ms = 0;
  };

  AudioIo(Options options, AudioIoClient& client);
  /** Joins what still runs. */
  ~AudioIo();
  AudioIo(const AudioIo&) = delete;
  AudioIo& operator=(const AudioIo&) = delete;

  /** Starts the io thread (device owner for both halves) and, for playback, the playout thread. Not running. */
  void Start(Spec spec, std::string holder);
  /** The threads stop at their next step (no join). */
  void SignalStop();
  /** The io / playout thread is joined; a join still waiting after 2 s logs where it is (`context`: the caller). */
  void JoinIo(const char* context);
  void JoinPlayout(const char* context);
  bool ThreadsJoinable() const;
  /** The io thread runs (or was told to stop and has not been joined). */
  bool Running() const { return capture_running_.load(std::memory_order_acquire); }

  /**
   * The session's devices go: the threads told to stop, a reopen or route change asked for dropped, the leases
   * released (their closes run on the arbiter's device thread; this never blocks on the OS). Not the OS session.
   */
  void Release();
  /** After Release, at the end of a call: on Android the closes are waited for (at most 1 s) before the route goes
   *  back, so the OS does not disconnect a recording stream still open. */
  void DrainBeforeRouteReset();

  /** After the threads are joined (JoinIo): lets go of the call's hold on the OS session, which ends when nobody else
   *  holds it (the next call's audio, a ringback: the audio owner's claims). Waits for the owner's step. */
  void ReleaseSession();

  /** Reopen the devices at the io thread's next step (an interruption's end: `retry_voice` tries the pair again). */
  void RequestReopen(bool retry_voice = false);
  /** Runs `apply` (an OS route change) on the io thread around the devices: taken (moved from) when true. False when
   *  nothing runs: `apply` is left to the caller, which applies it itself. Only the latest one waits. */
  bool RequestRouteChange(std::function<void()>& apply);
  /** A route change still waiting, and the holder it was asked for, taken out: it will not run here. Empty when none
   *  waits. Any thread (a session being retired hands it to the next one of the same call). */
  struct PendingRoute {
    std::string holder;
    std::function<void()> apply;
  };
  PendingRoute TakePendingRoute();
  IMediaView::AudioRouteChange RouteChangeState() const;
  bool Reopening() const { return reopening_.load(std::memory_order_acquire); }
  bool CaptureAvailable() const;
  Health ReadHealth() const;

  /** Where the threads are; the client marks its own steps on them (encode, send, lock). */
  MediaThreadStageTracker& IoStage() { return io_stage_; }
  const MediaThreadStageTracker& IoStage() const { return io_stage_; }
  MediaThreadStageTracker& PlayoutStage() { return playout_stage_; }

private:
  struct ReopeningScope;

  void RunIo();
  void RunPlayout();
  MediaDeviceArbiter& Devices() { return *options_.devices; }
  bool SkipOpen() const;
  bool CaptureClosesBeforeRouteChange() const;
  void ActivateSession();
  void CloseDevicesLocked();
  void PublishLeasesLocked();
  void LetDevicesGo();
  void DropPendingRoute();
  std::unique_ptr<AudioDeviceLease> AcquireLease(MediaDeviceKind kind, const std::string& holder);
  Roe<void> EnsureLeases(bool reopen, bool retry_voice = false);
  void CloseMicBeforeRoute(AudioDeviceLease* mic);
  bool RunPendingRouteChange();
  AudioResetResult ResetAndReacquire();
  void WaitForMicHandover();
  bool WaitedDevicesGrantable();
  /** Tells the audio owner which devices the call has (the fallback's mismatch is its to see). */
  void ReportDevicesToOwner();
  /** The voice pair, or separate devices under its holds when there is no unit; true when it took both leases. */
  bool TryAcquireVoiceDuplex(std::unique_ptr<AudioDeviceLease>& mic, std::unique_ptr<AudioDeviceLease>& speaker);
  int PlayoutSlotsLocked(AudioDeviceLease& out);

  const Options options_;
  AudioIoClient& client_;
  Spec spec_;
  std::string holder_;
  /** The call's claim on the OS session (AudioOwner): the io thread posts it (ActivateSession); ReleaseSession after
   *  JoinIo. */
  AudioOwner::Claim voip_claim_;

  /** Guards the leases and the playout's use of them; a device call may run under it. The health read never takes it. */
  mutable std::mutex mu_;
  /** Held while the session runs; opened / reopened by the io thread (their only writer while it runs). */
  std::unique_ptr<AudioDeviceLease> mic_lease_;
  std::unique_ptr<AudioDeviceLease> speaker_lease_;
  /** Written under mu_; read without it. */
  std::atomic<bool> capture_available_{false};
  /** What the health read needs of the leases (I5: it never waits on a device call). Published under mu_ whenever the
   *  leases change (PublishLeasesLocked); read under health_mu_ alone, which nothing holds across a device call. */
  struct LeaseView {
    AudioLeaseHandle mic;
    AudioLeaseHandle speaker;
    bool voice = false;
  };
  mutable std::mutex health_mu_;
  LeaseView lease_view_;
  /** Voice-processing playout underruns: of pairs already released this session, and of the pair held now (the
   *  playout thread's latest reading). */
  std::atomic<uint64_t> vpio_underruns_closed_{0};
  std::atomic<uint64_t> vpio_underruns_live_{0};
  /** This session had a voice-processing pair (io thread only): only then is it worth trying again. */
  bool voice_duplex_opened_ = false;
  /** Set for the rest of this session once voice-processing capture has starved 3 times in a row (I3): the next opens
   *  skip the voice duplex. */
  std::atomic<bool> vpio_disabled_for_session_{false};

  std::atomic<bool> capture_running_{false};
  std::atomic<bool> playout_running_{false};
  std::thread io_thread_;
  std::thread playout_thread_;
  MediaThreadStageTracker io_stage_;
  MediaThreadStageTracker playout_stage_;

  /** The io thread closes + reopens the devices (speaker route, SoftMigrate, an interruption's end). */
  std::atomic<bool> reopen_requested_{false};
  /** With reopen_requested_ at an interruption's end: that reopen tries the voice-processing pair again even when
   *  separate leases are held (a reopen during the interruption fell back to them, and nothing else went back). */
  std::atomic<bool> reopen_retry_voice_{false};
  /** The latest route change asked for, not yet run; under route_mu_. Only the io thread runs it; Release and the next
   *  Start drop it. */
  std::mutex route_mu_;
  std::function<void()> pending_route_;
  std::atomic<int> route_state_{static_cast<int>(IMediaView::AudioRouteChange::None)};
  /** The audio owner's device worker asks for the voice pair again (the fallback's mismatch): set from its thread,
   *  taken by the io thread as a reopen that retries the pair. Shared: an ask may outlive this session. */
  /** The audio owner asks for a reopen (the session taken's repair, AudioOwner::NoteDevicesRunning). */
  std::shared_ptr<std::atomic<bool>> owner_reopen_asked_ = std::make_shared<std::atomic<bool>>(false);
  /** io thread only: the last open's start was refused on an inactive session (IsSessionInactiveError). */
  bool start_refused_inactive_ = false;
  std::shared_ptr<std::atomic<bool>> pair_asked_ = std::make_shared<std::atomic<bool>>(false);
  // Set on the owner's thread when the reconciliation finds the route to mend; this call's own (new at Start).
  std::shared_ptr<std::atomic<bool>> route_repair_due_ = std::make_shared<std::atomic<bool>>(false);
  /** The mic's level below the silence floor this long (io thread writes; the health read reads). */
  std::atomic<int64_t> mic_silent_ms_{0};
  /** Capture is gone even after a reopen and an audio rebuild. */
  std::atomic<bool> capture_lost_{false};
  /** The io thread is reopening / rebuilding the devices. */
  std::atomic<bool> reopening_{false};
  /** A device the spec wants was refused (another holder has it, or the devices do not answer): the io thread takes
   *  the leases again when the arbiter can grant them (L016). */
  std::atomic<bool> waiting_{false};
};

} // namespace pp::media
