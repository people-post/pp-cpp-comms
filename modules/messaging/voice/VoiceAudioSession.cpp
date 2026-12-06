#include "messaging/voice/VoiceAudioSession.h"

#include "lib/media/AudioSession.h"
#include "messaging/voice/MediaNames.h"
#include "messaging/types/Names.h"

namespace pp::messaging {
namespace VoiceAudioSession {

void ActivateForPlayback() {
  AudioSession::ActivateForVoicePlayback();
}

void ActivateForRecording() {
  AudioSession::ActivateForVoiceRecording();
}

void RestoreForPlayback() {
  AudioSession::ActivateForVoicePlayback();
}

void Release() {
  AudioSession::ReleaseVoice();
}

} // namespace VoiceAudioSession
} // namespace pp::messaging
