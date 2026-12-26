#pragma once

#if defined(__ANDROID__)

#include "voice_binding/types/Names.h"

namespace pp::voice_binding {

/** Gives messaging's sound files the JNI environment and the activity, media's. Once, at the app's start. */
void BindAndroidVoice();

} // namespace pp::voice_binding

#endif
