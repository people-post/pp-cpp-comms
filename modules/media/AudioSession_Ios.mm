#include "media/AudioSessionPlatform.h"

#include <TargetConditionals.h>

#if defined(__APPLE__) && TARGET_OS_IPHONE

#import <AVFoundation/AVFoundation.h>
#import <UIKit/UIKit.h>

#include "media/IosAudioSession.h"

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include "media/types/Names.h"

// Enum cases are not preprocessor macros — do not use #if !defined(...).
// SDK 26+: AllowBluetoothHFP; older SDKs: AllowBluetooth (same bit).
#if !defined(__IPHONE_26_0) || (__IPHONE_OS_VERSION_MAX_ALLOWED < __IPHONE_26_0)
#define AVAudioSessionCategoryOptionAllowBluetoothHFP AVAudioSessionCategoryOptionAllowBluetooth
#endif

// The iOS backend: IosAudioSession's logic on AVFoundation, UIKit's notifications and dispatch queues. Everything that
// decides lives in IosAudioSession.cpp; this file only makes the calls it asks for and tells it what happened.

namespace pp::media {
namespace {

using Port = IosAudioSessionPort;

const char* Utf8(NSString* text) {
  return text ? text.UTF8String : "-";
}

IosPortType PortType(NSString* port) {
  if (port == nil)
    return IosPortType::None;
  if ([port isEqualToString:AVAudioSessionPortBuiltInReceiver])
    return IosPortType::Receiver;
  if ([port isEqualToString:AVAudioSessionPortBuiltInSpeaker])
    return IosPortType::Speaker;
  if ([port isEqualToString:AVAudioSessionPortHeadphones])
    return IosPortType::Headphones;
  if ([port isEqualToString:AVAudioSessionPortBluetoothHFP])
    return IosPortType::BluetoothHfp;
  if ([port isEqualToString:AVAudioSessionPortBluetoothA2DP])
    return IosPortType::BluetoothA2dp;
  if ([port isEqualToString:AVAudioSessionPortBluetoothLE])
    return IosPortType::BluetoothLe;
  if ([port isEqualToString:AVAudioSessionPortUSBAudio])
    return IosPortType::UsbAudio;
  if ([port isEqualToString:AVAudioSessionPortLineOut])
    return IosPortType::LineOut;
  if ([port isEqualToString:AVAudioSessionPortHDMI])
    return IosPortType::Hdmi;
  if ([port isEqualToString:AVAudioSessionPortAirPlay])
    return IosPortType::AirPlay;
  if ([port isEqualToString:AVAudioSessionPortCarAudio])
    return IosPortType::CarAudio;
  if ([port isEqualToString:AVAudioSessionPortBuiltInMic])
    return IosPortType::BuiltInMic;
  if ([port isEqualToString:AVAudioSessionPortHeadsetMic])
    return IosPortType::HeadsetMic;
  return IosPortType::Other;
}

std::string PortText(NSString* port) {
  return std::string(IosAudioSession::PortWord(PortType(port)).view());
}

/** Which microphone of the input port (its selected data source's orientation; never its name). */
const char* DataSourceWord(AVAudioSessionPortDescription* input) {
  NSString* orientation = input.selectedDataSource.orientation;
  if (orientation == nil)
    return "none";
  if ([orientation isEqualToString:AVAudioSessionOrientationBottom])
    return "bottom";
  if ([orientation isEqualToString:AVAudioSessionOrientationFront])
    return "front";
  if ([orientation isEqualToString:AVAudioSessionOrientationBack])
    return "back";
  if ([orientation isEqualToString:AVAudioSessionOrientationTop])
    return "top";
  if ([orientation isEqualToString:AVAudioSessionOrientationLeft])
    return "left";
  if ([orientation isEqualToString:AVAudioSessionOrientationRight])
    return "right";
  return "other";
}

IosRouteChangeReason RouteChangeReason(const AVAudioSessionRouteChangeReason reason) {
  switch (reason) {
    case AVAudioSessionRouteChangeReasonNewDeviceAvailable:
      return IosRouteChangeReason::NewDeviceAvailable;
    case AVAudioSessionRouteChangeReasonOldDeviceUnavailable:
      return IosRouteChangeReason::OldDeviceUnavailable;
    case AVAudioSessionRouteChangeReasonCategoryChange:
      return IosRouteChangeReason::CategoryChange;
    case AVAudioSessionRouteChangeReasonOverride:
      return IosRouteChangeReason::Override;
    case AVAudioSessionRouteChangeReasonWakeFromSleep:
      return IosRouteChangeReason::WakeFromSleep;
    case AVAudioSessionRouteChangeReasonNoSuitableRouteForCategory:
      return IosRouteChangeReason::NoSuitableRouteForCategory;
    case AVAudioSessionRouteChangeReasonRouteConfigurationChange:
      return IosRouteChangeReason::RouteConfigurationChange;
    default:
      return IosRouteChangeReason::Unknown;
  }
}

IosAudioSession::AppState AppStateFromUIKit(const UIApplicationState state) {
  switch (state) {
    case UIApplicationStateActive:
      return IosAudioSession::AppState::Active;
    case UIApplicationStateInactive:
      return IosAudioSession::AppState::Inactive;
    case UIApplicationStateBackground:
      return IosAudioSession::AppState::Background;
  }
  return IosAudioSession::AppState::Unknown;
}

AVAudioSessionCategory CategoryOf(const Port::Category category) {
  return category == Port::Category::Playback ? AVAudioSessionCategoryPlayback : AVAudioSessionCategoryPlayAndRecord;
}

NSString* ModeOf(const Port::Mode mode) {
  return mode == Port::Mode::VoiceChat ? AVAudioSessionModeVoiceChat : AVAudioSessionModeDefault;
}

AVAudioSessionCategoryOptions OptionsOf(const uint32_t options) {
  AVAudioSessionCategoryOptions out = 0;
  if (options & Port::kAllowBluetoothHfp) {
    out |= AVAudioSessionCategoryOptionAllowBluetoothHFP;
  }
  if (options & Port::kAllowBluetoothA2dp) {
    out |= AVAudioSessionCategoryOptionAllowBluetoothA2DP;
  }
  if (options & Port::kDefaultToSpeaker) {
    out |= AVAudioSessionCategoryOptionDefaultToSpeaker;
  }
  if (options & Port::kMixWithOthers) {
    out |= AVAudioSessionCategoryOptionMixWithOthers;
  }
  if (options & Port::kDuckOthers) {
    out |= AVAudioSessionCategoryOptionDuckOthers;
  }
  return out;
}

/** OptionsOf's inverse: the bits the logic sets, read back; any other option is left out. */
uint32_t OptionsFrom(const AVAudioSessionCategoryOptions options) {
  uint32_t out = 0;
  if ((options & AVAudioSessionCategoryOptionAllowBluetoothHFP) != 0) {
    out |= Port::kAllowBluetoothHfp;
  }
  if ((options & AVAudioSessionCategoryOptionAllowBluetoothA2DP) != 0) {
    out |= Port::kAllowBluetoothA2dp;
  }
  if ((options & AVAudioSessionCategoryOptionDefaultToSpeaker) != 0) {
    out |= Port::kDefaultToSpeaker;
  }
  if ((options & AVAudioSessionCategoryOptionMixWithOthers) != 0) {
    out |= Port::kMixWithOthers;
  }
  if ((options & AVAudioSessionCategoryOptionDuckOthers) != 0) {
    out |= Port::kDuckOthers;
  }
  return out;
}

Port::Result ResultOf(const BOOL ok, NSError* error) {
  Port::Result result;
  result.ok = ok;
  result.code = error != nil ? static_cast<long>(error.code) : 0L;
  result.busy = error != nil && error.code == AVAudioSessionErrorCodeIsBusy;
  return result;
}

IosAudioSession& Session();

class AvAudioSessionPort final : public IosAudioSessionPort {
public:
  void InstallObservers() override {
    NSNotificationCenter* center = [NSNotificationCenter defaultCenter];
    [center addObserverForName:AVAudioSessionInterruptionNotification
                        object:nil
                         queue:nil
                    usingBlock:^(NSNotification* note) {
                      const auto type = static_cast<AVAudioSessionInterruptionType>(
                          [note.userInfo[AVAudioSessionInterruptionTypeKey] unsignedIntegerValue]);
                      if (type == AVAudioSessionInterruptionTypeEnded) {
                        Session().OnInterruptionEnded();
                      } else if (type == AVAudioSessionInterruptionTypeBegan) {
                        NSNumber* reason = note.userInfo[AVAudioSessionInterruptionReasonKey];
                        Session().OnInterruptionBegan(reason ? std::optional<unsigned long>(reason.unsignedIntegerValue)
                                                             : std::nullopt);
                      }
                    }];
    [center addObserverForName:AVAudioSessionRouteChangeNotification
                        object:nil
                         queue:nil
                    usingBlock:^(NSNotification* note) {
                      Session().OnRouteChange(RouteChangeReason(static_cast<AVAudioSessionRouteChangeReason>(
                          [note.userInfo[AVAudioSessionRouteChangeReasonKey] unsignedIntegerValue])));
                    }];
    [center addObserverForName:UIApplicationDidBecomeActiveNotification
                        object:nil
                         queue:nil
                    usingBlock:^(NSNotification*) {
                      Session().OnAppState(IosAudioSession::AppState::Active);
                    }];
    [center addObserverForName:UIApplicationWillResignActiveNotification
                        object:nil
                         queue:nil
                    usingBlock:^(NSNotification*) {
                      Session().OnAppState(IosAudioSession::AppState::Inactive);
                    }];
    [center addObserverForName:UIApplicationDidEnterBackgroundNotification
                        object:nil
                         queue:nil
                    usingBlock:^(NSNotification*) {
                      Session().OnAppState(IosAudioSession::AppState::Background);
                    }];
    [center addObserverForName:UIApplicationWillEnterForegroundNotification
                        object:nil
                         queue:nil
                    usingBlock:^(NSNotification*) {
                      Session().OnAppState(IosAudioSession::AppState::Inactive); // DidBecomeActive follows
                    }];
    [center addObserverForName:UIApplicationProtectedDataWillBecomeUnavailable
                        object:nil
                         queue:nil
                    usingBlock:^(NSNotification*) {
                      Session().OnProtectedData(false);
                    }];
    [center addObserverForName:UIApplicationProtectedDataDidBecomeAvailable
                        object:nil
                         queue:nil
                    usingBlock:^(NSNotification*) {
                      Session().OnProtectedData(true);
                    }];
    [center addObserverForName:AVAudioSessionMediaServicesWereResetNotification
                        object:nil
                         queue:nil
                    usingBlock:^(NSNotification*) {
                      Session().OnMediaServicesReset();
                    }];
    dispatch_async(dispatch_get_main_queue(), ^{
      UIApplication* app = [UIApplication sharedApplication];
      Session().OnInitialAppState(AppStateFromUIKit(app.applicationState), app.protectedDataAvailable);
    });
  }

