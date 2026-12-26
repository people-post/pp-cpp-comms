#include "voice_binding/AndroidVoice_Android.h"

#include "media/AndroidPlatform_Android.h"
#include "messaging/voice/VoicePlatform_Android.h"
#include "voice_binding/types/Names.h"

namespace pp::voice_binding {

void BindAndroidVoice() {
  static constexpr AndroidVoicePlatform kPlatform{.jni_env = &AndroidJniEnv, .activity = &AndroidActivity};
  SetAndroidVoicePlatform(kPlatform);
}

} // namespace pp::voice_binding
