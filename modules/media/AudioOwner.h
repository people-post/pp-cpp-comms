#pragma once
// The audio owner (projects/audio-resilience AR015, DESIGN § The audio owner): one per process, on its own serial
// thread. Who wants audio posts a claim and gets a handle at once; the owner serves the claims on its thread and
// publishes what it has after each step and each OS notice, for any thread to read without the OS.
//
// The owner walks the target (AudioOwnerTarget) from what it observes, one ordered step at a time, on every platform
// (AudioSessionPlatform's steps: iOS since ao4, Android and the desktop since ao5): the streams the target drops, the
// category, the activation, the devices (the device worker), the output; the deactivation of an empty target. The
// system call is a fact (NoteSystemCall, a product's hint), a refusal for priority is repaired (our own ring's
// activation let go) while the platform tries the session again, and the fallback to separate devices is a mismatch.
//
// The waiting functions (the *AndWait ones, and the AudioSession functions built on them: VoipHold, ReapplyVoip, the
// ring's and the clips', SetSpeakerphoneOn, ForgetSpeakerChoice) wait for the owner's thread, which waits for CallKit's
// didActivate at a call's start (bounded: IosAudioSession::Options::system_activation_wait). Never call them on the
// queue that delivers CallKit's delegate callbacks: the step waits for a callback that queue cannot deliver while it
// waits, so both stall for the bound. There, use the posting forms (Post, Claim::Release, SetOutputChoice,
// NoteSystemCall, PrepareSystemCallSession), which never wait.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include "media/AudioOwnerTarget.h"
#include "media/AudioSession.h"
#include "media/types/Names.h"

namespace pp::media {

class AudioOwner {
public:
  using ClaimKind = audio_owner::ClaimKind;
  using ClipUse = audio_owner::ClipUse;
  using SystemCallKind = audio_owner::SystemCallKind;
  using DeviceSet = audio_owner::DeviceSet;
  using WaitReason = audio_owner::WaitReason;
  using Output = AudioSession::AudioOutput;

  /** A system call reported to end at once that never ends holds the owner at most this long from its report. */
  static constexpr std::chrono::milliseconds kEndsAtOnceBound{3000};
  /** The fallback's mismatch: the voice pair is asked for again at this backoff, doubling up to the cap. */
  static constexpr std::chrono::milliseconds kPairRetryFirst{2000};
  static constexpr std::chrono::milliseconds kPairRetryCap{60000};
  /** An end tone waits this long for the call's devices to close, then is dropped and logged. */
  static constexpr std::chrono::milliseconds kEndToneWait{1500};
  /** The session taken's repairs are this far apart at least: a start refused again at once does not spin. */
  static constexpr std::chrono::milliseconds kTakenRepairGap{1000};
  /** Idle() counts a timed step due within this as work (an emulated phone settles past the far ones). */
  static constexpr std::chrono::milliseconds kIdleHorizon{500};

  /** A claim as the owner holds it. */
  struct ClaimRecord {
    uint64_t id = 0;
    ClaimKind kind = ClaimKind::Call;
    /** A word for logs ("call:…", "ringback", "ring", "clip"). */
    std::string holder;
    /** Clip claims: played or recorded. */
    std::optional<ClipUse> clip;
  };

  /** What the owner published: read on any thread, never waiting on the OS or on the owner's step. */
  struct Published {
    /** Bumped at each publish. */
    uint64_t version = 0;
    /** The claims served, in the order they came. */
    std::vector<ClaimRecord> claims;
    /** The OS holds the session (AudioSession::IsInterrupted) at the last publish. */
    bool interrupted = false;
    /** Where the live session is heard (AudioSession::CurrentOutput's meaning). */
    AudioSession::AudioOutput output = AudioSession::AudioOutput::Unknown;
    /** The live session's speaker choice. */
    bool speaker_on = false;
    /** The device has an earpiece to toggle away from. */
    bool supports_speaker_toggle = false;
    /** The route as the session's log line words it (AudioSession::RouteStateForLog's). */
    std::string route_for_log;
    /** The outputs the device has now (read from the OS after every step and notice; empty: the platform lists none). */
    std::vector<Output> outputs;
    /** Why the first claim present is not served (a system call up, the OS holding the audio); None when it is. */
    WaitReason wait = WaitReason::None;
    /** A system call the product told of, not ended yet (a hint, DESIGN § Facts). */
    std::optional<SystemCallKind> system_call;
    /** The call's mic has stayed below the silence floor this long, unmuted (DESIGN § Mic health is a level); 0: not. */
    int64_t mic_silent_ms = 0;
    /**
     * The session was taken from us: the Call claim is served and its devices do not run (a voice unit that stopped
     * calling back, a start refused on an inactive session: someone else in the process deactivated it, DESIGN § The
     * session taken), since then (util::MonotonicNowMs); 0: not. The owner repairs it (activates, the devices reopen)
     * and clears it once they run.
     */
    int64_t session_taken_since_ms = 0;

