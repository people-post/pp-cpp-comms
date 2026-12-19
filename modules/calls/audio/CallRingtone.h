#pragma once

#include "media/AudioSession.h"
#include "media/MediaDeviceArbiter.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls {

/**
 * Loops a tone on a speaker lease while Start()'d. The speaker is shared (media-client-layers
 * L011): ringing over an active call (second invite) mixes with call audio; the arbiter's device
 * thread keeps this open / close from racing call-media's.
 *
 * Tone::IncomingRing loops assets/sounds/call_ring.wav, out loud through a Ring claim on the audio owner
 * (media's AudioOwner; a call's session plays it instead while a call has one). Tone::OutgoingRingback synthesizes the
 * caller ringback (450 Hz 1.0 s on / 4.0 s off) and, on phones, holds the live session for it like an
 * in-call session (a Ringback claim: the earpiece, or the speaker choice). For both tones the worker thread
 * itself owns activate/release of the audio session (see RunLoop and SetReleaseSessionOnStop) so
 * a caller-side Stop() can never race a late activate that lands after the UI already decided to
 * release the session. Each Start() hands its worker a fresh, per-generation stop flag, release
 * flag and a "previous worker done" signal, so a fast cancel-then-redial (Start() launching a new
 * worker before the old one has finished tearing down) can never cross-wire generations — see
 * RunLoop for the ordering rules.
 *
 * Tone::IncomingRing follows the phone's ringer: the app passes in how it wants a ring now (SetOutputPorts; this
 * capability asks no platform), at Start() and at each Refresh(), and the ring sounds, vibrates (through the app's
 * port), both or neither; a change while ringing switches at the next Refresh(). The outgoing ringback is never
 * affected.
 */
class CallRingtone {
public:
  static constexpr std::chrono::milliseconds kDefaultShutdownJoinBudget{500};

  enum class Tone { IncomingRing, OutgoingRingback };

  /** How the phone wants an incoming ring now (the app reads its ringer mode). */
  struct Output {
    bool sound = true;
    bool vibrate = false;
  };
  struct OutputPorts {
    /** Asked at Start() and each Refresh() (UI thread). Unset: sound, no vibration. */
    std::function<Output()> read;
    /** The phone's ring vibration on / off (UI thread). */
    std::function<void(bool on)> vibrate;
  };

  /** The incoming ring's WAV file (the app resolves its asset); none: the incoming ring is silent. */
  static void SetRingSoundPath(std::string path);

  /** Speaker from `devices` (must outlive the ringtone). */
  explicit CallRingtone(Tone tone = Tone::IncomingRing, MediaDeviceArbiter& devices = MediaDeviceArbiter::Default());
  ~CallRingtone();

  CallRingtone(const CallRingtone&) = delete;
  CallRingtone& operator=(const CallRingtone&) = delete;

  /** Tone::IncomingRing only: how the ring follows the phone. Before the first Start(). */
  void SetOutputPorts(OutputPorts ports);

  /** Tone::IncomingRing: rings as OutputPorts::read says now (perhaps silently: the ring page alone). */
  void Start();
  /** Tone::IncomingRing, while ringing: asks OutputPorts::read again and switches sound / vibration to it. */
  void Refresh();
  /** Async (safe from UI/Accept). Does not join — use StopAndJoin before SDL_Quit. Ends the vibration too. */
  void Stop();
  /**
   * Signal stop and join playback + any async joiner (unlimited).
   * Prefer the budgeted overload on product quit.
   */
  void StopAndJoin();
  /**
   * After RequestStop(wait=false), wait up to `budget` for playback+joiner.
   * On timeout detaches with a loud log. Returns false if detach occurred.
   */
  bool StopAndJoin(std::chrono::milliseconds budget);
  /** Tone::IncomingRing: ringing (Start()ed, not stopped), even when the phone wants it silent. Ringback: playing. */
  bool IsPlaying() const { return tone_ == Tone::IncomingRing ? ringing_.load() : playing_.load(); }
  /** The tone itself is playing (Tone::IncomingRing: false while the phone wants it silent). */
  bool IsSounding() const { return playing_.load(); }
  /** Tone::IncomingRing: the phone's ring vibration is on. */
  bool IsVibrating() const { return vibrating_; }
  /**
   * Tone::OutgoingRingback only, before Stop() of the CURRENT (most recently Start()'d) worker: false when call media
   * is taking the session over — the ringback then lets go of its hold once the call's hold is there (at most
   * kHandOverWait), so the session never ends in between; true (the default) to let go at once. The ringback's hold is
   * its own claim either way (AudioOwner): it never ends a call's session. Writes to a flag private to that
   * worker's generation, so a still-tearing-down older worker can never pick up a decision meant for the current one.
   */
  void SetReleaseSessionOnStop(bool release);
  /** How long a ringback handed to call media waits for the call's hold before letting go of its own. */
  static constexpr std::chrono::milliseconds kHandOverWait{2000};
  /** True while a ringback holds the live session (AudioSession::VoipHolders). */
  static bool RingbackSessionHeld();

private:
  /** The tone's worker (the old Start()). */
  void StartTone();
  /** Tone::IncomingRing: sound and vibration as `out` says. */
  void Apply(Output out);
  /** Tone::IncomingRing: not ringing any more, and the vibration off. */
  void EndRing();
  void RequestStop(bool wait);
  /**
   * `previous_done`: the prior generation's completion signal (null on the first Start()).
   * `stop`: this generation's own stop signal (see RequestStop). `release_on_stop`: this
   * generation's own release flag (see SetReleaseSessionOnStop). `done`: this generation's own
   * completion signal, set as the last step before returning, for whichever later generation
   * waits on it next.
   */
  void RunLoop(std::shared_ptr<std::atomic<bool>> previous_done, std::shared_ptr<std::atomic<bool>> stop,
               std::shared_ptr<std::atomic<bool>> release_on_stop, std::shared_ptr<std::atomic<bool>> done);

  MediaDeviceArbiter& devices_;
  std::mutex mutex_;
  std::atomic<bool> playing_{false};
  std::thread thread_;
  /** Joins prior playback workers after async Stop/Start so Accept never blocks on a device close. */
  std::thread joiner_;
  Tone tone_ = Tone::IncomingRing;
  /** Tone::IncomingRing (UI thread): Start()ed and not stopped; whether the vibration is on; the app's ports. */
  std::atomic<bool> ringing_{false};
  bool vibrating_ = false;
  OutputPorts output_;
  /** The last output applied, for one log line per change. */
  bool last_sound_ = false;
  /**
   * Guarded by mutex_: the stop signal, release flag and completion signal for the CURRENT (most
   * recently Start()'d) generation. RequestStop sets current_stop_ (a worker only ever reads its
   * own); SetReleaseSessionOnStop writes through current_release_ (OutgoingRingback only); the
   * next Start() reads current_done_ as that generation's `previous_done` before replacing all
   * three with fresh ones for the new generation.
   */
  std::shared_ptr<std::atomic<bool>> current_stop_;
  std::shared_ptr<std::atomic<bool>> current_release_;
  std::shared_ptr<std::atomic<bool>> current_done_;
  std::vector<unsigned char> wav_pcm_;
  int wav_freq_ = 24000;
  int wav_channels_ = 1;
};

} // namespace pp::calls
