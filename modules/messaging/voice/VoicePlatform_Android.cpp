#include "messaging/voice/VoicePlatform_Android.h"

#include <atomic>
#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

std::atomic<const AndroidVoicePlatform*> g_platform{nullptr};

} // namespace

void SetAndroidVoicePlatform(const AndroidVoicePlatform& platform) {
  g_platform.store(&platform, std::memory_order_release);
}

JNIEnv* AndroidVoiceJniEnv() {
  const AndroidVoicePlatform* platform = g_platform.load(std::memory_order_acquire);
  return platform != nullptr && platform->jni_env != nullptr ? platform->jni_env() : nullptr;
}

jobject AndroidVoiceActivity() {
  const AndroidVoicePlatform* platform = g_platform.load(std::memory_order_acquire);
  return platform != nullptr && platform->activity != nullptr ? platform->activity() : nullptr;
}

} // namespace pp::messaging
