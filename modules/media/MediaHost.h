#pragma once

#include "media/DeviceVitals.h"

#include <functional>
#include <optional>
#include "media/types/Names.h"

namespace pp::media {

/** What the phone's audio has now, read back from the OS (never what was asked for). */
struct HostAudioState {
  /** AudioManager's mode. */
  enum class Mode { Normal, Ringtone, InCall, InCommunication, Other };
  Mode mode = Mode::Normal;
  /** Another app's audio plays (Android: AudioManager.isMusicActive(), or a playback configuration not the app's). */
  bool other_audio_playing = false;
  /**
   * Where a call is heard now: the communication device (API 31+). Before 31, inferred, in this order: speakerphone on
   * → Speaker; Bluetooth SCO on → Bluetooth; a wired or USB headset among the outputs → Wired; in communication mode
   * with a built-in earpiece → Earpiece. Unknown when the host cannot tell. The engine mends only earpiece against
   * speaker (a headset is never fought), so an inferred headset is safe.
   */
  enum class Output { Unknown, Earpiece, Speaker, Wired, Bluetooth, Other };
  Output output = Output::Unknown;
};

/**
 * What media asks of the app that hosts it (the host contract). Media reaches the OS itself (SDL's devices, the
 * platform codecs, iOS's AVAudioSession, Android SDK calls through SDL's activity) but never the app's own code. Where
 * the OS work lives in the app — Android: the activity owns AudioManager's call mode, communication device and audio
 * focus, and the battery / thermal readers — media asks through these ports, and the app tells it what happened through
 * AudioSession's Notify*Host* entry points.
 *
 * Set once at startup (the app's main), before any call. An unset port answers as a host that cannot be asked yet: a
 * call to make reports "not done", a question has no answer. Platforms that ask nothing leave it empty. Ports may be
 * called from any thread (the engine's capture thread, the ringback's, the UI thread, the host's main thread); they
 * must not call back into AudioSession.
 */
struct MediaHost {
  /** The phone's call audio mode on / off (Android: MODE_IN_COMMUNICATION, the call's audio focus). False: not done. */
  std::function<bool(bool active)> set_call_audio_mode;
  /** The live call's speakerphone on / off (Android: its communication device). False: not done. */
  std::function<bool(bool on)> set_speakerphone;
  /** Whether the phone has an earpiece apart from the loudspeaker (most tablets do not). Nothing: cannot tell yet. */
  std::function<std::optional<bool>()> has_earpiece_route;
  /** Ask for the call's audio focus again after losing it for good: whether it was granted. Nothing: could not ask. */
  std::function<std::optional<bool>()> retake_call_audio_focus;
  /** The device's power and heat: low_power, thermal, battery_pct and charging (cpu_s is media's). Nothing: unknown. */
  std::function<std::optional<DeviceVitals>()> read_device_vitals;
  /**
   * The phone's audio as the OS has it now (the call's reconciliation reads it once a second, AR006): the mode (a
   * phone call is MODE_IN_CALL) and whether other audio plays. Nothing: cannot tell — the call then mends only on the
   * OS's notices, as before.
   */
  std::function<std::optional<HostAudioState>()> read_audio_state;
};

/** Replaces the host's ports (the app, once at startup; tests). */
void SetMediaHost(MediaHost host);
/** The host's ports, as last set (empty ports before). Any thread. */
MediaHost CurrentMediaHost();

} // namespace pp::media
