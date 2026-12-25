#include "media/AudioOwnerTarget.h"

#include <algorithm>
#include <array>
#include "media/types/Names.h"

namespace pp::media::audio_owner {
namespace {

constexpr std::array<ClaimKind, 5> kOrder{ClaimKind::Call, ClaimKind::Ringback, ClaimKind::EndTone, ClaimKind::Ring,
                                          ClaimKind::Clip};

bool Contains(const std::vector<Output>& outputs, const Output output) {
  return std::find(outputs.begin(), outputs.end(), output) != outputs.end();
}

/** The call's own settings: the ringback takes them too, so the call's start changes no category. */
SessionShape VoiceSession() {
  SessionShape shape;
  shape.active = true;
  shape.category = SessionCategory::PlayAndRecord;
  shape.mode = SessionMode::VoiceChat;
  return shape;
}

SessionShape PlaybackSession() {
  SessionShape shape;
  shape.active = true;
  shape.category = SessionCategory::Playback;
  return shape;
}

/**
 * The person's choice, made only when the device has it and has a choice at all; a device with one output (a tablet
 * with no earpiece) plays there, chosen or not. The call's settings say "the loudspeaker" with it (iOS:
 * DefaultToSpeaker), so a rewrite of the session keeps the choice.
 */
void ApplyOutputChoice(const Claims& claims, const Facts& facts, Target& target) {
  if (!HasOutputChoice(facts.outputs)) {
    const auto only = std::find_if(facts.outputs.begin(), facts.outputs.end(),
                                   [](const Output output) { return output != Output::Unknown; });
    if (only != facts.outputs.end()) {
      target.output = *only;
    }
  } else if (!claims.output_choice || *claims.output_choice == Output::Unknown) {
    return;
  } else if (Contains(facts.outputs, *claims.output_choice)) {
    target.output = claims.output_choice;
  } else {
    target.output_choice_unavailable = true;
  }
  if (target.session) {
    target.session->speaker_by_default = target.output == Output::Speaker;
  }
}

void ServeClaim(const ClaimKind kind, const Claims& claims, const Facts& facts, Target& target) {
  target.plays = kind;
  switch (kind) {
    case ClaimKind::Call:
      target.session = VoiceSession();
      target.devices = facts.has_voice_unit ? DeviceSet::VoicePair : DeviceSet::Separate;
      ApplyOutputChoice(claims, facts, target);
      return;
    case ClaimKind::Ringback:
      target.session = VoiceSession();
      target.devices = DeviceSet::PlayOnly;
      ApplyOutputChoice(claims, facts, target);
      return;
    case ClaimKind::EndTone:
      // The session the call left, as it is, for a second's tone; one gone already is opened for playback.
      if (!facts.session_active) {
        target.session = PlaybackSession();
      }
      target.devices = DeviceSet::PlayOnly;
      return;
    case ClaimKind::Ring: {
      SessionShape shape = PlaybackSession();
      shape.mixes_with_others = true;
      shape.ducks_others = true;
      target.session = shape;
      target.devices = DeviceSet::PlayOnly;
      return;
    }
    case ClaimKind::Clip: {
      SessionShape shape = PlaybackSession();
      if (claims.clip == ClipUse::Record) {
        shape.category = SessionCategory::PlayAndRecord;
        shape.speaker_by_default = true;
        target.devices = DeviceSet::Separate;
      } else {
        target.devices = DeviceSet::PlayOnly;
      }
      target.session = shape;
      return;
    }
  }
}

} // namespace

const char* ClaimKindName(const ClaimKind kind) {
  switch (kind) {
    case ClaimKind::Call:
      return "call";
    case ClaimKind::Ringback:
      return "ringback";
    case ClaimKind::EndTone:
      return "end_tone";
    case ClaimKind::Ring:
      return "ring";
    case ClaimKind::Clip:
      return "clip";
  }
  return "unknown";
}

const char* DeviceSetName(const DeviceSet devices) {
  switch (devices) {
    case DeviceSet::None:
      return "none";
    case DeviceSet::VoicePair:
      return "voice_pair";
    case DeviceSet::Separate:
      return "separate";
    case DeviceSet::PlayOnly:
      return "play_only";
  }
  return "unknown";
}

const char* WaitReasonName(const WaitReason reason) {
  switch (reason) {
    case WaitReason::None:
      return "none";
    case WaitReason::SystemCall:
      return "system_call";
    case WaitReason::Interrupted:
      return "interrupted";
  }
  return "unknown";
}

const char* StepKindName(const StepKind kind) {
  switch (kind) {
    case StepKind::None:
      return "none";
    case StepKind::CloseStream:
      return "close_stream";
    case StepKind::SetCategory:
      return "set_category";
    case StepKind::Activate:
      return "activate";
    case StepKind::OpenDevices:
      return "open_devices";
    case StepKind::ApplyOutput:
      return "apply_output";
    case StepKind::CloseDevices:
      return "close_devices";
    case StepKind::Deactivate:
      return "deactivate";
  }
  return "unknown";
}

bool Claims::Has(const ClaimKind kind) const {
  switch (kind) {
    case ClaimKind::Call:
      return call;
    case ClaimKind::Ringback:
      return ringback;
    case ClaimKind::EndTone:
      return end_tone;
    case ClaimKind::Ring:
      return ring;
    case ClaimKind::Clip:
      return clip.has_value();
  }
  return false;
}

bool HasOutputChoice(const std::vector<Output>& outputs) {
  const auto known =
      std::count_if(outputs.begin(), outputs.end(), [](const Output output) { return output != Output::Unknown; });
  return known > 1;
}

Target DecideAudioTarget(const Claims& claims, const Facts& facts) {
  Target target;
  std::optional<ClaimKind> first;
  for (const ClaimKind kind : kOrder) {
    if (claims.Has(kind) && !first) {
      first = kind;
    }
  }
  if (!first) {
    // Nobody wants audio: the session goes once every stream closed.
    target.session = SessionShape{};
    target.devices = DeviceSet::None;
    return target;
  }
  const auto wait = [&](const WaitReason reason) {
    // The session and the devices stay as they are; streams the target drops still close.
    target.wait = reason;
  };
  if (facts.interrupted) {
    wait(WaitReason::Interrupted); // AR006's pause: the OS has the audio, every claim waits
  } else if (facts.system_call && *facts.system_call != SystemCallKind::CallsOwn && facts.served != first) {
    wait(WaitReason::SystemCall); // what is not served yet waits; what is served is left alone (below)
  } else if (facts.system_call && *facts.system_call != SystemCallKind::CallsOwn) {
    target.plays = first; // served already: an active session and its devices are not the wait's to undo
  } else {
    ServeClaim(*first, claims, facts, target);
  }
  for (const ClaimKind kind : kOrder) {
    if (claims.Has(kind) && target.plays != kind) {
      target.not_served.push_back(kind);
    }
  }
  return target;
}

Step NextStep(const Target& target, const Observed& observed) {
  for (const ClaimKind open : observed.streams_open) {
    if (target.plays != open) {
      return Step{StepKind::CloseStream, open};
    }
  }
  if (target.session && !target.session->active) {
    if (observed.devices != DeviceSet::None) {
      return Step{StepKind::CloseDevices, std::nullopt};
    }
    if (observed.session.active) {
      return Step{StepKind::Deactivate, std::nullopt};
    }
    return {};
  }
  if (target.session) {
    SessionShape settings = *target.session;
    SessionShape read_back = observed.session;
    settings.active = false;
    read_back.active = false;
    if (settings != read_back) {
      return Step{StepKind::SetCategory, std::nullopt};
    }
    if (!observed.session.active) {
      return Step{StepKind::Activate, std::nullopt};
    }
  }
  if (target.devices && observed.devices != *target.devices) {
    return Step{*target.devices == DeviceSet::None ? StepKind::CloseDevices : StepKind::OpenDevices, std::nullopt};
  }
  if (target.output && observed.output != *target.output) {
    return Step{StepKind::ApplyOutput, std::nullopt};
  }
  return {};
}

MicHealthVerdict JudgeMicHealth(const MicHealthInput& input) {
  MicHealthVerdict verdict;
  if (input.muted || input.interrupted || input.below_floor_ms < MicLevel::kSilentAfterMs) {
    return verdict;
  }
  if (input.voice_unit && input.signal_since_open) {
    return verdict; // the unit's gating while the far end talks (AR012), not silence
  }
  verdict.silent = true;
  const bool attributable =
      !input.signal_since_open || (input.silence_after_disturbance_ms && *input.silence_after_disturbance_ms >= 0 &&
                                   *input.silence_after_disturbance_ms <= MicLevel::kDisturbanceWindowMs);
  verdict.repair = input.own_mic && attributable && input.unchanged_repairs < MicLevel::kMaxUnchangedRepairs;
  return verdict;
}

std::optional<int64_t> SilenceAfterDisturbance(const int64_t silence_since_ms, const int64_t disturbance_at_silence_ms,
                                               const int64_t latest_disturbance_ms, const int64_t opened_ms) {
  const int64_t since = std::max(disturbance_at_silence_ms, opened_ms);
  if (since > 0 && silence_since_ms >= since) {
    return silence_since_ms - since;
  }
  // In the same millisecond too: a disturbance then is the silence's cause or its companion, not a later one.
  if (latest_disturbance_ms > 0 && latest_disturbance_ms >= silence_since_ms &&
      latest_disturbance_ms - silence_since_ms <= MicLevel::kDisturbanceWindowMs) {
    return 0;
  }
  return std::nullopt;
}

} // namespace pp::media::audio_owner
