#pragma once

#include <jni.h>

#include "messaging/types/Names.h"

namespace pp::messaging {

/**
 * Android: binds the app's audio-file player class's two native callbacks to this library — the class the system
 * player (CreateSystemAudioFilePlayer) reports through:
 *   static native void nativeAudioFileProgress(long token, int positionMs, int durationMs);
 *   static native void nativeAudioFileEnded(long token, boolean finished);
 * This library names no app's class: the app calls this once, before a voice message plays, with its own (e.g. from
 * its main, on a thread attached to the VM: `env->FindClass("<its package>/<its player class>")`). True when both
 * are bound; false (and a pending Java exception cleared) when the class lacks either.
 */
bool RegisterAudioFilePlayerNatives(JNIEnv* env, jclass player_class);

} // namespace pp::messaging