  Result SetCategory(const Category category, const uint32_t options) override {
    NSError* error = nil;
    const BOOL ok = [[AVAudioSession sharedInstance] setCategory:CategoryOf(category)
                                                     withOptions:OptionsOf(options)
                                                           error:&error];
    return ResultOf(ok, error);
  }

  Result SetCategoryWithMode(const Category category, const Mode mode, const uint32_t options) override {
    NSError* error = nil;
    const BOOL ok = [[AVAudioSession sharedInstance] setCategory:CategoryOf(category)
                                                            mode:ModeOf(mode)
                                                         options:OptionsOf(options)
                                                           error:&error];
    return ResultOf(ok, error);
  }

  Result SetMode(const Mode mode) override {
    NSError* error = nil;
    const BOOL ok = [[AVAudioSession sharedInstance] setMode:ModeOf(mode) error:&error];
    return ResultOf(ok, error);
  }

  Result SetPreferredSampleRate(const double hz) override {
    NSError* error = nil;
    const BOOL ok = [[AVAudioSession sharedInstance] setPreferredSampleRate:hz error:&error];
    return ResultOf(ok, error);
  }

  Result SetPreferredIoBufferDuration(const double seconds) override {
    NSError* error = nil;
    const BOOL ok = [[AVAudioSession sharedInstance] setPreferredIOBufferDuration:seconds error:&error];
    return ResultOf(ok, error);
  }

