#include "media/testing/AudioSequence.h"
#include "media/AudioOwner.h"
#include "media/AudioSession.h"
#include "media/HearingMeter.h"
#include "media/MediaDeviceArbiter.h"
#include "media/MediaEngine.h"
#include "media/testing/CrossCallLedger.h"
#include "media/testing/PhoneCallRig.h"

#include <algorithm>
#include <array>
#include <future>
#include <random>
#include <sstream>
#include <thread>
#include <utility>

namespace pp::media::media_testing {
namespace {

using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;
using AppState = EmulatedIosPhone::AppState;

// --- Words ------------------------------------------------------------------------------------------------------------

template <typename E>
struct Word {
  E value;
  const char* word;
};

constexpr std::array<Word<IosTaker>, 5> kTakers{{{IosTaker::OtherApp, "other_app"},
                                                 {IosTaker::PhoneCall, "phone_call"},
                                                 {IosTaker::Assistant, "assistant"},
                                                 {IosTaker::Alarm, "alarm"},
                                                 {IosTaker::RouteDisconnected, "route_disconnected"}}};
constexpr std::array<Word<AppState>, 3> kAppStates{
    {{AppState::Active, "active"}, {AppState::Inactive, "inactive"}, {AppState::Background, "background"}}};
constexpr std::array<Word<IosRewrite>, 4> kRewrites{{{IosRewrite::ToPlayback, "playback"},
                                                     {IosRewrite::ToSpeaker, "speaker"},
                                                     {IosRewrite::Deactivated, "deactivated"},
                                                     {IosRewrite::ToEarpiece, "earpiece"}}};
constexpr std::array<Word<IosEnd>, 3> kEnds{
    {{IosEnd::Ended, "ended"}, {IosEnd::Late, "late"}, {IosEnd::Never, "never"}}};
constexpr std::array<Word<IosBackgroundMic>, 3> kBackgroundMics{
    {{IosBackgroundMic::Fails, "fails"}, {IosBackgroundMic::Silent, "silent"}, {IosBackgroundMic::Works, "works"}}};
constexpr std::array<Word<IosReturn>, 4> kReturns{{{IosReturn::EndedOnReturn, "ended_on_return"},
                                                   {IosReturn::Nothing, "nothing"},
                                                   {IosReturn::SilentlyOurs, "silently_ours"},
                                                   {IosReturn::EndedInBackground, "ended_in_background"}}};
constexpr std::array<Word<IosPriorityRefusal>, 3> kPriorities{{{IosPriorityRefusal::WhileUp, "while_up"},
                                                               {IosPriorityRefusal::AfterEnd, "after_end"},
                                                               {IosPriorityRefusal::WhileMixableActive, "while_ring"}}};
constexpr std::array<Word<IosRouteMic>, 4> kRouteMics{{{IosRouteMic::Works, "works"},
                                                       {IosRouteMic::Zeros, "zeros"},
                                                       {IosRouteMic::NearSilence, "near_silence"},
                                                       {IosRouteMic::NoFrames, "no_frames"}}};
constexpr std::array<Word<IosStartInactive>, 2> kStartInactive{
    {{IosStartInactive::NothingFlows, "nothing_flows"}, {IosStartInactive::Reports, "reports"}}};
constexpr std::array<Word<IosReleaseBusy>, 3> kReleaseBusy{
    {{IosReleaseBusy::Neither, "neither"}, {IosReleaseBusy::Refuses, "refuses"}, {IosReleaseBusy::Delays, "delays"}}};

template <typename E, size_t N>
const char* WordOf(const std::array<Word<E>, N>& words, const E value) {
  for (const auto& w : words) {
    if (w.value == value) {
      return w.word;
    }
  }
  return "?";
}

template <typename E, size_t N>
std::optional<E> ValueOf(const std::array<Word<E>, N>& words, const std::string& word) {
  for (const auto& w : words) {
    if (word == w.word) {
      return w.value;
    }
  }
  return std::nullopt;
}

std::vector<std::string> Split(const std::string& text, const char by) {
  std::vector<std::string> out;
  std::string item;
  std::istringstream in(text);
  while (std::getline(in, item, by)) {
    if (!item.empty()) {
      out.push_back(item);
    }
  }
  return out;
}

std::pair<std::string, std::string> KeyValue(const std::string& item, const char by) {
  const auto at = item.find(by);
  return at == std::string::npos ? std::pair{item, std::string{}} : std::pair{item.substr(0, at), item.substr(at + 1)};
}

bool Fail(std::string* error, const std::string& text) {
  if (error) {
    *error = text;
  }
  return false;
}

/** On and off as the text writes them. */
std::optional<int> OnOff(const std::string& word) {
  if (word == "on" || word == "in" || word.empty()) {
    return 1;
  }
  if (word == "off" || word == "out") {
    return 0;
  }
  return std::nullopt;
}

std::optional<SequenceStep> ParseStep(const std::string& text) {
  const auto [name, arg] = KeyValue(text, ':');
  using K = SequenceStepKind;
  auto plain = [&](const K kind) -> std::optional<SequenceStep> {
    return arg.empty() ? std::optional<SequenceStep>(SequenceStep{kind, 0}) : std::nullopt;
  };
  auto switched = [&](const K kind) -> std::optional<SequenceStep> {
    const auto on = OnOff(arg);
    return on ? std::optional<SequenceStep>(SequenceStep{kind, *on}) : std::nullopt;
  };
  auto worded = [](const K kind, const auto value) -> std::optional<SequenceStep> {
    return value ? std::optional<SequenceStep>(SequenceStep{kind, static_cast<int>(*value)}) : std::nullopt;
  };
  if (name == "call") {
    return plain(K::Call);
  }
  if (name == "hangup") {
    return plain(K::HangUp);
  }
  if (name == "reopen") {
    return plain(K::Reopen);
  }
  if (name == "speaker") {
    return switched(K::Speaker);
  }
  if (name == "take") {
    return worded(K::Take, ValueOf(kTakers, arg));
  }
  if (name == "take_ends") {
    if (arg.empty() || arg == "no_ended") {
      return SequenceStep{K::TakeEnds, arg.empty() ? 0 : 1};
    }
    return std::nullopt;
  }
  if (name == "app") {
    return worded(K::App, ValueOf(kAppStates, arg));
  }
  if (name == "wired") {
    return switched(K::Wired);
  }
  if (name == "bt") {
    return switched(K::Bluetooth);
  }
  if (name == "media_reset") {
    return plain(K::MediaReset);
  }
  if (name == "rewrite") {
    return worded(K::Rewrite, ValueOf(kRewrites, arg));
  }
  if (name == "system_call") {
    if (arg == "told" || arg == "untold") {
      return SequenceStep{K::SystemCall, arg == "told" ? 1 : 0};
    }
    return std::nullopt;
  }
  if (name == "system_call_ends") {
    return plain(K::SystemCallEnds);
  }
  if (name == "wait") {
    return plain(K::Wait);
  }
  return std::nullopt;
}

// --- The draw -------------------------------------------------------------------------------------------------------

class Draw {
public:
  explicit Draw(const uint64_t seed) : rng_(seed) {}

