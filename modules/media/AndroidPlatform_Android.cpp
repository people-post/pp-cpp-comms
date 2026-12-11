#include "media/AndroidPlatform_Android.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_system.h>

namespace pp::media {

JNIEnv* AndroidJniEnv() {
  return static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
}

jobject AndroidActivity() {
  return static_cast<jobject>(SDL_GetAndroidActivity());
}

} // namespace pp::media
