#pragma once
// An emulated Android phone's audio system for the audio-resilience tests (B4, AR002): AndroidAudioSession — the same
// logic the Android backend runs — over a model of the phone. Media reaches Android's AudioManager through the host
// (MediaHost: the app's activity owns the call's mode, communication device and audio focus), so the model plays the
// host and AudioManager together: what each port call does to the phone, the focus changes it posts to the host's
// main looper (AudioSession::NotifyHostCallAudioFocus), and what the recording streams (the fault backend's, B3) do
// meanwhile. The rules of DESIGN's Android table are modelled with a switch per variant, apart from A5 (which API the
// route takes is the host's code, not media's: here a route asked is the route in effect, a headset winning over the
// earpiece). Headless: nothing here touches an OS device.

#include "media/AndroidAudioSession.h"
#include "media/testing/FaultDeviceBackend.h"
#include "media/testing/TimedLane.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace pp::media::media_testing {

/** Who takes the audio focus from the call. */
enum class AndroidTaker {
  /** Another app's media or call, for a while (A1: AUDIOFOCUS_LOSS_TRANSIENT). */
  OtherApp,
  /** Another app, for good (A2: AUDIOFOCUS_LOSS; no gain follows). */
  OtherAppForGood,
  /** A phone call: the focus, the mode, and the mic and speaker while it lasts. */
  PhoneCall,
};

/** A1: the gain when a transient take ends. */
enum class AndroidGain { Comes, Never };

/** A3: what a focus request answers. */
enum class AndroidFocusAnswer {
  Granted,
  /** AUDIOFOCUS_REQUEST_DELAYED: a gain follows after `focus_delay`, when nobody else holds the focus. */
  Delayed,
  Refused,
};

/** A9: the mic in the background without a microphone foreground service. */
enum class AndroidBackgroundMic {
  /** Reads give exact zeros (API 28+: background apps get no input). */
  Zeros,
  /** Opens fail and open streams error. */
  Fails,
};

/** A2/A3: AudioManager's AUDIOFOCUS_* values the model posts. */
inline constexpr int kAndroidFocusGain = 1;
inline constexpr int kAndroidFocusLoss = -1;
inline constexpr int kAndroidFocusLossTransient = -2;

/** The rules' variants (DESIGN § The emulator's rules, the Android table). The defaults are the common phone. */
struct AndroidRules {
  /** Most tablets have no earpiece. */
  bool earpiece = true;
  /** A1. */
  AndroidGain gain = AndroidGain::Comes;
  std::chrono::milliseconds gain_delay{100};
  /** A3. */
  AndroidFocusAnswer focus = AndroidFocusAnswer::Granted;
  std::chrono::milliseconds focus_delay{500};
  /** A3 for every request after the phone's first (the focus asked again); nullopt: as `focus`. */
  std::optional<AndroidFocusAnswer> refocus;
  /** A4: a route change (a headset, the communication device or speakerphone changed) does this to an open recording
   *  stream; nullopt: it survives. */
  std::optional<StreamDeath> route_change_kills = StreamDeath::Error;
  /** A7: re-pushing the route already in effect kills an open recording stream this way; nullopt: it does not. */
  std::optional<StreamDeath> repush_kills = StreamDeath::Error;
  /** A8: a mode change gives an open recording stream zeros until reopened; nullopt: it does not. */
  std::optional<StreamDeath> mode_change_kills = StreamDeath::Zeros;
  /** A9: the app started its microphone foreground service while in front (false: refused, or never started). */
  bool mic_foreground_service = true;
  AndroidBackgroundMic background_mic = AndroidBackgroundMic::Zeros;
  /** The host reads the phone's audio back (MediaHost::read_audio_state); false: a host that cannot tell. */
  bool host_reads_audio_state = true;
};

