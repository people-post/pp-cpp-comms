#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>
#include "media/MicPermission.h"
#include "media/types/Names.h"

namespace pp::media {

/**
 * The platform's one audio session (the phone's): live two-way (VoIP) audio — a call's, a ringback tone's — holds it
 * (VoipHold); voice clips and the incoming ring share it under their own rules.
 * Speakerphone toggle is meaningful on phone-like devices (Android / iOS); desktop stubs return
 * SupportsSpeakerToggle() == false. Default route is earpiece; speakerphone is opt-in per live session,
 * chosen any time it is on screen.
 */
namespace AudioSession {

/**
 * Deprecated (audio-resilience ao3): post a claim on the audio owner instead (AudioOwner::Post, ClaimKind::Call or
 * Ringback; AudioOwner.h). A VoipHold is one such claim, taken and let go with a wait for the owner's step.
 *
 * A hold on the live (VoIP) session. Each user of it holds it while it plays: a call's audio (AudioIo), a ringback
 * tone. The first hold activates the session with the speaker choice (IsSpeakerphoneOn); the last one let go releases
 * it and puts the OS route back on the earpiece. A user letting go never ends another's session: a ringback stopping
 * late, or an engine retiring after the next call's audio began, releases only its own hold. The speaker choice
 * survives a release; whoever ends the live session clears it (ForgetSpeakerChoice). Moves; let go when destroyed.
 */
class VoipHold {
public:
  VoipHold() = default;
  /** Holds the session for `holder` (a word for logs: "call:…", "ringback"), activating it. Blocks briefly (the OS;
   *  under CallKit, its activation at a call's start, bounded). Never under a media lock, and never on CallKit's
   *  delegate queue, which delivers that activation (AudioOwner.h: post a claim there). */
  static VoipHold Take(std::string holder);
  VoipHold(VoipHold&& other) noexcept;
  VoipHold& operator=(VoipHold&& other) noexcept;
  VoipHold(const VoipHold&) = delete;
  VoipHold& operator=(const VoipHold&) = delete;
  ~VoipHold();
  /** Lets go of this hold (once; later calls do nothing); waits for the owner's step, as Take does. */
  void Release();
  explicit operator bool() const { return id_ != 0; }

private:
  explicit VoipHold(uint64_t id) : id_(id) {}
  uint64_t id_ = 0;
};
/** Who holds the live session now, in the order they took it (logs, tests): what the audio owner published. Any
 *  thread; never waits. */
std::vector<std::string> VoipHolders();
/**
 * Deprecated (ao3): AudioOwner::Reapply on the claim.
 *
 * While the live session is held: applies the call's session settings again (the voice-processing unit about to be
 * built; devices just opened by a library that rewrote them). Nothing while nobody holds it. Waits for the owner's
 * step: any thread but CallKit's delegate queue (AudioOwner.h).
 */
void ReapplyVoip();
/**
 * A call answered on the phone's call screen (CallKit): the system activates the session itself and tells
 * us (NotifySystemActivation). While managed, the first VoipHold configures the session but waits for that
 * activation (bounded) instead of activating, and the last one's release leaves it to the system. No-ops
 * where there is no such call screen.
 */
void SetSystemManaged(bool managed);
void NotifySystemActivation(bool active);

/**
 * The OS took the live session away and gave it back (a call screen, Siri, an alarm; or the media services were
 * reset): every handler added here runs once the session is the call's again, so each audio user can
 * reopen its devices. There are several (each MediaEngine: a call's, a broadcast's two; one not capturing ignores
 * it), so each adds its own. A single handler that each new engine replaced ended up on a broadcast engine, and the
 * call's audio never came back. Fires only while a live session is active, and only where the OS interrupts the
 * session (iOS's interruptions, Android's loss of audio focus); elsewhere the handlers are kept and never run.
 * Android: on the focus back, or — after a loss for good, which Android never gives back — when asking for it again
 * is granted (the app back in front, the reconcile tick once no other app plays; AudioFocusInterruption); the call's audio mode,
 * communication device and speaker are put back first.
 *
 * Handlers run under the registry's lock: keep them short, and do not add or remove from inside one. Remove waits
 * for a running handler, so its owner may go once Remove returns.
 */
using InterruptionHandlerId = uint64_t;
InterruptionHandlerId AddInterruptionEndedHandler(std::function<void()> fn);
void RemoveInterruptionEndedHandler(InterruptionHandlerId id);
/** The platform's session took the session back after an interruption: runs every handler, in the order added. */
void NotifyInterruptionEnded();

/**
 * The OS took the live session away (a phone call, Siri, an alarm, another app's call): the microphone gives silence
 * or nothing until NotifyInterruptionEnded. Meanwhile a starved capture is not a broken device (MediaEngine does
 * not count it toward giving up on voice processing), and a call tells its peer it is on hold.
 */
void NotifyInterruptionBegan();
/** Between NotifyInterruptionBegan and NotifyInterruptionEnded (or the session's end). Any thread. */
bool IsInterrupted();
/** The live session ended (the platform's Deactivate): an interruption it was under is over with it. */
void ClearInterruption();

/**
 * The incoming ring is about to open its speaker before it takes the session (ActivateForRing): a release retry still
 * pending from a call that ended (the OS said busy) is dropped so it cannot stop the ring's I/O. No-op where releases
 * do not retry. A VoipHold needs none: its activation drops them.
 */
void CancelPendingDeactivate();

/**
 * The OS changed a live call's audio route in a way a call's quality should not judge at once (iOS: a device came or
 * went, or an override; not a category change, not our own configuration), now. Any thread.
 */
void NoteRouteChanged();
/** The call is over: forget the last route change, so the next call does not see it. Any thread. */
void ClearRouteChange();
/** When NoteRouteChanged last ran (util::MonotonicNowMs; 0: never). A call's quality reads it. Any thread. */
int64_t LastRouteChangeMs();

/**
 * The call's voice-processing unit started (iOS, VoiceProcessingIo_Apple): developer log only (diagnostics) of what the
 * unit reports (-1: could not be read) and the session's category / mode. Never blocks the caller (the log line is
 * written from a background queue), never changes the session. No-op elsewhere.
 */
void NotifyVoiceProcessingStarted(double sample_rate, int channels, int bypass, int agc);

/**
 * True where the OS microphone permission state is real and a wanted microphone with no open device is a fault of this
 * call (iOS, Android): the call page then says so. False on desktop, where a machine without a usable microphone, or
 * with it blocked in the OS privacy settings, looks the same from here and hang-up-and-restart would be wrong advice;
 * there the page keeps what it said before. Pure platform fact; the call's health still records it.
 */
bool MicNotOpenHintApplies();

/**
 * The device has a mic of its own (iOS, Android): a wanted mic that opens to no device, or that gives exact zeros, is
 * broken — the capture thread reopens it — not absent or quiet. False on desktop, where no mic at all, or a virtual one
 * that gives zeros, is normal. Pure platform fact.
 */
bool HasOwnMic();

/**
 * The OS's audio session can be deactivated under a running voice unit with no notice to us (iOS: setActive:NO by
 * someone else in the process): the call's voice unit is watched by its callbacks' cadence, and a unit that stopped
 * is the fact "the session was taken from us" (AudioOwner::NoteDevicesRunning). False on desktop (no session) and
 * Android (no voice unit). Pure platform fact.
 */
bool VoiceUnitStopsWithSession();

/**
 * The OS permission to record, as the session's platform has it (MicPermission.h): the phone's on iOS and Android,
 * and the emulated phone's in tests. Never opens the microphone.
 */
MicPermission RecordPermission();

/**
 * One step of the live session's reconciliation (AR006, DESIGN § Device reconciliation): read back what the OS has
 * (never our own flags), compare it with what the call wants, and mend what differs, with backoff. The capture
 * thread asks for it once a second while a call's mic is wanted. No-op where the platform reads nothing back.
 *
 * Posted to the audio owner's thread: it returns at once and never waits for the owner (a busy owner would gap the
 * capture). A step still queued takes the next ask. When the route differs from the call's choice (the OS has another
 * route), `route_repair_due` is called on the owner's thread: the caller runs RepairRoute as a route change, around the
 * devices (on Android a route change kills an open recording stream). It must not block.
 */
void Reconcile(int64_t now_ms, std::function<void()> route_repair_due);
/** Inside the caller's route-change window (the mic closed): sets the call's route, on the owner's thread (one short
 *  wait, as a speaker tap's). Nothing where no reconciliation asks for it. */
void RepairRoute();
/** The call's audio ended: a mismatch still open is counted as given up, and the next call starts clean. */
void EndReconcile(int64_t now_ms);

/** A mismatch the reconciliation could not mend (ReconcileMismatch::Reported), for the engine's health (I2). */
struct ReconcileReport {
  /** A fixed word: "session", "focus". */
  std::string device;
  /** What the OS has, in fixed words (no names). */
  std::string observed;
  /** When it began (util::MonotonicNowMs). */
  int64_t since_ms = 0;
};
/** The platform's reconciliation publishes its report after each step (none: nothing to tell). Any thread. */
void PublishReconcileReport(std::optional<ReconcileReport> report);
/** The report last published; a copy under a lock held for nothing else (the health read never waits). Any thread. */
std::optional<ReconcileReport> ReadReconcileReport();

/**
 * The microphone diagnostics gate: set once at startup by the app (true wherever the staging origin is compiled in,
 * today every iOS build). The platform's diagnostic lines below are written only while it is on. Any thread.
 */
void SetDiagnosticsEnabled(bool enabled);
bool DiagnosticsEnabled();
/**
 * A speaker lease released by a tone (holder "ringtone" / "ringback") has had its stream closed, on the device thread,
 * `since_stop_ms` after the lease was released. iOS, with DiagnosticsEnabled: one developer-log line (timestamps only).
 * Observation only: it changes nothing and never blocks. No-op elsewhere.
 */
void NoteToneStreamClosed(const char* holder, int64_t since_stop_ms);

/**
 * The host's call audio-focus listener (MediaHost; Android: AudioManager's AUDIOFOCUS_* `focus_change`, on the host's
 * main thread, as AudioFocusInterruption reads it). No-op where the host keeps no call focus.
 */
void NotifyHostCallAudioFocus(int focus_change);
/**
 * The host's app is in front again (Android: the activity's onResume, main thread): a call's focus lost for good is
 * asked for again. No-op elsewhere.
 */
void NotifyHostResumed();

/**
 * The screen's reads below (SupportsSpeakerToggle, RouteStateForLog, IsSpeakerphoneOn, CurrentOutput) return what the
 * audio owner last published (AR015, I5): any thread, never the OS, never waiting on a step. Deprecated (ao3): read
 * AudioOwner::Read() instead.
 */
/** True when the OS exposes earpiece vs loudspeaker routing. */
bool SupportsSpeakerToggle();
/**
 * The speaker route as this session sees it, for a log line (empty where there is none): what the call wants, and what
 * the OS was last set to or reports. MediaEngine logs it after each activation, so a call that came out on the wrong
 * route says what was wanted and what was routed.
 */
std::string RouteStateForLog();
/** The live session's speaker choice. */
bool IsSpeakerphoneOn();
/** Where a live session's sound goes, as the OS has it. */
enum class AudioOutput { Unknown, Earpiece, Speaker, Wired, Bluetooth, Other };
/**
 * Where the live session is heard now, read back from the OS (never what was asked for), for the call screen beside
 * the speaker choice (IsSpeakerphoneOn): a Speaker choice with an Earpiece output is a tap that did not take. Unknown
 * while nobody holds the live session, or where the platform cannot tell (desktop; Android with a host that cannot
 * read it, or before the call's first read). iOS: the current route; Android: the reconciliation's last read (once a
 * second, the host's read_audio_state). Any thread; cheap enough for a UI tick.
 */
AudioOutput CurrentOutput();
/**
 * Deprecated (audio-resilience ao4): the Call claim's output choice instead (AudioOwner::SetOutputChoice, AudioOwner.h);
 * this is AudioOwner::SetOutputChoiceAndWait.
 *
 * Sets the speaker choice: routed before it returns while the live session is held (a ringback or live media), else
 * when the first VoipHold takes it — so it may be set before live media starts (a call ringing out). Android routes
 * only while the call's mic is closed: call it inside MediaEngine::RequestAudioRouteChange's `apply`. Waits for the
 * owner's step: never on CallKit's delegate queue (AudioOwner.h).
 */
void SetSpeakerphoneOn(bool on);
/**
 * Deprecated (audio-resilience ao4): AudioOwner::SetOutputChoice(std::nullopt) instead; this is
 * AudioOwner::SetOutputChoiceAndWait(std::nullopt).
 *
 * The call ended: its speaker choice is forgotten (whoever ends the live session calls this): the earpiece. iOS routes
 * back now. Android does not route while the call's mic is still open (its engine closes it on its own thread): a
 * route change under an open recording stream loses the mic for the process — the release of the last VoipHold,
 * which runs after the call's mic has closed, routes back, or the next reopen does (SpeakerRouteRules.h). Waits for
 * the owner's step: never on CallKit's delegate queue (AudioOwner.h).
 */
void ForgetSpeakerChoice();
/** True when a speaker-route change needs the SDL devices closed and reopened (Android AudioRecord goes silent otherwise). */
bool SpeakerToggleNeedsDeviceReopen();

/**
 * Voice clips (recording and playing one; not live media). They go through this file so the phone's one audio
 * session has one coordinator: nothing here runs while live media (or a tone) holds the session, an activation
 * cancels a pending delayed release, and the release retries when the system says
 * the session is busy and gives up if live media has taken it meanwhile. Everywhere without a session to manage
 * these do nothing. Call after the SDL device has been opened (SDL rewrites the iOS session when it opens one).
 * Deprecated (ao3): post a Clip claim on the audio owner instead (AudioOwner::Post); each of these is one, with a wait
 * for the owner's step — never on CallKit's delegate queue (AudioOwner.h), where the post is the form to use.
 */
void ActivateForVoicePlayback();
void ActivateForVoiceRecording();
void ReleaseVoice();

/**
 * The incoming ring (a short holder, like a voice clip): out loud, over other apps' audio, which it ducks (iOS). While
 * a call or a ringback has the session, nothing changes: the call's session plays the ring. ReleaseRing lets go; the
 * session is released once no voice clip has it either, and never once a call took it. Call after the speaker opened.
 * Everywhere without a session to manage these do nothing. Deprecated (ao3): post a Ring claim on the audio owner
 * instead (AudioOwner::Post); each of these is one, with a wait for the owner's step — never on CallKit's delegate
 * queue (AudioOwner.h), where the post is the form to use.
 */
void ActivateForRing();
void ReleaseRing();

/** Opus encoder complexity (0–10): 5 on phones (CPU / battery), 8 on desktop. */
int OpusEncoderComplexity();

/** SDL capture-open attempts (Android OEM AAudio races; 1 elsewhere). */
int CaptureOpenAttemptCount();
/** Delay before attempt `index` (0-based). */
int CaptureOpenRetryDelayMs(int attempt_index);
/** Sleep before reopening capture after a speaker-route change. 0 elsewhere. */
int CaptureReopenSettleDelayMs();
/** Platform SDL audio hints around capture (AAudio voice-communication on Android). */
void ApplyCaptureAudioHints();
void ClearCaptureAudioHints();

} // namespace AudioSession

} // namespace pp::media
