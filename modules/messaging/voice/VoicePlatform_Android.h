#pragma once

#if defined(__ANDROID__)

#include <jni.h>
#include "messaging/types/Names.h"

namespace pp::messaging {

/** What a sound file's player and tag reader need of Android; either may answer null. Any thread. */
struct AndroidVoicePlatform {
  /** The JNI environment of the calling thread, attached when it is not yet. */
  JNIEnv* (*jni_env)() = nullptr;
  /** The running activity, a new local reference the caller deletes. */
  jobject (*activity)() = nullptr;
};

/**
 * Gives them, once, at the app's start (the app's code that binds voice to the phone). Until then no sound file plays and no tags are
 * read, as when Android has no environment to give; the first ask then says so in the log. `platform` lasts as long as the
 * process: any thread may be reading it, also while this is called.
 */
void SetAndroidVoicePlatform(const AndroidVoicePlatform& platform);
void SetAndroidVoicePlatform(const AndroidVoicePlatform&& platform) = delete; // a temporary does not last

/** What was given; null when nothing was, or nothing is there. */
JNIEnv* AndroidVoiceJniEnv();
jobject AndroidVoiceActivity();

} // namespace pp::messaging

#endif