  Result SetActive(const bool active) override {
    NSError* error = nil;
    AVAudioSession* session = [AVAudioSession sharedInstance];
    const BOOL ok = active ? [session setActive:YES error:&error]
                           : [session setActive:NO
                                    withOptions:AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation
                                          error:&error];
    return ResultOf(ok, error);
  }

  Result OverrideOutputToSpeaker(const bool speaker) override {
    NSError* error = nil;
    const BOOL ok = [[AVAudioSession sharedInstance]
        overrideOutputAudioPort:(speaker ? AVAudioSessionPortOverrideSpeaker : AVAudioSessionPortOverrideNone)
                          error:&error];
    return ResultOf(ok, error);
  }

  Settings ReadSettings() override {
    AVAudioSession* session = [AVAudioSession sharedInstance];
    Settings settings;
    if ([session.category isEqualToString:AVAudioSessionCategoryPlayAndRecord]) {
      settings.category = Category::PlayAndRecord;
    } else if ([session.category isEqualToString:AVAudioSessionCategoryPlayback]) {
      settings.category = Category::Playback;
    }
    if ([session.mode isEqualToString:AVAudioSessionModeVoiceChat]) {
      settings.mode = Mode::VoiceChat;
    } else if ([session.mode isEqualToString:AVAudioSessionModeDefault]) {
      settings.mode = Mode::Default;
    }
    settings.options = OptionsFrom(session.categoryOptions);
    return settings;
  }

