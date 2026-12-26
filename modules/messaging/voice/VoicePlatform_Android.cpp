#include "messaging/voice/VoicePlatform_Android.h"

#include "common/Logger.h"

#include <atomic>
#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

std::atomic<const AndroidVoicePlatform*> g_platform{nullptr};

/** What was given; null, and said in the log once, when nothing was: an app that forgets it builds and runs all the same. */
const AndroidVoicePlatform* Platform() {
  const AndroidVoicePlatform* platform = g_platform.load(std::memory_order_acquire);
  static std::atomic<bool> told{false};
  if (platform == nullptr && !told.exchange(true)) {
    logging::getLogger("VoicePlatform").error
        << "sound files neither play nor show their tags: SetAndroidVoicePlatform was not called at the app's start";
  }
  return platform;
}

} // namespace

void SetAndroidVoicePlatform(const AndroidVoicePlatform& platform) {
  g_platform.store(&platform, std::memory_order_release);
}

JNIEnv* AndroidVoiceJniEnv() {
  const AndroidVoicePlatform* platform = Platform();
  return platform != nullptr && platform->jni_env != nullptr ? platform->jni_env() : nullptr;
}

jobject AndroidVoiceActivity() {
  const AndroidVoicePlatform* platform = Platform();
  return platform != nullptr && platform->activity != nullptr ? platform->activity() : nullptr;
}

} // namespace pp::messaging