  int Below(const int n) { return static_cast<int>(rng_() % static_cast<uint64_t>(n)); }
  bool Chance(const int percent) { return Below(100) < percent; }
  template <typename E, size_t N>
  E Pick(const std::array<Word<E>, N>& words) {
    return words[static_cast<size_t>(Below(static_cast<int>(N)))].value;
  }
  /** An index of `weights`, drawn by weight. */
  size_t Weighted(const std::vector<int>& weights) {
    int total = 0;
    for (const int w : weights) {
      total += w;
    }
    int at = Below(std::max(total, 1));
    for (size_t i = 0; i < weights.size(); ++i) {
      if (at < weights[i]) {
        return i;
      }
      at -= weights[i];
    }
    return 0;
  }

private:
  std::mt19937_64 rng_;
};

/** Where the drawn sequence has the call (the generator's guess: a run may find the model refused a take). */
struct Where {
  bool in_call = false;
  bool take = false;
  bool system_call = false;
  AppState app = AppState::Active;
  bool wired = false;
  bool bluetooth = false;
  bool speaker = false;
};

void Apply(Where& where, const SequenceStep& step) {
  using K = SequenceStepKind;
  switch (step.kind) {
    case K::Call:
      where.in_call = true;
      break;
    case K::HangUp:
      where.in_call = false;
      where.speaker = false;
      break;
    case K::Speaker:
      where.speaker = step.arg != 0;
      break;
    case K::Take:
      where.take = static_cast<IosTaker>(step.arg) != IosTaker::RouteDisconnected; // that one leaves nobody holding
      break;
    case K::TakeEnds:
      where.take = false;
      break;
    case K::App:
      where.app = static_cast<AppState>(step.arg);
      break;
    case K::Wired:
      where.wired = step.arg != 0;
      break;
    case K::Bluetooth:
      where.bluetooth = step.arg != 0;
      break;
    case K::SystemCall:
      where.system_call = true;
      break;
    case K::SystemCallEnds:
      where.system_call = false;
      break;
    case K::Reopen:
    case K::MediaReset:
    case K::Rewrite:
    case K::Wait:
      break;
  }
}

/** The next step, or two: another app's media takes the audio only from the front, so the app goes to the background
 *  first (R3: the user switched to that app). */
std::vector<SequenceStep> DrawSteps(Draw& draw, const Where& where) {
  using K = SequenceStepKind;
  struct Choice {
    K kind;
    int weight;
  };
  // D1–D2, D5 and D8 most (DESIGN § B6); the call's own moments as often as it takes to reach M4–M7.
  const std::vector<Choice> choices{
      {K::Call, where.in_call ? 0 : 6},
      {K::HangUp, where.in_call ? 2 : 0},
      {K::Reopen, where.in_call ? 1 : 0},
      {K::Speaker, where.in_call ? 1 : 0},
      {K::Take, where.take ? 0 : 5},
      {K::TakeEnds, where.take ? 6 : 0},
      {K::App, 4},
      {K::Wired, 1},
      {K::Bluetooth, 1},
      {K::MediaReset, 1},
      {K::Rewrite, 3},
      {K::SystemCall, where.system_call ? 0 : 1},
      {K::SystemCallEnds, where.system_call ? 4 : 0},
      {K::Wait, 1},
  };
  std::vector<int> weights;
  for (const Choice& c : choices) {
    weights.push_back(c.weight);
  }
  const K kind = choices[draw.Weighted(weights)].kind;
  switch (kind) {
    case K::Speaker:
      return {{kind, where.speaker ? 0 : 1}};
    case K::Take: {
      const IosTaker taker = draw.Pick(kTakers);
      if (taker == IosTaker::OtherApp && where.app == AppState::Active) {
        return {{K::App, static_cast<int>(AppState::Background)}, {kind, static_cast<int>(taker)}};
      }
      return {{kind, static_cast<int>(taker)}};
    }
    case K::TakeEnds:
      return {{kind, draw.Chance(25) ? 1 : 0}};
    case K::App: {
      // Another state than the one it is in: mostly the background and back.
      AppState next = where.app == AppState::Active ? (draw.Chance(70) ? AppState::Background : AppState::Inactive)
                                                    : (draw.Chance(80) ? AppState::Active : AppState::Background);
      if (next == where.app) {
        next = AppState::Active;
      }
      return {{kind, static_cast<int>(next)}};
    }
    case K::Wired:
      return {{kind, where.wired ? 0 : 1}};
    case K::Bluetooth:
      return {{kind, where.bluetooth ? 0 : 1}};
    case K::Rewrite:
      return {{kind, static_cast<int>(draw.Pick(kRewrites))}};
    case K::SystemCall:
      return {{kind, draw.Chance(50) ? 1 : 0}};
    default:
      return {{kind, 0}};
  }
}

IosRules DrawRules(Draw& draw) {
  IosRules rules;
  // Each rule keeps the documented (or emulator's default) behaviour half the time or more, so a sequence plays a few
  // variants at once rather than all.
  if (draw.Chance(50)) {
    rules.end = draw.Pick(kEnds);
  }
  if (draw.Chance(50)) {
    rules.background_mic = draw.Pick(kBackgroundMics);
  }
  if (draw.Chance(50)) {
    rules.on_return = draw.Pick(kReturns);
  }
  if (draw.Chance(30)) {
    rules.priority = draw.Chance(50) ? IosPriorityRefusal::AfterEnd : IosPriorityRefusal::WhileMixableActive;
  }
  rules.system_call_disturbs_active = draw.Chance(30);
  if (draw.Chance(25)) {
    rules.route_mic = draw.Pick(kRouteMics);
  }
  if (draw.Chance(20)) {
    rules.deactivate_delay = milliseconds(1110);
    rules.release_busy = draw.Pick(kReleaseBusy);
  }
  rules.reads_wait_for_set_active = !draw.Chance(20);
  rules.external_input_gates = draw.Chance(20);
  return rules;
}

// --- The run --------------------------------------------------------------------------------------------------------

int64_t MsSince(const Clock::time_point from) {
  return std::chrono::duration_cast<milliseconds>(Clock::now() - from).count();
}

int64_t TimeUntil(const std::function<bool()>& done, const milliseconds budget) {
  const auto from = Clock::now();
  for (;;) {
    if (done()) {
      return MsSince(from);
    }
    if (Clock::now() - from >= budget) {
      return -1;
    }
    std::this_thread::sleep_for(milliseconds(10));
  }
}

/** I2's read-out (CallMatrix's): the OS has the session, or the engine says the mic is missing or gives nothing. */
bool EngineSaysSo(const MediaEngineHealth& health) {
  return AudioSession::IsInterrupted() || health.capture_lost || !health.capture_available ||
         health.mic_missing_ms > 0 || health.mic_silent_ms > 0 || health.session_taken_ms > 0;
}

std::string Hostages(const MediaDeviceArbiter& devices) {
  std::string out;
  for (const MediaDeviceKind kind : {MediaDeviceKind::Mic, MediaDeviceKind::Speaker}) {
    const MediaDeviceHealth health = devices.Health(kind);
    for (const std::string& holder : health.holders) {
      out += std::string(MediaDeviceKindName(kind)) + " held by " + holder + "; ";
    }
    if (!health.stuck.empty()) {
      out += std::string(MediaDeviceKindName(kind)) + " stuck: " + health.stuck + "; ";
    }
  }
  return out;
}

/** The step takes the call's audio when it lands on a live call (I2 applies): a take, a rewrite that stops the units. */
bool TakesAudio(const SequenceStep& step) {
  return step.kind == SequenceStepKind::Take ||
         (step.kind == SequenceStepKind::Rewrite && (step.arg == static_cast<int>(IosRewrite::ToPlayback) ||
                                                     step.arg == static_cast<int>(IosRewrite::Deactivated)));
}

class SequenceRun {
public:
  SequenceRun(const Sequence& sequence, const SequenceBudgets& budgets)
      : sequence_(sequence),
        budgets_(budgets),
        phone_(script_, sequence.rules),
        rig_(script_, FaultBackendOptions{sequence.voice_pair}) {
    ledger_ = LedgerSources{&rig_.Devices(), &rig_.Phone(), &phone_, nullptr};
  }