class EmulatedAndroidPhone final : public AndroidAudioSessionPort {
public:
  enum class Mode { Normal, InCommunication, InCall };
  enum class Output { Earpiece, Speaker, Wired, Bluetooth };
  enum class AppState { Foreground, Background };

  /** What the model holds now (tests read it). */
  struct Snapshot {
    Mode mode = Mode::Normal;
    /** The app holds the audio focus. */
    bool focus = false;
    /** Who took it, while someone has. */
    std::optional<AndroidTaker> taker;
    /** The host's last set_speakerphone. */
    bool speaker_asked = false;
    /** SDL's capture hints: the communications role (false: media, or cleared). */
    bool communications_hints = false;
    Output output = Output::Earpiece;
    AppState app = AppState::Foreground;
    bool wired = false;
    bool bluetooth = false;
    int focus_requests = 0;
    int route_pushes = 0;
    int mode_sets = 0;
  };

  /** A phone whose devices are `script`'s (FaultDeviceBackend); its session is AudioSession's, and its host the
   *  process's MediaHost, until destroyed. */
  explicit EmulatedAndroidPhone(FaultScript& script, AndroidRules rules = {});
  ~EmulatedAndroidPhone() override;
  EmulatedAndroidPhone(const EmulatedAndroidPhone&) = delete;
  EmulatedAndroidPhone& operator=(const EmulatedAndroidPhone&) = delete;

  AndroidAudioSession& Session() { return *session_; }
  Snapshot Read() const;
  /** Until nothing posted to the host's looper is due within 500 ms (false: not within `within`). */
  bool Settle(std::chrono::milliseconds within = std::chrono::milliseconds(2000));

  // The phone's events. Each changes the model at once; the focus changes follow on the host's looper.

  /** A1 / A2 / a phone call: `taker` takes the focus. False when there is nothing to take (the call has no focus). */
  bool TakeBegins(AndroidTaker taker);
  /** The take is over: a transient one gives the focus back (A1's gain), a phone call too; one for good does not. */
  void TakeEnds();
  /** The app goes to the background or comes to the front; the front calls the host's onResume
   *  (AudioSession::NotifyHostResumed). A9 in the background. */
  void SetAppState(AppState state);
  /** A headset comes (true) or goes: a route change (A4). */
  void PlugWired(bool plugged);
  void ConnectBluetooth(bool connected);
  /** A6: another app (or the OS) sets the mode to normal. */
  void OtherSetsModeNormal();
  /** A5 / A6: another app (or the OS) clears the communication device; the speaker the call asked for is gone. */
  void OtherClearsRoute();

  // AndroidAudioSessionPort.
  MediaHost Host() override;
  void SetCaptureHints(bool communications) override;
  bool AnyMicEndpointOpen() override;
  /** Given: the phone in these tests has the permission. */
  MicPermission RecordPermission() override { return MicPermission::Granted; }

private:
  struct Model;

  bool SetCallAudioMode(bool active);
  bool SetSpeakerphone(bool on);
  std::optional<bool> RetakeFocus();
  std::optional<HostAudioState> ReadAudioState();
  /** Under mu_: a focus request; posts the delayed grant. True when granted now. */
  bool RequestFocusLocked();
  /** Under mu_: a focus change to the host's looper. */
  void PostFocusLocked(int focus_change, std::chrono::milliseconds delay = std::chrono::milliseconds(0));
  /** Under mu_: the output now (a headset wins over the communication device asked). */
  Output OutputLocked() const;
  /** Under mu_: the output may have changed: an open recording stream dies as A4 says. */
  void RouteChangedLocked(Output before);
  void BackgroundMicLocked(bool background);

  FaultScript& script_;
  const AndroidRules rules_;
  mutable std::mutex mu_;
  std::unique_ptr<Model> model_;
  std::unique_ptr<TimedLane> looper_;
  /** Last: destroyed first. */
  std::unique_ptr<AndroidAudioSession> session_;
};

} // namespace pp::media::media_testing
