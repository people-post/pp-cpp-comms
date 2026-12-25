#pragma once
// The audio owner's decisions (projects/audio-resilience AR015, DESIGN § The audio owner): the claims on the audio
// session and the facts about the OS, the target a pure function gives from them, the next ordered step toward it,
// and the mic's health by its level. Pure: no state, no OS, no clock; the owner (ao3) observes, decides and acts.

#include "media/AudioSession.h"

#include <cstdint>
#include <optional>
#include <vector>
#include "media/types/Names.h"

namespace pp::media::audio_owner {

using Output = AudioSession::AudioOutput;

/** Who wants audio, in the order the target serves them: the first one present plays. */
enum class ClaimKind : uint8_t { Call, Ringback, EndTone, Ring, Clip };
const char* ClaimKindName(ClaimKind kind);

/** A voice clip plays a message or records one. */
enum class ClipUse : uint8_t { Play, Record };

/** The claims present now. A claim is posted and taken back by its user; the owner reads the set. */
struct Claims {
  /** The call's audio: mic and playout, voice processing where the device has it. */
  bool call = false;
  /** A tone out loud on the call's future session (a call ringing out). */
  bool ringback = false;
  /** A short tone after a call, on the session the call leaves. */
  bool end_tone = false;
  /** The incoming ring, out loud over other apps' audio (ducking it). */
  bool ring = false;
  /** A voice message played or recorded. */
  std::optional<ClipUse> clip;
  /** The person's output choice for the call and its ringback (none: the OS's default). */
  std::optional<Output> output_choice;

  bool Has(ClaimKind kind) const;
};

/** A system call the session was not necessarily given for (DESIGN § Facts). */
enum class SystemCallKind : uint8_t {
  /** A product reported it for an incoming push and ends it as soon as it rings in the app. */
  EndsAtOnce,
  /** On the system's screen, not answered yet. */
  ShownPending,
  /** The call's own (O2: the session is given to the call through it). */
  CallsOwn,
};

enum class SessionCategory : uint8_t { Playback, PlayAndRecord };
enum class SessionMode : uint8_t { Default, VoiceChat };

/** A session's settings in platform-neutral words; the iOS and Android ports map them. */
struct SessionShape {
  bool active = false;
  SessionCategory category = SessionCategory::Playback;
  SessionMode mode = SessionMode::Default;
  /** Plays over other apps' audio instead of stopping it. */
  bool mixes_with_others = false;
  /** Lowers other apps' audio while it plays. */
  bool ducks_others = false;
  /** The loudspeaker rather than the earpiece without an override: a clip being recorded; the call's and the
   *  ringback's session with the speaker as its output. */
  bool speaker_by_default = false;

  bool operator==(const SessionShape&) const = default;
};

/** Which devices the target opens. */
enum class DeviceSet : uint8_t {
  None,
  /** The voice-processing unit: mic and speaker as one, with echo cancellation. */
  VoicePair,
  /** A separate mic and speaker. */
  Separate,
  /** A speaker only (a tone, a ring, a clip played). */
  PlayOnly,
};
const char* DeviceSetName(DeviceSet devices);

/** What the OS says or is read to have. */
struct Facts {
  /** The OS took the audio and the take is not over yet (AR006's pause): said, or observed. */
  bool interrupted = false;
  /** A system call that is up and is not the call's own, of this kind; none: no such call is up. */
  std::optional<SystemCallKind> system_call;
  /** The outputs the device has now (read from the OS after every step and route notice). */
  std::vector<Output> outputs;
  /** The device has a voice-processing unit. */
  bool has_voice_unit = false;
  /** The claim served now (its stream plays), if any. */
  std::optional<ClaimKind> served;
  /** The session is active now. */
  bool session_active = false;
};

/** Why a claim waits. */
enum class WaitReason : uint8_t { None, SystemCall, Interrupted };
const char* WaitReasonName(WaitReason reason);

/** Where the owner moves the OS. A field left empty is not the target's to change: the OS keeps what it has. */
struct Target {
  /** The session's settings and activation; none: leave the session as it is (a wait, or the end tone's). */
  std::optional<SessionShape> session;
  /** The devices to have open; none: leave them as they are (a wait). */
  std::optional<DeviceSet> devices;
  /** The output to apply: the choice among the outputs, or a device's one output; none: leave the OS's (no choice, or
   *  the choice is not among the outputs). */
  std::optional<Output> output;
  /** The person chose an output the device does not have now: the call says so. */
  bool output_choice_unavailable = false;
  /** The claim that plays. */
  std::optional<ClaimKind> plays;
  /** Why the first claim present is not served; None when it is. */
  WaitReason wait = WaitReason::None;
  /** The claims present that the target does not serve: each is told so, and told again when it is served. */
  std::vector<ClaimKind> not_served;
};

/** Whether `outputs` offer a choice: a device with one output (a tablet with no earpiece, nothing plugged in) has none. */
bool HasOutputChoice(const std::vector<Output>& outputs);

/**
 * The target for `claims` given `facts` (DESIGN § The target). The first claim present (Call, Ringback, EndTone, Ring,
 * Clip) plays; no Ring under a Call. While the OS holds the audio, every claim waits. While a system call is up that is
 * not the call's own, what is not served yet waits (no activation, no devices) and what is served is left alone.
 */
Target DecideAudioTarget(const Claims& claims, const Facts& facts);

/** What the owner observes of the OS, by effect (AR006), for the next step. */
struct Observed {
  /** The claims whose stream is open now. */
  std::vector<ClaimKind> streams_open;
  /** The session's settings read back (`active` included). */
  SessionShape session;
  /** The devices open now. */
  DeviceSet devices = DeviceSet::None;
  /** The output in use now. */
  Output output = Output::Unknown;
};

enum class StepKind : uint8_t {
  None,
  /** Close a stream the target drops (Step::stream). */
  CloseStream,
  /** Change the category, mode and options; the session may stay active (ring → call is this step alone). */
  SetCategory,
  Activate,
  OpenDevices,
  ApplyOutput,
  CloseDevices,
  /** The last step of an empty target, once every stream and device closed. */
  Deactivate,
};
const char* StepKindName(StepKind kind);

struct Step {
  StepKind kind = StepKind::None;
  /** The stream to close (CloseStream). */
  std::optional<ClaimKind> stream;