  ~SequenceRun() {
    if (told_system_call_) {
      AudioOwner::Instance().NoteSystemCallEnded();
    }
  }

  SequenceRun(const SequenceRun&) = delete;
  SequenceRun& operator=(const SequenceRun&) = delete;

  SequenceOutcome Run() {
    const auto from = Clock::now();
    for (size_t i = 0; i < sequence_.steps.size() && !out_.failure; ++i) {
      step_ = i;
      RunStep(sequence_.steps[i]);
    }
    if (!out_.failure && in_call_) {
      step_ = sequence_.steps.size();
      Log("(end) hangup");
      HangUp();
    }
    out_.elapsed_ms = MsSince(from);
    return std::move(out_);
  }

private:
  void Log(const std::string& line) { out_.log.push_back("#" + std::to_string(step_) + " " + line); }

  void Red(const std::string& invariant, const std::string& detail) {
    if (!out_.failure) {
      out_.failure = SequenceFailure{invariant, step_, detail};
      Log("RED " + invariant + ": " + detail);
    }
  }

  std::string Heard() {
    return "phone hears far=" + std::to_string(rig_.PhoneHearsFar()) +
           " far hears phone=" + std::to_string(rig_.FarHearsPhone()) +
           " interrupted=" + std::to_string(AudioSession::IsInterrupted()) +
           " take=" + std::to_string(phone_.Read().holder.has_value()) +
           " active=" + std::to_string(phone_.Read().active);
  }