    /** The holders of the live session (Call and Ringback claims), in order (AudioSession::VoipHolders). */
    std::vector<std::string> VoipHolders() const;
  };

  /**
   * A claim on the session. Posted when made and returned at once; dropping it (or Release) takes the claim back, also
   * posted. Moves.
   */
  class Claim {
  public:
    Claim() = default;
    Claim(Claim&& other) noexcept;
    Claim& operator=(Claim&& other) noexcept;
    Claim(const Claim&) = delete;
    Claim& operator=(const Claim&) = delete;
    ~Claim();

    /** Takes the claim back (posted; once). */
    void Release();
    /**
     * Until the owner has run everything posted for this claim (its serving, its release). ao3's waits: the
     * AudioSession functions that took the session synchronously keep doing so. Never from the owner's thread's steps.
     */
    void WaitApplied() const;
    /** The claim's id (0: none). */
    uint64_t Id() const { return id_; }
    explicit operator bool() const { return id_ != 0; }

  private:
    friend class AudioOwner;
    Claim(uint64_t id, uint64_t posted) : id_(id), posted_(posted) {}
    uint64_t id_ = 0;
    /** The owner's sequence number of the last step posted for it. */
    uint64_t posted_ = 0;
  };

  /** The process's owner; its thread starts at the first use. */
  static AudioOwner& Instance();

  /**
   * Posts a claim of `kind` for `holder` (a Clip's use in `clip`) and returns its handle at once. The owner serves it
   * on its thread: Call and Ringback hold the live session (each applies it again; the last let go releases it), Ring
   * and Clip take it for the ring or the clip.
   */
  Claim Post(ClaimKind kind, std::string holder, std::optional<ClipUse> clip = std::nullopt);
  /** Serves the claim again (its session applied anew: a reopen, an SDL device that rewrote it); posted. */
  void Reapply(Claim& claim);

  /** The last published state. Any thread; never waits on the OS or on a step. */
  std::shared_ptr<const Published> Read() const;
  /** The holders of the live session now (Read()'s). */
  std::vector<std::string> VoipHolders() const;

  /**
   * Something the published state reads may have changed: an OS notice (a route change, an interruption, CallKit's
   * activation), or a session call made outside the owner. The owner publishes again on its thread. Any thread; never
   * waits.
   */
  void NoteChanged();
  /** The speaker choice changed (AudioSession::SetSpeakerphoneOn): published now, as it is not the OS's. */
  void NoteSpeakerChoice();

  /**
   * The Call claim's output choice (and its ringback's): the speaker or the earpiece, as the person chose; none goes back
   * to the default (the earpiece). Published at once; the owner applies it on its thread when the device has the output
   * (DESIGN § Outputs from the OS). Any thread; never waits.
   */
  void SetOutputChoice(std::optional<Output> choice);
  /**
   * SetOutputChoice, returning once the owner applied it. Android changes the route only while the call's mic is closed:
   * call this inside MediaEngine::RequestAudioRouteChange's `apply`, which runs with the mic closed. A waiting function:
   * not on CallKit's delegate queue (above).
   */
  void SetOutputChoiceAndWait(std::optional<Output> choice);

  /**
   * A product's notice of a system call that is not the call's own (DESIGN § Facts): `kind` up now; Ended when it ended.
   * A hint: the OS's answers are the truth, and without it the owner gets the same result from the refusals, later.
   * Any thread; never waits.
   */
  void NoteSystemCall(SystemCallKind kind);
  void NoteSystemCallEnded();
  /**
   * A system call of the app's own is about to activate the session (CallKit's answer or start action, before it is
   * fulfilled): the owner sets the Call target's session settings now (the category step only, never an activation), so
   * the system activates a session already shaped for the call (DESIGN § The session taken: nothing else reshapes the
   * session while comms audio is wanted). Nothing when the session is active (a call live: what is served stays as it
   * is, and a call's claim reshapes it in order) or already has these settings. Any thread; never waits.
   */
  void PrepareSystemCallSession();