  bool operator==(const Step&) const = default;
};

/**
 * The next step toward `target` from `observed`, one at a time in DESIGN's order: close the streams the target drops,
 * change the category, activate, open the devices, apply the output. An inactive target closes the devices, then
 * deactivates. None: the OS has the target.
 */
Step NextStep(const Target& target, const Observed& observed);

/** The mic's health by its level (DESIGN § Mic health is a level). */
struct MicLevel {
  /** A packet whose peak is below this is near-silence: a phone mic's noise sits around −70 to −50 dBFS. */
  static constexpr float kSilentPeakDbfs = -90.0F;
  /** Near-silence this long, unmuted and not interrupted: the mic is silent. */
  static constexpr int64_t kSilentAfterMs = 2000;
  /** Silence that began within this long of a disturbance the owner knows of is attributable to it. */
  static constexpr int64_t kDisturbanceWindowMs = 2000;
  /** After this many repairs in a row that left the mic silent, the silence is the input's own state. */
  static constexpr int kMaxUnchangedRepairs = 3;
};

struct MicHealthInput {
  /** How long the packets' peak has stayed below MicLevel::kSilentPeakDbfs (0: the last one was above). */
  int64_t below_floor_ms = 0;
  bool muted = false;
  /** The OS holds the audio. */
  bool interrupted = false;
  /** The input is the device's own mic (read from the route), not a headset's or a Bluetooth device's. */
  bool own_mic = true;
  /** The input is a voice-processing unit, which gates its output while the far end talks (AR012). */
  bool voice_unit = false;
  /** Any packet since the input opened held a signal. */
  bool signal_since_open = false;
  /** How long after the last disturbance the owner knows of (a route or category step, an interruption's end, a
   *  reopen) the silence began; none: no disturbance known since the input opened. */
  std::optional<int64_t> silence_after_disturbance_ms;
  /** Repairs in a row that left the mic silent; the owner starts it over at each new disturbance. */
  int unchanged_repairs = 0;
};

struct MicHealthVerdict {
  /** Reported (I2) and counted in the call's summary. */
  bool silent = false;
  /** A repair is due (AR006's mic row; its backoff is the mismatch's). */
  bool repair = false;
};

/**
 * Silent is reported on any input; a repair only when the silence is attributable: the device's own mic, and either no
 * signal since it opened or silence that began just after a known disturbance; never at speed after repairs that
 * changed nothing. A voice-processing unit's gating after it gave signal is not silence (AR012), and a headset's own
 * gate is reported, never repaired (R17).
 */
MicHealthVerdict JudgeMicHealth(const MicHealthInput& input);

/**
 * MicHealthInput::silence_after_disturbance_ms from the times (monotonic ms, 0: none): how long after the latest
 * disturbance known when the silence began (or after the input's open) it began; or 0 when a disturbance is noted
 * when the silence began or within MicLevel::kDisturbanceWindowMs after it (its notice can lag the change that silenced
 * the mic). A disturbance noted later (the step that repairs a route) never takes the attribution back.
 */
std::optional<int64_t> SilenceAfterDisturbance(int64_t silence_since_ms, int64_t disturbance_at_silence_ms,
                                               int64_t latest_disturbance_ms, int64_t opened_ms);

} // namespace pp::media::audio_owner