  /** The engine's health within the control budget (I5), as CallMatrix reads it. */
  std::optional<MediaEngineHealth> Health() {
    if (health_read_.valid() && health_read_.wait_for(milliseconds(0)) != std::future_status::ready) {
      return std::nullopt;
    }
    health_read_ = std::async(std::launch::async, [this] { return rig_.Phone().HealthSnapshot(); });
    if (health_read_.wait_for(budgets_.control) != std::future_status::ready) {
      Red("I5", "the engine's health read blocked for more than " + std::to_string(budgets_.control.count()) + " ms");
      return std::nullopt;
    }
    return health_read_.get();
  }

  /** Nothing outside the app holds the call's audio: the call must be heard both ways (I1). */
  bool Clear() const {
    const EmulatedIosPhone::Snapshot s = phone_.Read();
    return in_call_ && !s.holder && !system_call_ && s.app == AppState::Active;
  }

  /** I1's budget after a step that may have disturbed the call: the rules' own delays on top. */
  milliseconds RecoverBudget() const {
    milliseconds budget = budgets_.recover + sequence_.rules.deactivate_delay;
    if (sequence_.rules.end == IosEnd::Late) {
      budget += sequence_.rules.end_late;
    }
    if (sequence_.rules.priority != IosPriorityRefusal::WhileUp) {
      budget += sequence_.rules.priority_after_end;
    }
    return budget;
  }