  bool OtherAudioPlaying() override { return [AVAudioSession sharedInstance].otherAudioPlaying; }
  MicPermission RecordPermission() override { return MicPermissionState(); }

  bool SecondaryAudioShouldBeSilencedHint() override {
    return [AVAudioSession sharedInstance].secondaryAudioShouldBeSilencedHint;
  }

  IosPortType OutputPort() override {
    AVAudioSessionRouteDescription* route = [AVAudioSession sharedInstance].currentRoute;
    return PortType(route.outputs.count > 0 ? route.outputs.firstObject.portType : nil);
  }

  /** Every current output as `Type:Name,…` for the developer log only (the name stays out of metrics). */
  std::string OutputsForLog() override {
    AVAudioSessionRouteDescription* route = [AVAudioSession sharedInstance].currentRoute;
    if (route.outputs.count == 0) {
      return "none";
    }
    std::string text;
    for (AVAudioSessionPortDescription* output in route.outputs) {
      if (!text.empty()) {
        text += ",";
      }
      text += PortText(output.portType) + ":" + Utf8(output.portName);
    }
    return text;
  }

  std::string CategoryForLog() override { return Utf8([AVAudioSession sharedInstance].category); }

  std::string ModeForLog() override { return Utf8([AVAudioSession sharedInstance].mode); }

  unsigned long CategoryOptionsForLog() override {
    return static_cast<unsigned long>([AVAudioSession sharedInstance].categoryOptions);
  }

  std::string RouteDetailsForLog() override {
    AVAudioSession* session = [AVAudioSession sharedInstance];
    NSString* out = @"-";
    if (session.currentRoute.outputs.count > 0) {
      out = session.currentRoute.outputs.firstObject.portType;
    }
    AVAudioSessionPortDescription* input = session.currentRoute.inputs.firstObject;
    return std::string("category=") + Utf8(session.category) + " mode=" + Utf8(session.mode) +
           " options=" + std::to_string(static_cast<unsigned long>(session.categoryOptions)) + " output=" + Utf8(out) +
           " input=" + PortText(input.portType) + " mic=" + DataSourceWord(input) +
           " sr=" + std::to_string(static_cast<long>(session.sampleRate)) +
           " io_ms=" + std::to_string(static_cast<long>(session.IOBufferDuration * 1000.0 + 0.5)) +
           " in_latency_ms=" + std::to_string(static_cast<long>(session.inputLatency * 1000.0 + 0.5)) +
           " other_audio=" + (session.otherAudioPlaying ? "1" : "0");
  }

  void ConsoleLog(const std::string& text) override { NSLog(@"%s", text.c_str()); }

  int64_t UptimeMs() override { return static_cast<int64_t>([NSProcessInfo processInfo].systemUptime * 1000); }

  /**
   * Every resume attempt runs on this one serial queue, so attempts never overlap and the retry chain needs no lock.
   * Nothing ever waits on it (dispatch_async / dispatch_after only).
   */
  void PostResume(std::function<void()> fn) override {
    auto task = std::make_shared<std::function<void()>>(std::move(fn));
    dispatch_async(ResumeQueue(), ^{
      (*task)();
    });
  }

  void PostResumeAfter(const std::chrono::milliseconds delay, std::function<void()> fn) override {
    auto task = std::make_shared<std::function<void()>>(std::move(fn));
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(delay.count()) * NSEC_PER_MSEC), ResumeQueue(),
                   ^{
                     (*task)();
                   });
  }

  void PostAfter(const std::chrono::milliseconds delay, std::function<void()> fn) override {
    auto task = std::make_shared<std::function<void()>>(std::move(fn));
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(delay.count()) * NSEC_PER_MSEC),
                   dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                     (*task)();
                   });
  }

  void PostBackground(std::function<void()> fn) override {
    auto task = std::make_shared<std::function<void()>>(std::move(fn));
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
      (*task)();
    });
  }

private:
  static dispatch_queue_t ResumeQueue() {
    static dispatch_queue_t queue = dispatch_queue_create("pp.audio.resume", DISPATCH_QUEUE_SERIAL);
    return queue;
  }
};

IosAudioSession& Session() {
  static AvAudioSessionPort* port = new AvAudioSessionPort(); // lives for the process, as the session
  static IosAudioSession* session = new IosAudioSession(*port);
  return *session;
}

} // namespace

AudioSessionPlatform& NativeAudioSessionPlatform() {
  return Session();
}

} // namespace pp::media

#endif
