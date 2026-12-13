#include "media/testing/CrossCallLedger.h"
#include "media/AudioSession.h"
#include "media/MediaDeviceArbiter.h"
#include "media/MediaEngine.h"
#include "media/MicEndpoints.h"
#include "media/testing/EmulatedAndroidPhone.h"
#include "media/testing/EmulatedIosPhone.h"

#include <sstream>
#include <thread>

namespace pp::media::media_testing {
namespace {

std::string Join(const std::vector<std::string>& names) {
  std::string out;
  for (const std::string& name : names) {
    out += out.empty() ? "" : ",";
    out += name;
  }
  return out;
}

/** One line for an entry that differs from a fresh process's. */
class Differences {
public:
  void Flag(const char* name, const bool value, const bool fresh) {
    if (value != fresh) {
      out_ << name << "=" << (value ? 1 : 0) << "\n";
    }
  }
  void Holders(const char* name, const std::vector<std::string>& holders) {
    if (!holders.empty()) {
      out_ << name << "=" << Join(holders) << "\n";
    }
  }
  void Text(const char* name, const std::string& text) {
    if (!text.empty()) {
      out_ << name << "=" << text << "\n";
    }
  }
  std::string All() const { return out_.str(); }

private:
  std::ostringstream out_;
};

} // namespace

CrossCallLedger ReadCrossCallLedger(const LedgerSources& sources) {
  CrossCallLedger ledger;
  ledger.interrupted = AudioSession::IsInterrupted();
  ledger.tone_holds = AudioSession::ToneHoldsSession();
  ledger.mic_endpoint_open = AnyMicEndpointOpen();
  if (sources.ios) {
    const IosAudioSession::State state = sources.ios->Session().StateForTest();
    ledger.ios.session_active = state.session_active;
    ledger.ios.voice_active = state.voice_active;
    ledger.ios.voice_playback = state.voice_playback;
    ledger.ios.ring_active = state.ring_active;
    ledger.ios.system_managed = state.system_managed;
    ledger.ios.system_active = state.system_active;
    ledger.ios.speakerphone = state.speakerphone;
    ledger.ios.retry_chain = sources.ios->RetryChainRunning();
  }
  if (sources.android) {
    const AndroidAudioSession::State state = sources.android->Session().StateForTest();
    ledger.android.session_active = state.session_active;
    ledger.android.speakerphone = state.speakerphone;
    ledger.android.focus_lost_for_good = state.focus_lost_for_good;
  }
  if (sources.devices) {
    ledger.mic_holders = sources.devices->Holders(MediaDeviceKind::Mic);
    ledger.speaker_holders = sources.devices->Holders(MediaDeviceKind::Speaker);
    ledger.camera_holders = sources.devices->Holders(MediaDeviceKind::Camera);
    for (const MediaDeviceKind kind : {MediaDeviceKind::Mic, MediaDeviceKind::Speaker, MediaDeviceKind::Camera}) {
      if (std::string stuck = sources.devices->Health(kind).stuck; !stuck.empty()) {
        ledger.stuck += (ledger.stuck.empty() ? "" : "; ") + stuck;
      }
    }
  }
  if (sources.engine) {
    ledger.retirements_running = !sources.engine->WaitForRetiredSessions(std::chrono::milliseconds(0));
  }
  return ledger;
}

CrossCallLedger WaitForFreshLedger(const LedgerSources& sources, const std::chrono::milliseconds budget) {
  const auto deadline = std::chrono::steady_clock::now() + budget;
  for (;;) {
    CrossCallLedger ledger = ReadCrossCallLedger(sources);
    if (ledger == CrossCallLedger{} || std::chrono::steady_clock::now() >= deadline) {
      return ledger;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
}

std::string LedgerDifferences(const CrossCallLedger& ledger) {
  const CrossCallLedger fresh;
  Differences d;
  d.Flag("interrupted", ledger.interrupted, fresh.interrupted);
  d.Flag("tone_holds", ledger.tone_holds, fresh.tone_holds);
  d.Flag("mic_endpoint_open", ledger.mic_endpoint_open, fresh.mic_endpoint_open);
  d.Flag("ios.session_active", ledger.ios.session_active, fresh.ios.session_active);
  d.Flag("ios.voice_active", ledger.ios.voice_active, fresh.ios.voice_active);
  d.Flag("ios.voice_playback", ledger.ios.voice_playback, fresh.ios.voice_playback);
  d.Flag("ios.ring_active", ledger.ios.ring_active, fresh.ios.ring_active);
  d.Flag("ios.system_managed", ledger.ios.system_managed, fresh.ios.system_managed);
  d.Flag("ios.system_active", ledger.ios.system_active, fresh.ios.system_active);
  d.Flag("ios.speakerphone", ledger.ios.speakerphone, fresh.ios.speakerphone);
  d.Flag("ios.retry_chain", ledger.ios.retry_chain, fresh.ios.retry_chain);
  d.Flag("android.session_active", ledger.android.session_active, fresh.android.session_active);
  d.Flag("android.speakerphone", ledger.android.speakerphone, fresh.android.speakerphone);
  d.Flag("android.focus_lost_for_good", ledger.android.focus_lost_for_good, fresh.android.focus_lost_for_good);
  d.Holders("mic_holders", ledger.mic_holders);
  d.Holders("speaker_holders", ledger.speaker_holders);
  d.Holders("camera_holders", ledger.camera_holders);
  d.Text("stuck", ledger.stuck);
  d.Flag("retirements_running", ledger.retirements_running, fresh.retirements_running);
  return d.All();
}

void PrintTo(const CrossCallLedger& ledger, std::ostream* out) {
  const std::string differences = LedgerDifferences(ledger);
  *out << (differences.empty() ? "fresh" : "{\n" + differences + "}");
}

} // namespace pp::media::media_testing