  /**
   * The Call claimant's devices as they opened (`devices`: the voice pair or separate ones), whether the device has a
   * voice-processing unit, whether the call gave it up (I3: starved), and how the owner's device worker asks for the
   * pair again (`retry_pair`) and for a reopen (`reopen`: the session taken's repair); each only asks, the claimant
   * reopens on its own thread. Any thread; never waits.
   */
  void ReportDevices(const Claim& claim, DeviceSet devices, bool has_voice_unit, bool voice_disabled,
                     std::function<void()> retry_pair, std::function<void()> reopen = {});
  /**
   * Whether the Call claimant's devices run (the fact of DESIGN § The session taken): false when its voice unit stopped
   * calling back, or a start was refused on an inactive session, while nothing says the OS holds the audio; true again
   * once they run. While the claim is served and they do not run, the session was taken from us: published
   * (Published::session_taken_since_ms, I2) and repaired by the ordered steps from the activation (the devices reopen
   * after it). A false told again after a repair's reopen repairs again. Any thread; never waits.
   */
  void NoteDevicesRunning(const Claim& claim, bool running);
  /** The call's mic has been silent this long (0: not); published at once. Any thread. */
  void NoteMicSilence(int64_t silent_ms);
  /** A disturbance of the call's route or session (a route change, a category step, an interruption's end), now. */
  void NoteDisturbance();
  /** When the last disturbance was (util::MonotonicNowMs), 0: none. */
  int64_t LastDisturbanceMs() const { return last_disturbance_ms_.load(std::memory_order_acquire); }

  /**
   * The live session's holds without a handle of the owner's API (AudioSession::VoipHold, ReapplyVoip, the ring and
   * clip functions): each posts the step and waits for it, as those functions did with the OS. Any thread but the
   * owner's (there they run at once) and CallKit's delegate queue (above: post a claim there instead).
   */
  uint64_t TakeAndWait(ClaimKind kind, std::string holder, std::optional<ClipUse> clip = std::nullopt);
  void ReleaseAndWait(uint64_t id);
  /** Each live-session claim applies again (ReapplyVoip); waits. */
  void ReapplyVoipAndWait();
  /** AudioSession::ActivateForRing / ReleaseRing and the clips', as claims; waits like those functions did. */
  void RingAndWait(bool on);
  void ClipAndWait(std::optional<ClipUse> use);

  /** The session's platform changed (tests: SetAudioSessionPlatformForTest): everything queued runs, then a publish. */
  void PlatformChanged();
  /** Nothing queued or running on the owner's thread (tests: an emulated phone settles). */
  bool Idle() const;
  /** True on the owner's thread. */
  bool OnOwnerThread() const;

  /**
   * A platform's work on the owner's thread (AR015: every OS session call there): what follows its OS notices (an
   * interruption's end, a media reset, a route change to look at), its timers (iOS's retry chain, a busy release's
   * retries) and its reconciliation's repair. Serial with the owner's steps, in the order posted. Nothing posted runs
   * once Close returns (the platform is going), so a step may use the platform it came from.
   */
  class Lane {
  public:
    Lane();
    ~Lane();
    Lane(const Lane&) = delete;
    Lane& operator=(const Lane&) = delete;

    void Post(std::function<void()> fn) const;
    void PostAfter(std::chrono::milliseconds delay, std::function<void()> fn) const;
    /** Runs `fn` on the owner's thread and returns once it ran (at once on that thread). Not on CallKit's delegate
     *  queue (above). */
    void RunAndWait(std::function<void()> fn) const;
    /** Nothing posted runs once this returns; a step running now finishes first. Idempotent. */
    void Close();

  private:
    std::function<void()> Guarded(std::function<void()> fn) const;
    std::shared_ptr<std::atomic<bool>> open_;
  };

  /**
   * The exit's guard (AR015, ao6): a platform calls this before each OS call that changes the session (a category, an
   * activation, a route, the call's mode or focus). Off the owner's thread it is counted and logged, and Debug builds
   * assert. Tests read the count (OffThreadSessionChanges): every emulated case keeps it at zero.
   */
  static void NoteSessionChange(const char* what);
  static uint64_t OffThreadSessionChanges();
  /** Tests: the count starts over (the guard's own test). */
  static void ResetOffThreadSessionChangesForTest();

  AudioOwner(const AudioOwner&) = delete;
  AudioOwner& operator=(const AudioOwner&) = delete;

private:
  AudioOwner();
  ~AudioOwner() = default;

  struct Queue;
  using Clock = std::chrono::steady_clock;

  /** Posts `fn` to the owner's thread; returns its sequence number. */
  uint64_t Enqueue(std::function<void()> fn);
  /** Posts `fn` to the owner's thread once `delay` passed. */
  void EnqueueAfter(std::chrono::milliseconds delay, std::function<void()> fn);
  /** Until step `seq` has run. */
  void WaitFor(uint64_t seq) const;
  /** Runs `fn` on the owner's thread and waits (at once when already there). */
  void RunAndWait(std::function<void()> fn);

