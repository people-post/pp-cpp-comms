#include "voice_binding/VoiceAudioSession.h"

#include "media/AudioSession.h"
#include "voice_binding/types/Names.h"

namespace pp::voice_binding {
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
} // namespace pp::voice_binding
