#pragma once
// The cross-call state ledger (audio-resilience B2): everything that can outlive a call (DESIGN § Cross-call state),
// read at once. I3 (clean slate): after a hang-up, once the engine's retirements are done, it equals what a fresh
// process reads — CrossCallLedger{}.
//
// Left out: counters and times (the sessions' generations only grow; the last route change is a time its readers judge
// by age), Android's last pushed route (read only while the session stays active: a session's first output step always
// routes, SpeakerRouteOnOutputStep) and Android's stuck audio rebuild (its SDL backend's, outside these tests).

#include <chrono>
#include <ostream>
#include <string>
#include <vector>

namespace pp::media {
class MediaDeviceArbiter;
class MediaEngine;
} // namespace pp::media

namespace pp::media::media_testing {

class EmulatedAndroidPhone;
class EmulatedIosPhone;

struct CrossCallLedger {
  // AudioSession, process-wide.
  bool interrupted = false;
  /** Someone holds the live session (AudioSession::VoipHolders). */
  bool voip_held = false;
  bool mic_endpoint_open = false;

  // The iOS session (an emulated iPhone's), when there is one.
  struct Ios {
    bool session_active = false;
    bool voice_active = false;
    bool voice_playback = false;
    bool ring_active = false;
    bool system_managed = false;
    bool system_active = false;
    bool speakerphone = false;
    bool retry_chain = false;
    bool operator==(const Ios&) const = default;
  } ios;

  // The Android session (an emulated Android phone's), when there is one.
  struct Android {
    bool session_active = false;
    bool speakerphone = false;
    bool focus_lost_for_good = false;
    bool operator==(const Android&) const = default;
  } android;

  // The device arbiter: who holds what, and a device thread stuck on something.
  std::vector<std::string> mic_holders;
  std::vector<std::string> speaker_holders;
  std::vector<std::string> camera_holders;
  std::string stuck;

  // The engine: a retired session still cleaning up.
  bool retirements_running = false;

  bool operator==(const CrossCallLedger&) const = default;
};

/** Where the ledger reads from; each source may be missing (its entries keep a fresh process's values). */
struct LedgerSources {
  const MediaDeviceArbiter* devices = nullptr;
  MediaEngine* engine = nullptr;
  EmulatedIosPhone* ios = nullptr;
  EmulatedAndroidPhone* android = nullptr;
};

CrossCallLedger ReadCrossCallLedger(const LedgerSources& sources);

/** Until the ledger equals a fresh process's, at most `budget`; returns the last read. */
CrossCallLedger WaitForFreshLedger(const LedgerSources& sources, std::chrono::milliseconds budget);

/** Only the entries that differ from a fresh process's, one per line ("" when none). */
std::string LedgerDifferences(const CrossCallLedger& ledger);

void PrintTo(const CrossCallLedger& ledger, std::ostream* out);

} // namespace pp::media::media_testing