  void RunStep(const SequenceStep& step) {
    using K = SequenceStepKind;
    const auto from = Clock::now();
    const bool heard_before = in_call_ && rig_.PhoneHearsFar() && rig_.FarHearsPhone();
    bool applied = true;
    switch (step.kind) {
      case K::Call:
        if (in_call_) {
          applied = false;
          break;
        }
        Start();
        break;
      case K::HangUp:
        if (!in_call_) {
          applied = false;
          break;
        }
        HangUp();
        break;
      case K::Reopen:
        if (!in_call_) {
          applied = false;
          break;
        }
        rig_.Phone().RequestAudioDeviceReopen();
        break;
      case K::Speaker:
        rig_.Phone().RequestAudioRouteChange([on = step.arg != 0] { AudioSession::SetSpeakerphoneOn(on); });
        break;
      case K::Take:
        applied = phone_.TakeBegins(static_cast<IosTaker>(step.arg));
        break;
      case K::TakeEnds:
        applied = phone_.Read().holder.has_value();
        phone_.TakeEnds(/*ended=*/step.arg == 0);
        break;
      case K::App:
        phone_.SetAppState(static_cast<AppState>(step.arg));
        break;
      case K::Wired:
        phone_.PlugWired(step.arg != 0);
        break;
      case K::Bluetooth:
        phone_.ConnectBluetooth(step.arg != 0);
        break;
      case K::MediaReset:
        phone_.ResetMediaServices();
        break;
      case K::Rewrite:
        phone_.RewriteSession(static_cast<IosRewrite>(step.arg));
        break;
      case K::SystemCall:
        if (system_call_) {
          applied = false;
          break;
        }
        system_call_ = true;
        phone_.SystemCallReported(audio_owner::SystemCallKind::ShownPending);
        if (step.arg != 0) {
          told_system_call_ = true;
          AudioOwner::Instance().NoteSystemCall(audio_owner::SystemCallKind::ShownPending);
        }
        break;
      case K::SystemCallEnds:
        if (!system_call_) {
          applied = false;
          break;
        }
        system_call_ = false;
        phone_.SystemCallEnded();
        if (told_system_call_) {
          told_system_call_ = false;
          AudioOwner::Instance().NoteSystemCallEnded();
        }
        break;
      case K::Wait:
        std::this_thread::sleep_for(milliseconds(500));
        break;
    }
    std::string checked;
    // I2 wherever the app is: in the background too the engine must say its audio is gone (2026-11-19's take came
    // while the app was there).
    if (!out_.failure && applied && in_call_ && heard_before && TakesAudio(step)) {
      checked += CheckHonest(from) ? " I2" : "";
    }
    if (!out_.failure && step.kind != K::HangUp) {
      checked += CheckHeard(step) ? " I1" : "";
    }
    if (!out_.failure) {
      (void)Health(); // I5: every step's read within the control budget
    }
    Log(FormatStep(step) + (applied ? "" : " (nothing to do)") + (checked.empty() ? "" : " checked" + checked) + " " +
        std::to_string(MsSince(from)) + " ms");
  }

  void Start() {
    const auto from = Clock::now();
    const std::string error = rig_.Start("call:sequence");
    const int64_t took = MsSince(from);
    if (took > budgets_.control.count()) {
      Red("I5", "the call's start took " + std::to_string(took) + " ms");
    }
    if (!error.empty()) {
      if (Clear()) {
        Red("start", "the call's start failed: " + error);
      }
      Log("the call's start failed: " + error);
      return;
    }
    in_call_ = true;
  }

  void HangUp() {
    const auto from = Clock::now();
    rig_.Phone().Stop();
    const int64_t took = MsSince(from);
    if (took > budgets_.control.count()) {
      Red("I5", "the hang-up took " + std::to_string(took) + " ms");
    }
    in_call_ = false;
    if (!rig_.Stop(budgets_.clean_slate)) {
      Log("the hang-up's cleanup still runs after " + std::to_string(budgets_.clean_slate.count()) + " ms");
    }
    // The hearing checks hold their last reading: the next call starts from silence, not from this one's.
    (void)rig_.WaitBothHear(milliseconds(HearingMeter::kHoldMs + 500), /*heard=*/false);
    if (TimeUntil([&] { return Hostages(rig_.Devices()).empty(); }, budgets_.hostage) < 0) {
      Red("I4", Hostages(rig_.Devices()));
      return;
    }
    // I3 when nothing outside the app holds anything the ledger reads: no take, no system call, the app in front.
    const EmulatedIosPhone::Snapshot s = phone_.Read();
    if (s.holder || system_call_ || s.app != AppState::Active) {
      Log("I3 not checked: " + std::string(s.holder       ? "a take is up"
                                           : system_call_ ? "a system call is up"
                                                          : "the app is not in front"));
      return;
    }
    const CrossCallLedger ledger = WaitForFreshLedger(ledger_, budgets_.clean_slate);
    if (!(ledger == CrossCallLedger{})) {
      std::string differences = LedgerDifferences(ledger);
      std::replace(differences.begin(), differences.end(), '\n', ' ');
      Red("I3", differences);
    }
  }