  /** On the owner's thread: a claim taken, served again or let go; each walks the target. */
  void AddLocked(ClaimRecord record);
  void ServeLocked(const ClaimRecord& claim);
  void ReleaseLocked(uint64_t id);
  /** On the owner's thread: the walk toward the target, step by step (DESIGN). */
  void Walk();
  audio_owner::Facts ReadFacts(Clock::time_point now);
  audio_owner::Claims ClaimsNow() const;
  audio_owner::Observed ObservedNow(const audio_owner::Target& target) const;
  /** Takes `step`; false stops this walk (a timer or a notice walks again). */
  bool TakeStep(const audio_owner::Step& step, const audio_owner::Target& target);
  void OnActivated();
  /** Our own mixable activation let go while a refusal for priority stands and no system call is up (AR015 point 4). */
  void LetGoForPriority(Clock::time_point now);
  void AskForVoicePair();
  /** The session taken's repair (from the activation), at most once per kTakenRepairGap. */
  void RepairSessionTaken();
  void PairBackoffOver(uint64_t gen);
  void ResetPairBackoff();
  void ApplyOutputChoice(std::optional<Output> choice);
  void HoldForWait(const audio_owner::Target& target);
  void EndOwnerHold(bool cleared);
  bool SystemCallUp(Clock::time_point now) const;
  bool HasLiveClaim() const;
  /** On the owner's thread: read what is published from the platform and publish it. */
  void Publish();
  /** Stores `next` with the speaker choice read now (under snapshot_mu_). */
  void StorePublished(Published next);

  std::unique_ptr<Queue> queue_;
  /** The device worker (DESIGN § Threads): the owner's asks of the claimants' devices run here, one at a time, so the
   *  owner's thread never waits on a device. */
  std::unique_ptr<Queue> worker_;
  /** The owner's thread's state: touched only there. */
  std::vector<ClaimRecord> claims_;
  /** Claim ids: assigned on the posting thread. */
  std::atomic<uint64_t> next_claim_id_{0};
  /** The published state; its lock is held only to swap or copy the pointer. */
  mutable std::mutex snapshot_mu_;
  std::shared_ptr<const Published> snapshot_;
  /** A publish is queued and not run yet (NoteChanged posts at most one). */
  std::atomic<bool> publish_queued_{false};
  /** The ring's and the clip's claims of the AudioSession functions (owner's thread only). */
  uint64_t ring_claim_ = 0;
  uint64_t clip_claim_ = 0;

  // The walk's state (owner's thread only).
  /** The session's settings as the owner's steps left them; none: not known (a re-apply asked for, or the start). */
  std::optional<audio_owner::SessionShape> applied_;
  Output applied_output_ = Output::Unknown;
  /** The claims whose stream the owner let play, and the one served now. */
  std::vector<ClaimKind> streams_open_;
  std::optional<ClaimKind> served_;
  /** The owner put the call on hold (a system call's wait, I2): an interruption of its own making. */
  bool owner_hold_ = false;
  /** The Call claimant's devices as reported. */
  struct CallDevices {
    uint64_t claim = 0;
    DeviceSet devices = DeviceSet::None;
    bool has_voice_unit = false;
    bool voice_disabled = false;
    std::function<void()> retry_pair;
    /** The pair was asked for and nothing was reported since. */
    bool asked = false;
    /** The session taken (NoteDevicesRunning): the claimant's reopen, the devices do not run since then (0: they run),
     *  and how far its repair went (the activation taken, the reopen asked). */
    std::function<void()> reopen;
    int64_t stopped_since_ms = 0;
    bool reactivated = false;
    bool reopen_asked = false;
  } call_devices_;
  Clock::time_point next_pair_ask_{};
  Clock::time_point next_taken_repair_{};
  bool taken_repair_queued_ = false;
  std::chrono::milliseconds pair_backoff_{kPairRetryFirst};
  uint64_t pair_ask_gen_ = 0;
  /** The system call the product told of (owner's thread). */
  std::optional<SystemCallKind> told_;
  Clock::time_point told_at_{};
  /** The call's activation was refused for priority then, and the session is not back yet (the platform retries). */
  std::optional<Clock::time_point> priority_since_;
  /** The output choice (any thread writes it; the walk reads it). 0 none, 1 earpiece, 2 speaker. */
  std::atomic<int> output_choice_{0};
  std::atomic<int64_t> mic_silent_ms_{0};
  std::atomic<int64_t> last_disturbance_ms_{0};
};

} // namespace pp::media
