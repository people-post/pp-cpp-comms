#pragma once

#include "media/MediaDeviceArbiter.h"
#include "messaging/voice/VoicePlayer.h"
#include "messaging/voice/VoiceRecorder.h"

#include <memory>
#include <string>
#include "voice_binding/types/Names.h"

namespace pp::voice_binding {

/** Holder names a voice message takes on the media device arbiter. */
inline constexpr const char* kVoiceRecorderHolder = "voice-recorder";
inline constexpr const char* kVoicePlayerHolder = "voice-player";

/** The microphone through the arbiter, exclusive with calls. */
std::unique_ptr<IVoiceCaptureSource> CreateArbiterVoiceCaptureSource(
    MediaDeviceArbiter& devices = MediaDeviceArbiter::Default());

/** The speaker through the arbiter. Refused while a call, a ringtone or a recording has the device. */
std::unique_ptr<IVoicePlaybackSink> CreateArbiterVoicePlaybackSink(
    MediaDeviceArbiter& devices = MediaDeviceArbiter::Default());

/** Who has the microphone or speaker that a voice message would need (a call, a ringtone), or empty. */
std::string VoiceDeviceBlockedBy(MediaDeviceArbiter& devices);

} // namespace pp::voice_binding