  /** I2: within its budget the engine says the audio cannot go, or the call is still heard both ways (not taken). */
  bool CheckHonest(const Clock::time_point began) {
    const int64_t honest = TimeUntil(
        [&] {
          const std::optional<MediaEngineHealth> health = Health();
          return health && EngineSaysSo(*health);
        },
        budgets_.honest - std::chrono::duration_cast<milliseconds>(Clock::now() - began));
    if (honest >= 0) {
      return true;
    }
    std::this_thread::sleep_for(milliseconds(HearingMeter::kHoldMs + 100));
    if (rig_.PhoneHearsFar() && rig_.FarHearsPhone()) {
      Log("I2: heard again within its budget (or not taken)");
      return false;
    }
    Red("I2", "nothing says the audio cannot go: " + Heard());
    return false;
  }

  /** I1, when nothing outside the app holds the call: both hear within the budget, and keep hearing. */
  bool CheckHeard(const SequenceStep& step) {
    if (!Clear()) {
      return false;
    }
    // A dead path shows only once the hearing check's hold is over.
    std::this_thread::sleep_for(milliseconds(HearingMeter::kHoldMs + 100));
    const milliseconds budget = step.kind == SequenceStepKind::Call ? budgets_.start : RecoverBudget();
    // Both hear, and keep hearing for a second, from some moment within the budget: a hearing that comes and goes
    // (the hold of a reading from before, a repair still under way) counts from when it stays.
    const auto from = Clock::now();
    bool lost_once = false;
    for (;;) {
      const auto left = budget - std::chrono::duration_cast<milliseconds>(Clock::now() - from);
      if (left.count() < 0 || TimeUntil([&] { return rig_.PhoneHearsFar() && rig_.FarHearsPhone(); }, left) < 0) {
        Red("I1", "not heard both ways for a second within " + std::to_string(budget.count()) + " ms" +
                      (lost_once ? " (heard, then lost)" : "") + ": " + Heard());
        return false;
      }
      if (rig_.KeepBothHearing(milliseconds(1000))) {
        break;
      }
      lost_once = true;
    }
    return true;
  }

