#pragma once

#if defined(__ANDROID__)

#include <jni.h>
#include "media/types/Names.h"

namespace pp::media {

/**
 * Android's JNI environment for the calling thread (attached when it is not yet), as the app's platform layer holds
 * it; null when there is none. For comms' Java glue outside media's devices, through a binding (pp-specs cpp-source-layout CS022: media's
 * device backend gives the rest of comms the platform it needs). Any thread.
 */
JNIEnv* AndroidJniEnv();

/** The running activity, a new local reference the caller deletes; null when there is none. Any thread. */
jobject AndroidActivity();

} // namespace pp::media

#endif
