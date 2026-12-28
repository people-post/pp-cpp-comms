#include "CommsLabAudio.h"

#include "common/Value.h"
#include "common/ValueJson.h"
#include "media/AudioSession.h"
#include "media/HearingMeter.h"
#include "media/MediaDeviceArbiter.h"
#include "media/MediaEngine.h"
#include "media/MicPermission.h"
#include "media/testing/AudioSequence.h"
#include "media/testing/CrossCallLedger.h"
#include "media/testing/EmulatedAndroidPhone.h"
#include "media/testing/EmulatedIosPhone.h"
#include "media/testing/FaultDeviceBackend.h"

#include <set>
#include <utility>
#include <vector>

namespace pp::calls {
namespace {

using pp::common::Object;
using pp::common::Value;
using pp::media::MediaEngine;
namespace mt = pp::media::media_testing;

/** The fault script the process default arbiter's backend reads: it lives as long as the process (the arbiter is a
 *  process static, made after it, so gone before it). */
mt::FaultScript& ProcessScript() {
  static mt::FaultScript script;
  return script;
}

const char* IosTakerWord(const mt::IosTaker taker) {
  switch (taker) {
    case mt::IosTaker::OtherApp:
      return "other_app";
    case mt::IosTaker::PhoneCall:
      return "os_call";
    case mt::IosTaker::Assistant:
      return "assistant";
    case mt::IosTaker::Alarm:
      return "alarm";
    case mt::IosTaker::RouteDisconnected:
      return "route_disconnected";
  }
  return "";
}

const char* AndroidTakerWord(const mt::AndroidTaker taker) {
  switch (taker) {
    case mt::AndroidTaker::OtherApp:
      return "other_app";
    case mt::AndroidTaker::OtherAppForGood:
      return "other_app_for_good";
    case mt::AndroidTaker::PhoneCall:
      return "os_call";
  }
  return "";
}

Value Strings(const std::vector<std::string>& items) {
  std::vector<Value> out;
  out.reserve(items.size());
  for (const std::string& item : items) {
    out.emplace_back(item);
  }
  return pp::common::ArrayValue(std::move(out));
}

/** The command's words after "cmd" (`args`: ["start","no_end"]), or its "action" alone. */
std::set<std::string> Words(const Object& cmd) {
  std::set<std::string> out;
  if (const pp::common::Array* items = cmd.getArray("args")) {
    for (const Value& item : items->elements) {
      if (auto text = pp::common::asString(item)) {
        out.insert(*text);
      }
    }
  }
  if (auto action = cmd.getString("action")) {
    out.insert(*action);
  }
  return out;
}

} // namespace

bool CheckLabAudioOptions(const LabAudioOptions& options, std::string* error) {
  if (options.tone >= static_cast<int>(pp::media::kHearingToneHz.size())) {
    *error = "--tone takes 0.." + std::to_string(pp::media::kHearingToneHz.size() - 1);
    return false;
  }
  if (!options.phone.empty() && options.phone != "ios" && options.phone != "android") {
    *error = "--phone takes ios or android";
    return false;
  }
  if (!options.phone.empty() && options.tone < 0) {
    *error = "--phone needs --tone (the emulated phone moves the tone's devices)";
    return false;
  }
  if (!options.rules.empty()) {
    if (options.phone != "ios") {
      *error = "--rules are the emulated iPhone's (--phone ios)";
      return false;
    }
    if (!mt::ParseIosRules(options.rules, error)) {
      return false;
    }
  }
  return true;
}

struct LabAudio::Phone {
  std::unique_ptr<mt::EmulatedIosPhone> ios;
  std::unique_ptr<mt::EmulatedAndroidPhone> android;
};

LabAudio::LabAudio(LabAudioOptions options, EmitFn emit)
    : options_(std::move(options)), emit_(std::move(emit)), phone_(std::make_unique<Phone>()) {}

LabAudio::~LabAudio() = default;

bool LabAudio::Install(std::string* error) {
  if (!On()) {
    return true;
  }
  mt::FaultScript& script = ProcessScript();
  script.SetMicSignal(mt::Tone(pp::media::kHearingToneHz[static_cast<size_t>(options_.tone)]));
  // An iPhone's backend has the voice-processing unit; others open separate devices.
  const mt::FaultBackendOptions backend{.voice_pair = options_.phone == "ios"};
  if (!pp::media::MediaDeviceArbiter::SetDefaultBackendFactory(
          [&script, backend]() { return std::make_unique<mt::FaultDeviceBackend>(script, backend); })) {
    *error = "the device arbiter already existed";
    return false;
  }
  if (options_.phone == "ios") {
    phone_->ios = std::make_unique<mt::EmulatedIosPhone>(script, *mt::ParseIosRules(options_.rules));
  } else if (options_.phone == "android") {
    phone_->android = std::make_unique<mt::EmulatedAndroidPhone>(script);
  }
  return true;
}

void LabAudio::Attach(MediaEngine& engine) {
  if (On()) {
    engine.SetHearingCheck(true);
  }
}

bool LabAudio::Takes(const std::string& name) {
  static const std::set<std::string> kNames{
      "other_app_audio", "os_call",    "assistant",       "route",       "media_reset", "inactive", "background",
      "foreground",      "revoke_mic", "rewrite_session", "audio_state", "suspend",     "resume"};
  return kNames.contains(name);
}

void LabAudio::Ok(const std::string& name, Object o) const {
  o.set("event", name);
  o.set("ok", true);
  emit_(o);
}

void LabAudio::Fail(const std::string& name, const std::string& error) const {
  Object o;
  o.set("event", name);
  o.set("ok", false);
  o.set("error", error);
  emit_(o);
}

Object LabAudio::Played() const {
  Object o;
  if (On()) {
    const pp::media::HearingMeter::Reading played = ProcessScript().Played();
    o.set("tone", static_cast<int64_t>(played.tone_hz));
    o.set("level", static_cast<double>(played.level));
  }
  return o;
}

void LabAudio::Ledger(MediaEngine* engine) const {
  mt::LedgerSources sources;
  sources.devices = On() ? &pp::media::MediaDeviceArbiter::Default() : nullptr;
  sources.engine = engine;
  sources.ios = phone_->ios.get();
  sources.android = phone_->android.get();
  const mt::CrossCallLedger ledger = mt::ReadCrossCallLedger(sources);
  Object o;
  o.set("interrupted", ledger.interrupted);
  o.set("voip_held", ledger.voip_held);
  o.set("mic_endpoint_open", ledger.mic_endpoint_open);
  Object ios;
  ios.set("session_active", ledger.ios.session_active);
  ios.set("voice_active", ledger.ios.voice_active);
  ios.set("voice_playback", ledger.ios.voice_playback);
  ios.set("ring_active", ledger.ios.ring_active);
  ios.set("system_managed", ledger.ios.system_managed);
  ios.set("system_active", ledger.ios.system_active);
  ios.set("speakerphone", ledger.ios.speakerphone);
  ios.set("retry_chain", ledger.ios.retry_chain);
  o.set("ios", ios);
  Object android;
  android.set("session_active", ledger.android.session_active);
  android.set("speakerphone", ledger.android.speakerphone);
  android.set("focus_lost_for_good", ledger.android.focus_lost_for_good);
  o.set("android", android);
  o.set("mic_holders", Strings(ledger.mic_holders));
  o.set("speaker_holders", Strings(ledger.speaker_holders));
  o.set("camera_holders", Strings(ledger.camera_holders));
  o.set("stuck", ledger.stuck);
  o.set("retirements_running", ledger.retirements_running);
  // A fresh process's ledger (I3); the differences one per entry.
  o.set("fresh", ledger == mt::CrossCallLedger{});
  o.set("differences", mt::LedgerDifferences(ledger));
  if (phone_->ios) {
    const mt::EmulatedIosPhone::Snapshot s = phone_->ios->Read();
    Object phone;
    phone.set("active", s.active);
    phone.set("holder", s.holder ? std::string(IosTakerWord(*s.holder)) : std::string{});
    phone.set("app", std::string(s.app == mt::EmulatedIosPhone::AppState::Active     ? "active"
                                 : s.app == mt::EmulatedIosPhone::AppState::Inactive ? "inactive"
                                                                                     : "background"));
    phone.set("speaker_override", s.speaker_override);
    o.set("phone", phone);
  } else if (phone_->android) {
    const mt::EmulatedAndroidPhone::Snapshot s = phone_->android->Read();
    Object phone;
    phone.set("focus", s.focus);
    phone.set("holder", s.taker ? std::string(AndroidTakerWord(*s.taker)) : std::string{});
    phone.set("app",
              std::string(s.app == mt::EmulatedAndroidPhone::AppState::Foreground ? "foreground" : "background"));
    o.set("phone", phone);
  }
  Ok("audio_state", std::move(o));
}

void LabAudio::Handle(const std::string& name, const Object& cmd, MediaEngine* engine) {
  if (name == "audio_state") {
    Ledger(engine);
    return;
  }
  if (name == "suspend" || name == "resume") {
    Fail(name, "the lab's: SIGSTOP / SIGCONT of this node's pid, sent from outside (a stopped process reads nothing)");
    return;
  }
  mt::EmulatedIosPhone* ios = phone_->ios.get();
  mt::EmulatedAndroidPhone* android = phone_->android.get();
  if (!ios && !android) {
    Fail(name, "no emulated phone (--phone ios|android with --tone N)");
    return;
  }
  const std::set<std::string> words = Words(cmd);
  const bool start = words.contains("start");
  const bool stop = words.contains("stop") || words.contains("end");
  Object o;
  // A take: begins (false when the model refuses it: answered with "taken": false) or ends.
  const auto take = [&](const mt::IosTaker ios_taker, const mt::AndroidTaker android_taker) {
    if (start == stop) {
      Fail(name, "say start or stop");
      return;
    }
    if (start) {
      const bool taken = ios ? ios->TakeBegins(ios_taker) : android->TakeBegins(android_taker);
      o.set("taken", taken);
    } else if (ios) {
      ios->TakeEnds(/*ended=*/!words.contains("no_end"));
    } else {
      android->TakeEnds();
    }
    Ok(name, std::move(o));
  };
  if (name == "other_app_audio") {
    if (words.contains("mixable")) {
      // Mixable media plays beside the call: nothing is taken (the emulator has no ducking).
      o.set("taken", false);
      Ok(name, std::move(o));
      return;
    }
    // Android: an app that keeps the focus for good is named at the start (A2: no gain follows).
    take(mt::IosTaker::OtherApp,
         words.contains("no_end") ? mt::AndroidTaker::OtherAppForGood : mt::AndroidTaker::OtherApp);
  } else if (name == "os_call") {
    take(mt::IosTaker::PhoneCall, mt::AndroidTaker::PhoneCall);
  } else if (name == "assistant") {
    take(mt::IosTaker::Assistant, mt::AndroidTaker::OtherApp); // Android's assistant: a transient focus loss
  } else if (name == "route") {
    const auto set = [&](const bool wired, const bool on) {
      if (ios) {
        wired ? ios->PlugWired(on) : ios->ConnectBluetooth(on);
      } else {
        wired ? android->PlugWired(on) : android->ConnectBluetooth(on);
      }
    };
    if (words.contains("bt_on") || words.contains("bt_off")) {
      set(false, words.contains("bt_on"));
    } else if (words.contains("wired_on") || words.contains("wired_off")) {
      set(true, words.contains("wired_on"));
    } else if (words.contains("speaker") || words.contains("earpiece")) {
      if (!engine) {
        Fail(name, "no engine");
        return;
      }
      // The user's tap, as a product makes it: through the engine.
      engine->RequestAudioRouteChange(
          [on = words.contains("speaker")] { pp::media::AudioSession::SetSpeakerphoneOn(on); });
    } else {
      Fail(name, "say bt_on, bt_off, wired_on, wired_off, speaker or earpiece");
      return;
    }
    Ok(name);
  } else if (name == "media_reset") {
    if (!ios) {
      Fail(name, "iOS only (D4)");
      return;
    }
    ios->ResetMediaServices();
    Ok(name);
  } else if (name == "inactive" || name == "background" || name == "foreground") {
    if (ios) {
      using S = mt::EmulatedIosPhone::AppState;
      ios->SetAppState(name == "inactive" ? S::Inactive : name == "background" ? S::Background : S::Active);
    } else if (name == "inactive") {
      Fail(name, "iOS only");
      return;
    } else {
      using S = mt::EmulatedAndroidPhone::AppState;
      android->SetAppState(name == "background" ? S::Background : S::Foreground);
    }
    Ok(name);
  } else if (name == "revoke_mic") {
    if (!ios) {
      Fail(name, "on Android a revoked permission kills the process: the lab kills the node");
      return;
    }
    // What a process that goes on sees; a real iPhone also ends the app (the lab's kill).
    ios->SetRecordPermission(pp::media::MicPermission::Denied);
    Ok(name);
  } else if (name == "rewrite_session") {
    if (!ios) {
      Fail(name, "iOS only (D8)");
      return;
    }
    using R = mt::IosRewrite;
    if (words.contains("playback")) {
      ios->RewriteSession(R::ToPlayback);
    } else if (words.contains("speaker")) {
      ios->RewriteSession(R::ToSpeaker);
    } else if (words.contains("deactivated")) {
      ios->RewriteSession(R::Deactivated);
    } else if (words.contains("earpiece")) {
      ios->RewriteSession(R::ToEarpiece);
    } else {
      Fail(name, "say playback, speaker, deactivated or earpiece");
      return;
    }
    Ok(name);
  } else {
    Fail(name, "not an OS event");
  }
}

} // namespace pp::calls