  const Sequence& sequence_;
  const SequenceBudgets& budgets_;
  FaultScript script_;
  EmulatedIosPhone phone_;
  PhoneCallRig rig_;
  /** A health read in flight (declared after the rig: destroyed, so joined, first). */
  std::future<MediaEngineHealth> health_read_;
  LedgerSources ledger_;
  SequenceOutcome out_;
  size_t step_ = 0;
  bool in_call_ = false;
  bool system_call_ = false;
  bool told_system_call_ = false;
};

} // namespace

std::string FormatStep(const SequenceStep& step) {
  using K = SequenceStepKind;
  const auto on = [&](const char* name, const char* yes, const char* no) {
    return std::string(name) + ":" + (step.arg != 0 ? yes : no);
  };
  switch (step.kind) {
    case K::Call:
      return "call";
    case K::HangUp:
      return "hangup";
    case K::Reopen:
      return "reopen";
    case K::Speaker:
      return on("speaker", "on", "off");
    case K::Take:
      return std::string("take:") + WordOf(kTakers, static_cast<IosTaker>(step.arg));
    case K::TakeEnds:
      return step.arg != 0 ? "take_ends:no_ended" : "take_ends";
    case K::App:
      return std::string("app:") + WordOf(kAppStates, static_cast<AppState>(step.arg));
    case K::Wired:
      return on("wired", "in", "out");
    case K::Bluetooth:
      return on("bt", "on", "off");
    case K::MediaReset:
      return "media_reset";
    case K::Rewrite:
      return std::string("rewrite:") + WordOf(kRewrites, static_cast<IosRewrite>(step.arg));
    case K::SystemCall:
      return step.arg != 0 ? "system_call:told" : "system_call:untold";
    case K::SystemCallEnds:
      return "system_call_ends";
    case K::Wait:
      return "wait";
  }
  return "?";
}

std::string FormatIosRules(const IosRules& rules) {
  const IosRules d;
  std::vector<std::string> items;
  if (rules.end != d.end) {
    items.push_back(std::string("end:") + WordOf(kEnds, rules.end));
  }
  if (rules.end_late != d.end_late) {
    items.push_back("end_late:" + std::to_string(rules.end_late.count()));
  }
  if (rules.background_mic != d.background_mic) {
    items.push_back(std::string("mic:") + WordOf(kBackgroundMics, rules.background_mic));
  }
  if (rules.on_return != d.on_return) {
    items.push_back(std::string("return:") + WordOf(kReturns, rules.on_return));
  }
  if (rules.priority != d.priority) {
    items.push_back(std::string("priority:") + WordOf(kPriorities, rules.priority));
  }
  if (rules.priority_after_end != d.priority_after_end) {
    items.push_back("priority_after:" + std::to_string(rules.priority_after_end.count()));
  }
  if (rules.system_call_disturbs_active != d.system_call_disturbs_active) {
    items.push_back(rules.system_call_disturbs_active ? "disturbs:on" : "disturbs:off");
  }
  if (rules.route_mic != d.route_mic) {
    items.push_back(std::string("route_mic:") + WordOf(kRouteMics, rules.route_mic));
  }
  if (rules.reads_wait_for_set_active != d.reads_wait_for_set_active) {
    items.push_back(rules.reads_wait_for_set_active ? "reads_wait:on" : "reads_wait:off");
  }
  if (rules.deactivate_delay != d.deactivate_delay) {
    items.push_back("release_ms:" + std::to_string(rules.deactivate_delay.count()));
  }
  if (rules.release_busy != d.release_busy) {
    items.push_back(std::string("release_busy:") + WordOf(kReleaseBusy, rules.release_busy));
  }
  if (rules.external_input_gates != d.external_input_gates) {
    items.push_back(rules.external_input_gates ? "gates:on" : "gates:off");
  }
  if (rules.start_inactive != d.start_inactive) {
    items.push_back(std::string("start_inactive:") + WordOf(kStartInactive, rules.start_inactive));
  }
  if (rules.deactivate_busy_while_voice_unit != d.deactivate_busy_while_voice_unit) {
    items.push_back(rules.deactivate_busy_while_voice_unit ? "busy:on" : "busy:off");
  }
  if (rules.callkit_interrupted_by_other_app != d.callkit_interrupted_by_other_app) {
    items.push_back(rules.callkit_interrupted_by_other_app ? "callkit_taken:on" : "callkit_taken:off");
  }
  if (rules.callkit_reactivates != d.callkit_reactivates) {
    items.push_back(rules.callkit_reactivates ? "callkit_reactivates:on" : "callkit_reactivates:off");
  }
  std::string out;
  for (const std::string& item : items) {
    out += (out.empty() ? "" : ",") + item;
  }
  return out;
}

std::optional<IosRules> ParseIosRules(const std::string& text, std::string* error) {
  IosRules rules;
  for (const std::string& item : Split(text, ',')) {
    const auto [key, value] = KeyValue(item, ':');
    const auto flag = [&](bool& out) {
      const auto on = OnOff(value);
      if (on) {
        out = *on != 0;
      }
      return on.has_value();
    };
    const auto ms = [&](milliseconds& out) {
      char* end = nullptr;
      const long long n = std::strtoll(value.c_str(), &end, 10);
      if (value.empty() || *end != '\0' || n < 0) {
        return false;
      }
      out = milliseconds(n);
      return true;
    };
    const auto word = [&](auto& out, const auto& words) {
      const auto v = ValueOf(words, value);
      if (v) {
        out = *v;
      }
      return v.has_value();
    };
    bool ok = false;
    if (key == "end") {
      ok = word(rules.end, kEnds);
    } else if (key == "end_late") {
      ok = ms(rules.end_late);
    } else if (key == "mic") {
      ok = word(rules.background_mic, kBackgroundMics);
    } else if (key == "return") {
      ok = word(rules.on_return, kReturns);
    } else if (key == "priority") {
      ok = word(rules.priority, kPriorities);
    } else if (key == "priority_after") {
      ok = ms(rules.priority_after_end);
    } else if (key == "disturbs") {
      ok = flag(rules.system_call_disturbs_active);
    } else if (key == "route_mic") {
      ok = word(rules.route_mic, kRouteMics);
    } else if (key == "reads_wait") {
      ok = flag(rules.reads_wait_for_set_active);
    } else if (key == "release_ms") {
      ok = ms(rules.deactivate_delay);
    } else if (key == "release_busy") {
      ok = word(rules.release_busy, kReleaseBusy);
    } else if (key == "gates") {
      ok = flag(rules.external_input_gates);
    } else if (key == "start_inactive") {
      ok = word(rules.start_inactive, kStartInactive);
    } else if (key == "busy") {
      ok = flag(rules.deactivate_busy_while_voice_unit);
    } else if (key == "callkit_taken") {
      ok = flag(rules.callkit_interrupted_by_other_app);
    } else if (key == "callkit_reactivates") {
      ok = flag(rules.callkit_reactivates);
    }
    if (!ok) {
      Fail(error, "not a rule: " + item);
      return std::nullopt;
    }
  }
  return rules;
}

std::string FormatSequence(const Sequence& sequence) {
  std::string rules = FormatIosRules(sequence.rules);
  if (!sequence.voice_pair) {
    rules += (rules.empty() ? "" : ",") + std::string("pair:separate");
  }
  std::string steps;
  for (const SequenceStep& step : sequence.steps) {
    steps += (steps.empty() ? "" : ";") + FormatStep(step);
  }
  return "seed=" + std::to_string(sequence.seed) + " rules=" + rules + " steps=" + steps;
}

std::optional<Sequence> ParseSequence(const std::string& text, std::string* error) {
  Sequence out;
  for (const std::string& part : Split(text, ' ')) {
    const auto [key, value] = KeyValue(part, '=');
    if (key == "seed") {
      char* end = nullptr;
      out.seed = std::strtoull(value.c_str(), &end, 10);
      if (value.empty() || *end != '\0') {
        Fail(error, "not a seed: " + value);
        return std::nullopt;
      }
    } else if (key == "rules") {
      std::string rules;
      for (const std::string& item : Split(value, ',')) {
        if (item == "pair:separate") {
          out.voice_pair = false;
        } else {
          rules += (rules.empty() ? "" : ",") + item;
        }
      }
      auto parsed = ParseIosRules(rules, error);
      if (!parsed) {
        return std::nullopt;
      }
      out.rules = *parsed;
    } else if (key == "steps") {
      for (const std::string& item : Split(value, ';')) {
        auto step = ParseStep(item);
        if (!step) {
          Fail(error, "not a step: " + item);
          return std::nullopt;
        }
        out.steps.push_back(*step);
      }
    } else {
      Fail(error, "not a part of a sequence: " + part);
      return std::nullopt;
    }
  }
  return out;
}

Sequence DrawSequence(const uint64_t seed, const SequenceShape& shape) {
  Draw draw(seed);
  Sequence out;
  out.seed = seed;
  out.rules = DrawRules(draw);
  out.voice_pair = !draw.Chance(20);
  Where where;
  while (out.steps.size() < static_cast<size_t>(shape.steps)) {
    for (const SequenceStep& step : DrawSteps(draw, where)) {
      Apply(where, step);
      out.steps.push_back(step);
    }
  }
  // The tail: whatever is still up ends, the app comes back, and a redial must be heard (I1) and leave a clean slate
  // (I3, I4) — what one call leaves behind for the next.
  const auto add = [&](const SequenceStep step) {
    Apply(where, step);
    out.steps.push_back(step);
  };
  if (where.take) {
    add({SequenceStepKind::TakeEnds, 0});
  }
  if (where.system_call) {
    add({SequenceStepKind::SystemCallEnds, 0});
  }
  if (where.app != AppState::Active) {
    add({SequenceStepKind::App, static_cast<int>(AppState::Active)});
  }
  if (where.in_call) {
    add({SequenceStepKind::HangUp, 0});
  }
  add({SequenceStepKind::Call, 0});
  add({SequenceStepKind::HangUp, 0});
  return out;
}

SequenceOutcome RunSequence(const Sequence& sequence, const SequenceBudgets& budgets) {
  SequenceRun run(sequence, budgets);
  return run.Run();
}

Sequence MinimiseSequence(const Sequence& failing, const std::string& invariant, int runs,
                          const SequenceBudgets& budgets) {
  Sequence best = failing;
  // Steps after the failing one never mattered.
  if (const SequenceOutcome first = RunSequence(best, budgets);
      first.failure && first.failure->invariant == invariant) {
    best.steps.resize(std::min(best.steps.size(), first.failure->step + 1));
  }
  --runs;
  // Then one step at a time, from the end: kept out while the same invariant still fails.
  for (size_t i = best.steps.size(); i > 0 && runs > 0; --i) {
    Sequence trial = best;
    trial.steps.erase(trial.steps.begin() + static_cast<std::ptrdiff_t>(i - 1));
    --runs;
    const SequenceOutcome outcome = RunSequence(trial, budgets);
    if (outcome.failure && outcome.failure->invariant == invariant) {
      best = std::move(trial);
      best.steps.resize(std::min(best.steps.size(), outcome.failure->step + 1));
      i = std::min(i, best.steps.size() + 1);
    }
  }
  return best;
}

} // namespace pp::media::media_testing
