#include "media/AudioOwnerTarget.h"

#include <gtest/gtest.h>
#include <string>
#include <vector>
#include "media/types/Names.h"

// The audio owner's pure decisions (projects/audio-resilience AR015, DESIGN § The audio owner): the target table, the
// step order and the mic's health by level.

namespace pp::media::audio_owner {
namespace {

using Kinds = std::vector<ClaimKind>;

const std::vector<Output> kPhone{Output::Earpiece, Output::Speaker};
const std::vector<Output> kPhoneAndBluetooth{Output::Earpiece, Output::Speaker, Output::Bluetooth};
const std::vector<Output> kTablet{Output::Speaker};

SessionShape Voice() {
  SessionShape shape;
  shape.active = true;
  shape.category = SessionCategory::PlayAndRecord;
  shape.mode = SessionMode::VoiceChat;
  return shape;
}

SessionShape Playback() {
  SessionShape shape;
  shape.active = true;
  return shape;
}

SessionShape RingShape() {
  SessionShape shape = Playback();
  shape.mixes_with_others = true;
  shape.ducks_others = true;
  return shape;
}

SessionShape ClipRecordShape() {
  SessionShape shape = Playback();
  shape.category = SessionCategory::PlayAndRecord;
  shape.speaker_by_default = true;
  return shape;
}

Claims ClaimsOf(const Kinds& kinds) {
  Claims claims;
  for (const ClaimKind kind : kinds) {
    switch (kind) {
      case ClaimKind::Call:
        claims.call = true;
        break;
      case ClaimKind::Ringback:
        claims.ringback = true;
        break;
      case ClaimKind::EndTone:
        claims.end_tone = true;
        break;
      case ClaimKind::Ring:
        claims.ring = true;
        break;
      case ClaimKind::Clip:
        claims.clip = ClipUse::Play;
        break;
    }
  }
  return claims;
}

Facts PhoneFacts() {
  Facts facts;
  facts.outputs = kPhone;
  facts.has_voice_unit = true;
  return facts;
}

struct Row {
  std::string name;
  Kinds claims;
  Facts facts;
  std::optional<ClaimKind> plays;
  std::optional<SessionShape> session;
  std::optional<DeviceSet> devices;
  WaitReason wait;
  Kinds not_served;
};

Facts With(Facts facts, const std::optional<SystemCallKind> system_call, const std::optional<ClaimKind> served = {},
           const bool interrupted = false, const bool session_active = false) {
  facts.system_call = system_call;
  facts.served = served;
  facts.interrupted = interrupted;
  facts.session_active = session_active;
  return facts;
}

// The DESIGN table, first match wins, over claim sets × facts.
TEST(AudioOwnerTargetTest, TheTargetTable) {
  const Facts phone = PhoneFacts();
  Facts no_voice_unit = phone;
  no_voice_unit.has_voice_unit = false;
  const auto pending = SystemCallKind::ShownPending;
  const auto at_once = SystemCallKind::EndsAtOnce;
  const auto own = SystemCallKind::CallsOwn;
  const std::vector<Row> rows{
      {"nothing claimed", {}, phone, {}, SessionShape{}, DeviceSet::None, WaitReason::None, {}},
      {"call", {ClaimKind::Call}, phone, ClaimKind::Call, Voice(), DeviceSet::VoicePair, WaitReason::None, {}},
      {"call without a voice unit",
       {ClaimKind::Call},
       no_voice_unit,
       ClaimKind::Call,
       Voice(),
       DeviceSet::Separate,
       WaitReason::None,
       {}},
      {"no ring under a call",
       {ClaimKind::Call, ClaimKind::Ring},
       phone,
       ClaimKind::Call,
       Voice(),
       DeviceSet::VoicePair,
       WaitReason::None,
       {ClaimKind::Ring}},
      {"call over ringback, end tone, ring and clip",
       {ClaimKind::Clip, ClaimKind::Ring, ClaimKind::EndTone, ClaimKind::Ringback, ClaimKind::Call},
       phone,
       ClaimKind::Call,
       Voice(),
       DeviceSet::VoicePair,
       WaitReason::None,
       {ClaimKind::Ringback, ClaimKind::EndTone, ClaimKind::Ring, ClaimKind::Clip}},
      {"ringback takes the call's session",
       {ClaimKind::Ringback},
       phone,
       ClaimKind::Ringback,
       Voice(),
       DeviceSet::PlayOnly,
       WaitReason::None,
       {}},
      {"ringback over the end tone",
       {ClaimKind::EndTone, ClaimKind::Ringback},
       phone,
       ClaimKind::Ringback,
       Voice(),
       DeviceSet::PlayOnly,
       WaitReason::None,
       {ClaimKind::EndTone}},
      {"end tone keeps the session the call left",
       {ClaimKind::EndTone},
       With(phone, {}, {}, false, true),
       ClaimKind::EndTone,
       std::nullopt,
       DeviceSet::PlayOnly,
       WaitReason::None,
       {}},
      {"end tone after the session went",
       {ClaimKind::EndTone},
       phone,
       ClaimKind::EndTone,
       Playback(),
       DeviceSet::PlayOnly,
       WaitReason::None,
       {}},
      {"end tone over a ring",
       {ClaimKind::Ring, ClaimKind::EndTone},
       With(phone, {}, {}, false, true),
       ClaimKind::EndTone,
       std::nullopt,
       DeviceSet::PlayOnly,
       WaitReason::None,
       {ClaimKind::Ring}},
      {"ring ducks others",
       {ClaimKind::Ring},
       phone,
       ClaimKind::Ring,
       RingShape(),
       DeviceSet::PlayOnly,
       WaitReason::None,
       {}},
      {"ring over a clip",
       {ClaimKind::Clip, ClaimKind::Ring},
       phone,
       ClaimKind::Ring,
       RingShape(),
       DeviceSet::PlayOnly,
       WaitReason::None,
       {ClaimKind::Clip}},
      {"clip played", {ClaimKind::Clip}, phone, ClaimKind::Clip, Playback(), DeviceSet::PlayOnly, WaitReason::None, {}},
      // A system call that is not the call's own: what is not served yet waits.
      {"call waits for a pending system call",
       {ClaimKind::Call},
       With(phone, pending),
       {},
       std::nullopt,
       std::nullopt,
       WaitReason::SystemCall,
       {ClaimKind::Call}},
      {"call waits for a system call that ends at once",
       {ClaimKind::Call},
       With(phone, at_once),
       {},
       std::nullopt,
       std::nullopt,
       WaitReason::SystemCall,
       {ClaimKind::Call}},
      {"ring does not start under a system call",
       {ClaimKind::Ring},
       With(phone, pending),
       {},
       std::nullopt,
       std::nullopt,
       WaitReason::SystemCall,
       {ClaimKind::Ring}},
      {"ringback does not start under a system call",
       {ClaimKind::Ringback},
       With(phone, at_once),
       {},
       std::nullopt,
       std::nullopt,
       WaitReason::SystemCall,
       {ClaimKind::Ringback}},
      {"wait never undoes an active call",
       {ClaimKind::Call},
       With(phone, pending, ClaimKind::Call),
       ClaimKind::Call,
       std::nullopt,
       std::nullopt,
       WaitReason::None,
       {}},
      {"a served ring waits out a call claim",
       {ClaimKind::Call, ClaimKind::Ring},
       With(phone, pending, ClaimKind::Ring),
       {},
       std::nullopt,
       std::nullopt,
       WaitReason::SystemCall,
       {ClaimKind::Call, ClaimKind::Ring}},
      {"the call's own system call does not wait",
       {ClaimKind::Call},
       With(phone, own),
       ClaimKind::Call,
       Voice(),
       DeviceSet::VoicePair,
       WaitReason::None,
       {}},
      // AR006's pause: the OS holds the audio, every claim waits.
      {"interrupted call",
       {ClaimKind::Call},
       With(phone, {}, ClaimKind::Call, true, true),
       {},
       std::nullopt,
       std::nullopt,
       WaitReason::Interrupted,
       {ClaimKind::Call}},
      {"interrupted beats a system call",
       {ClaimKind::Call},
       With(phone, pending, ClaimKind::Call, true),
       {},
       std::nullopt,
       std::nullopt,
       WaitReason::Interrupted,
       {ClaimKind::Call}},
      {"interrupted with nothing claimed",
       {},
       With(phone, {}, {}, true),
       {},
       SessionShape{},
       DeviceSet::None,
       WaitReason::None,
       {}},
  };
  for (const Row& row : rows) {
    SCOPED_TRACE(row.name);
    const Target target = DecideAudioTarget(ClaimsOf(row.claims), row.facts);
    EXPECT_EQ(target.plays, row.plays);
    EXPECT_EQ(target.session, row.session);
    EXPECT_EQ(target.devices, row.devices);
    EXPECT_EQ(target.wait, row.wait);
    EXPECT_EQ(target.not_served, row.not_served);
  }
}

TEST(AudioOwnerTargetTest, ClipRecordOpensSeparateDevicesOnTheSpeaker) {
  Claims claims;
  claims.clip = ClipUse::Record;
  const Target target = DecideAudioTarget(claims, PhoneFacts());
  EXPECT_EQ(target.plays, ClaimKind::Clip);
  EXPECT_EQ(target.session, ClipRecordShape());
  EXPECT_EQ(target.devices, DeviceSet::Separate);
  EXPECT_EQ(target.output, std::nullopt);
}

TEST(AudioOwnerTargetTest, OutputChoiceAppliesOnlyWhenAmongTheOutputs) {
  Claims claims;
  claims.call = true;
  claims.output_choice = Output::Bluetooth;
  Facts facts = PhoneFacts();

  facts.outputs = kPhoneAndBluetooth;
  Target target = DecideAudioTarget(claims, facts);
  EXPECT_EQ(target.output, Output::Bluetooth);
  EXPECT_FALSE(target.output_choice_unavailable);

  facts.outputs = kPhone; // the headset went
  target = DecideAudioTarget(claims, facts);
  EXPECT_EQ(target.output, std::nullopt);
  EXPECT_TRUE(target.output_choice_unavailable);

  claims.output_choice = Output::Speaker;
  target = DecideAudioTarget(claims, facts);
  EXPECT_EQ(target.output, Output::Speaker);
}

TEST(AudioOwnerTargetTest, OneBuiltInOutputIsNoChoiceAndIsTheOutput) {
  EXPECT_FALSE(HasOutputChoice({}));
  EXPECT_FALSE(HasOutputChoice(kTablet));
  EXPECT_FALSE(HasOutputChoice({Output::Speaker, Output::Unknown}));
  EXPECT_TRUE(HasOutputChoice(kPhone));

  Claims claims;
  claims.call = true;
  claims.output_choice = Output::Earpiece;
  Facts facts = PhoneFacts();
  facts.outputs = kTablet;
  Target target = DecideAudioTarget(claims, facts);
  EXPECT_EQ(target.output, Output::Speaker) << "a tablet plays on its one output";
  EXPECT_TRUE(target.session->speaker_by_default);
  EXPECT_FALSE(target.output_choice_unavailable) << "a tablet has no choice to miss";

  claims.output_choice.reset();
  EXPECT_EQ(DecideAudioTarget(claims, facts).output, Output::Speaker) << "chosen or not";
  facts.outputs.clear(); // a desktop: no outputs to apply
  target = DecideAudioTarget(claims, facts);
  EXPECT_EQ(target.output, std::nullopt);
  EXPECT_FALSE(target.session->speaker_by_default);
}

TEST(AudioOwnerTargetTest, TheSpeakerChoiceIsInTheCallsSettings) {
  Claims claims;
  claims.call = true;
  claims.output_choice = Output::Speaker;
  Target target = DecideAudioTarget(claims, PhoneFacts());
  EXPECT_TRUE(target.session->speaker_by_default);
  claims.output_choice = Output::Earpiece;
  target = DecideAudioTarget(claims, PhoneFacts());
  EXPECT_FALSE(target.session->speaker_by_default);
  EXPECT_EQ(*target.session, Voice()) << "the earpiece is the call's settings as they were";
}

TEST(AudioOwnerTargetTest, OutputChoiceRidesTheRingbackNotTheRing) {
  Claims claims;
  claims.output_choice = Output::Speaker;
  claims.ringback = true;
  EXPECT_EQ(DecideAudioTarget(claims, PhoneFacts()).output, Output::Speaker);
  claims.ringback = false;
  claims.ring = true;
  EXPECT_EQ(DecideAudioTarget(claims, PhoneFacts()).output, std::nullopt);
}

TEST(AudioOwnerTargetTest, WaitLeavesSessionAndDevicesAlone) {
  Claims claims;
  claims.call = true;
  const Target target = DecideAudioTarget(claims, With(PhoneFacts(), SystemCallKind::ShownPending));
  Observed observed;
  observed.session = Playback();
  observed.devices = DeviceSet::PlayOnly;
  EXPECT_EQ(NextStep(target, observed), Step{}) << "no category, no activation, no devices while it waits";
}

// Steps: close dropped streams → category → activate → devices → output.
TEST(AudioOwnerTargetTest, StepsGoInOrder) {
  Claims claims;
  claims.call = true;
  claims.output_choice = Output::Speaker;
  const Target target = DecideAudioTarget(claims, PhoneFacts());

  Observed observed;
  observed.streams_open = {ClaimKind::Ring};
  observed.session = RingShape();
  observed.devices = DeviceSet::PlayOnly;
  observed.output = Output::Earpiece;

  std::vector<StepKind> taken;
  for (int i = 0; i < 10; ++i) {
    const Step step = NextStep(target, observed);
    if (step.kind == StepKind::None) {
      break;
    }
    taken.push_back(step.kind);
    switch (step.kind) {
      case StepKind::CloseStream:
        EXPECT_EQ(step.stream, ClaimKind::Ring);
        observed.streams_open.clear();
        break;
      case StepKind::SetCategory: {
        const bool active = observed.session.active;
        observed.session = *target.session;
        observed.session.active = active;
        break;
      }
      case StepKind::Activate:
        observed.session.active = true;
        break;
      case StepKind::OpenDevices:
        observed.devices = *target.devices;
        break;
      case StepKind::ApplyOutput:
        observed.output = *target.output;
        break;
      default:
        ADD_FAILURE() << StepKindName(step.kind);
        break;
    }
  }
  // Ring → call is a category step on the active session, not a deactivation.
  EXPECT_EQ(taken, (std::vector<StepKind>{StepKind::CloseStream, StepKind::SetCategory, StepKind::OpenDevices,
                                          StepKind::ApplyOutput}));
}

TEST(AudioOwnerTargetTest, ColdStartActivatesAfterTheCategory) {
  Claims claims;
  claims.call = true;
  const Target target = DecideAudioTarget(claims, PhoneFacts());
  Observed observed;
  EXPECT_EQ(NextStep(target, observed).kind, StepKind::SetCategory);
  observed.session = *target.session;
  observed.session.active = false;
  EXPECT_EQ(NextStep(target, observed).kind, StepKind::Activate);
  observed.session.active = true;
  EXPECT_EQ(NextStep(target, observed).kind, StepKind::OpenDevices);
  observed.devices = DeviceSet::VoicePair;
  EXPECT_EQ(NextStep(target, observed), Step{});
}

TEST(AudioOwnerTargetTest, EmptyTargetClosesThenDeactivatesLast) {
  const Target target = DecideAudioTarget(Claims{}, PhoneFacts());
  Observed observed;
  observed.streams_open = {ClaimKind::Call};
  observed.session = Voice();
  observed.devices = DeviceSet::VoicePair;
  observed.output = Output::Speaker;

  EXPECT_EQ(NextStep(target, observed), (Step{StepKind::CloseStream, ClaimKind::Call}));
  observed.streams_open.clear();
  EXPECT_EQ(NextStep(target, observed).kind, StepKind::CloseDevices);
  observed.devices = DeviceSet::None;
  EXPECT_EQ(NextStep(target, observed).kind, StepKind::Deactivate);
  observed.session.active = false;
  EXPECT_EQ(NextStep(target, observed), Step{});
}

TEST(AudioOwnerTargetTest, EndToneTakesNoSessionStep) {
  Claims claims;
  claims.end_tone = true;
  const Target target = DecideAudioTarget(claims, With(PhoneFacts(), {}, {}, false, true));
  Observed observed;
  observed.streams_open = {ClaimKind::Call};
  observed.session = Voice();
  observed.devices = DeviceSet::VoicePair;
  EXPECT_EQ(NextStep(target, observed), (Step{StepKind::CloseStream, ClaimKind::Call}));
  observed.streams_open.clear();
  EXPECT_EQ(NextStep(target, observed).kind, StepKind::OpenDevices) << "the call's session as it is";
  observed.devices = DeviceSet::PlayOnly;
  EXPECT_EQ(NextStep(target, observed), Step{});
}

TEST(AudioOwnerTargetTest, NamesAreStable) {
  EXPECT_STREQ(ClaimKindName(ClaimKind::EndTone), "end_tone");
  EXPECT_STREQ(DeviceSetName(DeviceSet::VoicePair), "voice_pair");
  EXPECT_STREQ(WaitReasonName(WaitReason::SystemCall), "system_call");
  EXPECT_STREQ(StepKindName(StepKind::ApplyOutput), "apply_output");
}

// Mic health by level.

MicHealthInput SilentOwnMic() {
  MicHealthInput input;
  input.below_floor_ms = MicLevel::kSilentAfterMs;
  return input;
}

TEST(AudioOwnerMicHealthTest, SilentAfterTwoSecondsBelowTheFloor) {
  MicHealthInput input = SilentOwnMic();
  input.below_floor_ms = MicLevel::kSilentAfterMs - 1;
  EXPECT_FALSE(JudgeMicHealth(input).silent);
  input.below_floor_ms = MicLevel::kSilentAfterMs;
  EXPECT_TRUE(JudgeMicHealth(input).silent);
}

// The silence is set against the disturbance known when it began: the step that repairs the route a moment later (a
// reconcile) does not take the attribution back (R15's NearSilence under a slow runner), and a notice that lags the
// change it reports still counts.
TEST(AudioOwnerMicHealthTest, ALaterDisturbanceKeepsTheAttribution) {
  constexpr int64_t kOpened = 1'000;
  constexpr int64_t kRoute = 10'000;
  // Silence 5 ms after the route change; the reconcile's step at +20 ms.
  EXPECT_EQ(SilenceAfterDisturbance(kRoute + 5, kRoute, kRoute + 20, kOpened), std::optional<int64_t>{5});
  // No disturbance since the open: set against the open.
  EXPECT_EQ(SilenceAfterDisturbance(kOpened + 300, 0, 0, kOpened), std::optional<int64_t>{300});
  // The notice comes 50 ms after the silence began: attributable.
  EXPECT_EQ(SilenceAfterDisturbance(kRoute, kOpened - 500, kRoute + 50, kOpened), std::optional<int64_t>{9'000});
  EXPECT_EQ(SilenceAfterDisturbance(kRoute, 0, kRoute + 50, 0), std::optional<int64_t>{0});
  // In the same millisecond, as a clock that moves in steps may tell them: the same.
  EXPECT_EQ(SilenceAfterDisturbance(kRoute, 0, kRoute, 0), std::optional<int64_t>{0});
  // One past the window after the silence began: not this silence's.
  EXPECT_EQ(SilenceAfterDisturbance(kRoute, 0, kRoute + MicLevel::kDisturbanceWindowMs + 1, 0), std::nullopt);
  // Nothing known at all.
  EXPECT_EQ(SilenceAfterDisturbance(kRoute, 0, 0, 0), std::nullopt);
  MicHealthInput input = SilentOwnMic();
  input.signal_since_open = true;
  input.silence_after_disturbance_ms = SilenceAfterDisturbance(kRoute + 5, kRoute, kRoute + 20, kOpened);
  EXPECT_TRUE(JudgeMicHealth(input).repair);
}

TEST(AudioOwnerMicHealthTest, MutedOrInterruptedIsNotSilent) {
  MicHealthInput input = SilentOwnMic();
  input.muted = true;
  EXPECT_FALSE(JudgeMicHealth(input).silent);
  input.muted = false;
  input.interrupted = true;
  EXPECT_FALSE(JudgeMicHealth(input).silent);
}

TEST(AudioOwnerMicHealthTest, NoSignalSinceOpenIsRepaired) {
  const MicHealthVerdict verdict = JudgeMicHealth(SilentOwnMic());
  EXPECT_TRUE(verdict.silent);
  EXPECT_TRUE(verdict.repair);
}

TEST(AudioOwnerMicHealthTest, SilenceJustAfterADisturbanceIsRepaired) {
  MicHealthInput input = SilentOwnMic();
  input.signal_since_open = true;
  input.silence_after_disturbance_ms = MicLevel::kDisturbanceWindowMs;
  EXPECT_TRUE(JudgeMicHealth(input).repair);
  input.silence_after_disturbance_ms = MicLevel::kDisturbanceWindowMs + 1;
  EXPECT_TRUE(JudgeMicHealth(input).silent) << "reported always";
  EXPECT_FALSE(JudgeMicHealth(input).repair) << "not attributable";
  input.silence_after_disturbance_ms.reset();
  EXPECT_FALSE(JudgeMicHealth(input).repair);
}

TEST(AudioOwnerMicHealthTest, NotRepairedAtSpeedAfterThreeUnchangedRepairs) {
  MicHealthInput input = SilentOwnMic();
  input.unchanged_repairs = MicLevel::kMaxUnchangedRepairs - 1;
  EXPECT_TRUE(JudgeMicHealth(input).repair);
  input.unchanged_repairs = MicLevel::kMaxUnchangedRepairs;
  EXPECT_TRUE(JudgeMicHealth(input).silent);
  EXPECT_FALSE(JudgeMicHealth(input).repair);
}

TEST(AudioOwnerMicHealthTest, VoiceUnitGatingAfterSignalIsNeverARepair) {
  MicHealthInput input = SilentOwnMic();
  input.voice_unit = true;
  input.signal_since_open = true;
  input.silence_after_disturbance_ms = 0;
  const MicHealthVerdict verdict = JudgeMicHealth(input);
  EXPECT_FALSE(verdict.silent);
  EXPECT_FALSE(verdict.repair);

  input.signal_since_open = false; // a unit that never gave signal is a silent mic
  EXPECT_TRUE(JudgeMicHealth(input).repair);
}

// R17: a headset's own gate (a Bluetooth mic muted at the headset) is reported, never repaired.
TEST(AudioOwnerMicHealthTest, HeadsetGateIsReportedNeverRepaired) {
  MicHealthInput input = SilentOwnMic();
  input.own_mic = false;
  for (const bool signal : {false, true}) {
    input.signal_since_open = signal;
    input.silence_after_disturbance_ms = 0;
    const MicHealthVerdict verdict = JudgeMicHealth(input);
    EXPECT_TRUE(verdict.silent);
    EXPECT_FALSE(verdict.repair);
  }
}

} // namespace
} // namespace pp::media::audio_owner
