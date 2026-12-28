#pragma once

// The group-call test bed (membership-convergence MC006): N full call stacks on one group call over one in-process hop,
// each device with its own copy of the group's member list, and a switchboard on call control that drops or holds a
// message by kind, sender and receiver. After a scenario settles, Check() reads every device and names each broken
// invariant (projects/membership-convergence/DESIGN.md § The test bed).
//
// Calls knows no group's records, so each device's copy is a list the scenario sets (`group_of`), unless the test hands
// in a group of its own (HandIn, BedGroup): it answers each device's stack for the group (Side(i).conversation), and
// its messages go through the same switchboard (SendGroup), dropped or held by kind like call control.

#include "calls/testing/InMemoryCallStores.h"
#include "calls/testing/call_stack_compose_support.h"
#include "live/testing/FakeRelayHop.h"
#include "live/types/MediaSessionsOwner.h"
#include "calls/CallControlCodec.h"
#include "calls/ICallSessionStore.h"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <shared_mutex>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls::bed {

using live::live_testing::FakeHopClient;
using live::live_testing::FakeMediaRelayHop;

/**
 * A message on its way: who sent it to whom, and its kind — call control (`kind`), or a handed-in group's own
 * (`group_kind`: that group's name for it, the detail in `msg.detail_json`).
 */
struct Envelope {
  size_t from = 0;
  size_t to = 0;
  CallControl msg;
  std::string sender;
  std::optional<CallControlType> kind;
  std::optional<std::string> group_kind;
};

/**
 * Decides each call-control message's fate: deliver, drop, or hold until released. Rules match on kind, sender and
 * receiver (unset: any); the first match decides, `times` of them (-1: every one). A seeded rule drops a share of what
 * it matches with its own generator, so a seed replays the same drops. Everything it did not deliver is in Log().
 */
class Switchboard {
public:
  enum class Fate { Deliver, Drop, Hold };

  struct Rule {
    std::optional<CallControlType> kind;
    std::optional<size_t> from;
    std::optional<size_t> to;
    Fate fate = Fate::Drop;
    int times = -1;
    /** In (0, 1): drop this share of matches, drawn from the seed (fate must be Drop). */
    double share = 1.0;
    /** A group message's kind (a rule with `kind` set matches call control only). */
    std::optional<std::string> group_kind;
  };

  void Add(Rule rule) { rules_.push_back({rule, 0}); }

  /** No rule from now on (what is held stays held until ReleaseHeld). */
  void Clear() { rules_.clear(); }

  /** Drop `share` of the call control of `kinds` (empty: every kind) between any two devices, from `seed`. */
  void SeedDrops(uint32_t seed, double share, std::set<CallControlType> kinds = {}) {
    rng_.seed(seed);
    seeded_kinds_ = std::move(kinds);
    seeded_share_ = share;
  }

  Fate Judge(const Envelope& env) {
    if (env.kind) {
      ++sent_[{*env.kind, env.from, env.to}];
    }
    for (auto& [rule, used] : rules_) {
      if ((rule.kind && rule.kind != env.kind) || (rule.group_kind && rule.group_kind != env.group_kind) ||
          (rule.from && *rule.from != env.from) || (rule.to && *rule.to != env.to) ||
          (rule.times >= 0 && used >= rule.times)) {
        continue;
      }
      if (rule.share < 1.0 && Draw() >= rule.share) {
        continue;
      }
      ++used;
      Note(env, rule.fate);
      return rule.fate;
    }
    if (seeded_share_ > 0 && env.kind && (seeded_kinds_.empty() || seeded_kinds_.count(*env.kind) > 0) &&
        Draw() < seeded_share_) {
      Note(env, Fate::Drop);
      return Fate::Drop;
    }
    return Fate::Deliver;
  }

  /** How many of `kind` `from` has sent to `to`. */
  int Sent(CallControlType kind, size_t from, size_t to) const {
    const auto it = sent_.find({kind, from, to});
    return it == sent_.end() ? 0 : it->second;
  }

  /** What was dropped or held, one line each ("drop call_roster 2→0"). */
  const std::vector<std::string>& Log() const { return log_; }

private:
  double Draw() { return std::uniform_real_distribution<double>(0.0, 1.0)(rng_); }

  void Note(const Envelope& env, Fate fate) {
    const std::string kind = env.kind ? CallControlTypeToWire(*env.kind) : env.group_kind.value_or("?");
    log_.push_back(std::string(fate == Fate::Drop ? "drop " : "hold ") + kind + " " + std::to_string(env.from) + "→" +
                   std::to_string(env.to));
  }

  std::vector<std::pair<Rule, int>> rules_;
  std::map<std::tuple<CallControlType, size_t, size_t>, int> sent_;
  std::mt19937 rng_{0};
  std::set<CallControlType> seeded_kinds_;
  double seeded_share_ = 0;
  std::vector<std::string> log_;
};

/** What one device holds about the call when Check() reads it. */
struct DeviceView {
  bool in_call = false;
  std::set<size_t> joined;  // devices whose row is Joined here (this device included when it is)
  std::set<size_t> playing; // devices whose audio this device decoded during the read window
  uint32_t epoch = 0;       // the session's media epoch here
};

/**
 * The group's own half of a bed, from a test that has one (GroupCallBed::HandIn): what it does with a message of its
 * own, and whether its devices agree. It outlives the bed's stacks, which ask it.
 */
struct BedGroup {
  /** A message of `kind` reached device `to` from device `from`. */
  std::function<void(size_t from, size_t to, const std::string& kind, const std::string& detail)> deliver;
  /** (1) Every device that holds the group holds the same copy and the same members. One line per break. */
  std::function<std::vector<std::string>()> check;
};

/**
 * N devices on one group call. Device 0 is usually the caller. Each device's copy of the group's member list is
 * `group_of[i]` (unset: everyone), which is how a stale copy is staged, unless a group was handed in (HandIn).
 */
class GroupCallBed {
public:
  static constexpr char kGroupId[] = "group-bed";
  static constexpr char kThreadId[] = "thread-group-bed";
  static constexpr char kHopPeerId[] = "12D3KooWMembershipBedMediaRelayHop";
  static constexpr char kHopMultiaddr[] = "/ip4/1.2.3.4/udp/443/adp/2/p2p/12D3KooWMembershipBedMediaRelayHop";

  explicit GroupCallBed(size_t n) : group_of(n), sides_(n), relays_(n), inboxes_(n) {
    for (size_t i = 0; i < n; ++i) {
      relays_[i] = std::make_unique<FakeHopClient>(hop_, MeshPeerIdOf(i));
      sides_[i].mesh_config.bootstrap_peers = {kHopMultiaddr};
      sides_[i].on_send = [this, i](const std::string& peer, const CallControl& msg) { Route(i, peer, msg); };
      test::StackSideOptions options;
      options.seed_dial_ok = true;
      options.relay = relays_[i].get();
      options.group_members = [this, i](const std::string& /*group_id*/) -> std::optional<std::set<std::string>> {
        std::set<std::string> held;
        for (size_t j = 0; j < sides_.size(); ++j) {
          if (!group_of[i] || group_of[i]->count(j) > 0) {
            held.insert(sides_[j].local_identity);
          }
        }
        return held;
      };
      test::BuildStackSide(sides_[i], "bed_" + std::to_string(i), static_cast<uint8_t>(0x30 + i), options);
    }
    for (size_t i = 0; i < n; ++i) {
      for (size_t j = 0; j < n; ++j) {
        if (i == j) {
          continue;
        }
        sides_[i].dial->connected[sides_[j].local_identity] = true;
        sides_[i].dial->endpoints[sides_[j].local_identity] =
            "/ip4/127.0.0.1/udp/" + std::to_string(47600 + j) + "/adp/2/p2p/" + MeshPeerIdOf(j);
      }
      sides_[i].transport->peer_inbound = [this, i](LivePairConnectParams params) {
        DeliverDirectHello(i, std::move(params));
      };
    }
  }

  /** Before AppRuntime shuts down: the stacks stop. */
  void SoftStop() {
    for (test::StackSide& side : sides_) {
      test::SoftStopStackSide(side);
    }
  }

  /** After AppRuntime is shut down: the stores go last. */
  void Destroy() {
    for (test::StackSide& side : sides_) {
      test::DestroyStackSide(side);
    }
  }

  /** The group whose copies the devices hold, from before the first call (the test has answered for it on each side). */
  void HandIn(BedGroup group) { group_ = std::move(group); }

  /** The handed-in group's message of `kind` from device `from` to device `to`, through the switchboard (Pump). */
  void SendGroup(size_t from, size_t to, std::string kind, std::string detail) {
    Envelope env{.from = from, .to = to, .sender = Id(from), .group_kind = std::move(kind)};
    env.msg.detail_json = std::move(detail);
    std::lock_guard lock(wire_mu_);
    inboxes_[to].push_back(std::move(env));
  }

  size_t Size() const { return sides_.size(); }
  test::StackSide& Side(size_t i) { return sides_[i]; }
  const std::string& Id(size_t i) const { return sides_[i].local_identity; }
  std::optional<size_t> IndexOf(const std::string& identity) const {
    for (size_t i = 0; i < sides_.size(); ++i) {
      if (Id(i) == identity) {
        return i;
      }
    }
    return std::nullopt;
  }

  /** Each device's copy of the group's member list, as indexes (unset: everyone). */
  std::vector<std::optional<std::set<size_t>>> group_of;
  Switchboard board;

  /** `caller` starts the group's call inviting `invitees`; every device holds the group's thread. */
  std::string StartGroupCall(size_t caller, const std::vector<size_t>& invitees) {
    CallChat thread;
    thread.id = kThreadId;
    thread.kind = CallChatKind::Group;
    thread.group_id = kGroupId;
    for (test::StackSide& side : sides_) {
      side.chats->Put(thread);
    }
    std::vector<std::string> ids;
    for (size_t i : invitees) {
      ids.push_back(Id(i));
    }
    auto started = test::StartCallNow(*sides_[caller].ui, thread.id, false, ids);
    EXPECT_TRUE(started) << (started ? "" : started.error().message);
    if (!started) {
      return {};
    }
    Pump();
    return started->call_id;
  }

  /** Device `i` answers the ring it holds for `call_id` (false: it holds none). */
  bool Accept(size_t i, const std::string& call_id) {
    WaitPastJoinStamps(call_id);
    auto pending = sides_[i].ui->TopPendingInvite();
    if (!pending || !pending->has_value() || (*pending)->call_id != call_id) {
      return false;
    }
    sides_[i].ui->Apply(CallLifecycleEvent::InviteSeen, call_id);
    sides_[i].ui->Apply(CallLifecycleEvent::AcceptClicked, call_id);
    Pump();
    return true;
  }

  /** Sends call control from device `from` to device `to` as `from` would (a message the scenario stages). */
  void Inject(size_t from, size_t to, CallControlType kind, const std::string& detail_json) {
    const InboundCallControl msg = ControlFrom(kind, detail_json, Id(from));
    Route(from, Id(to), msg.control);
    Pump();
  }

  /** The same, straight to `to` whatever the switchboard's rules say: a copy the relay hands over (again) now. */
  void Redeliver(size_t from, size_t to, CallControlType kind, const std::string& detail_json) {
    const InboundCallControl msg = ControlFrom(kind, detail_json, Id(from));
    (void)sides_[to].Deliver(msg.control, Id(from));
    AppRuntime::RunUIAndOwnerTasks();
  }

  /** Deliver queued call control by the switchboard's rules; run the owners between rounds. */
  void Pump(int rounds = 8) {
    for (int r = 0; r < rounds; ++r) {
      bool moved = false;
      for (size_t to = 0; to < sides_.size(); ++to) {
        std::deque<Envelope> batch;
        {
          std::lock_guard lock(wire_mu_);
          batch.swap(inboxes_[to]);
        }
        for (Envelope& env : batch) {
          switch (board.Judge(env)) {
            case Switchboard::Fate::Drop:
              continue;
            case Switchboard::Fate::Hold:
              held_.push_back(std::move(env));
              continue;
            case Switchboard::Fate::Deliver:
              break;
          }
          DeliverEnvelope(env); // a refusal is the stack's answer, not the wire's
          moved = true;
        }
      }
      AppRuntime::RunUIAndOwnerTasks();
      if (!moved) {
        break;
      }
    }
  }

  /** Delivers what the switchboard held, in order (a relay that delivers late). */
  void ReleaseHeld() {
    std::vector<Envelope> held;
    held.swap(held_);
    for (Envelope& env : held) {
      DeliverEnvelope(env);
    }
    Pump();
  }

  /** Runs the wire and the owners until `done` or `max_ms`. */
  void RunUntil(const std::function<bool()>& done, int max_ms) {
    test::DrainUntil(
        [&]() {
          Pump();
          return done();
        },
        max_ms);
  }

  /** Runs the call for `ms`: frames flow, owners step, call control moves. */
  void RunFor(int ms) {
    const int64_t until = util::MonotonicNowMs() + ms;
    RunUntil([&]() { return util::MonotonicNowMs() >= until; }, ms + 1000);
  }

  /** Decoded audio frames device `rx` has from the streams device `tx` published through the hop. */
  uint64_t RxFrom(size_t rx, size_t tx) const {
    const std::set<uint32_t> streams = hop_.PublishedStreams(relays_[tx].get());
    const MediaEngine* engine = sides_[rx].stack->Engine();
    if (streams.empty() || !engine) {
      return 0;
    }
    uint64_t n = 0;
    for (const MediaStreamHealth& s : engine->HealthSnapshot().streams) {
      if (streams.count(s.stream_id) > 0) {
        n += s.rx_frames;
      }
    }
    return n;
  }

  /** Every device's view, with `playing` measured over `window_ms` of the call running. */
  std::vector<DeviceView> Read(const std::string& call_id, int window_ms = 1500) {
    const size_t n = sides_.size();
    std::vector<std::vector<uint64_t>> before(n, std::vector<uint64_t>(n, 0));
    for (size_t rx = 0; rx < n; ++rx) {
      for (size_t tx = 0; tx < n; ++tx) {
        before[rx][tx] = rx == tx ? 0 : RxFrom(rx, tx);
      }
    }
    RunFor(window_ms);
    std::vector<DeviceView> views(n);
    for (size_t i = 0; i < n; ++i) {
      DeviceView& v = views[i];
      v.in_call = sides_[i].ui->Phase() == CallPhase::InCall;
      ICallSessionStore& sessions = *sides_[i].stack->Sessions();
      if (auto session = sessions.LoadSession(call_id); session && session->has_value()) {
        v.epoch = (*session)->media_epoch;
      }
      if (auto rows = sessions.ListParticipants(call_id)) {
        for (const CallParticipant& row : *rows) {
          if (row.state != CallParticipantState::Joined) {
            continue;
          }
          for (size_t j = 0; j < n; ++j) {
            if (Id(j) == row.identity) {
              v.joined.insert(j);
            }
          }
        }
      }
      for (size_t tx = 0; tx < n; ++tx) {
        if (tx != i && RxFrom(i, tx) > before[i][tx]) {
          v.playing.insert(tx);
        }
      }
    }
    return views;
  }

  /**
   * The invariants among the devices in the call (`in_call`): (2) one Joined set, and it is the devices in the call;
   * (3) one media epoch; (4) each plays exactly its Joined others; with a group handed in, (1) its devices' copies
   * agree. Returns one line per break; empty when all hold.
   */
  std::vector<std::string> Check(const std::string& call_id, int window_ms = 1500) {
    const std::vector<DeviceView> views = Read(call_id, window_ms);
    std::set<size_t> in_call;
    for (size_t i = 0; i < views.size(); ++i) {
      if (views[i].in_call) {
        in_call.insert(i);
      }
    }
    std::vector<std::string> broken;
    for (size_t i : in_call) {
      const DeviceView& v = views[i];
      if (v.joined != in_call) {
        broken.push_back("(2) device " + std::to_string(i) + " has Joined " + Names(v.joined) + ", the call is " +
                         Names(in_call));
      }
      if (v.epoch != views[*in_call.begin()].epoch) {
        broken.push_back("(3) device " + std::to_string(i) + " is at epoch " + std::to_string(v.epoch) + ", device " +
                         std::to_string(*in_call.begin()) + " at " + std::to_string(views[*in_call.begin()].epoch));
      }
      std::set<size_t> others = v.joined;
      others.erase(i);
      if (v.playing != others) {
        broken.push_back("(4) device " + std::to_string(i) + " plays " + Names(v.playing) + ", its Joined others are " +
                         Names(others));
      }
    }
    if (group_.check) {
      for (std::string& line : group_.check()) {
        broken.push_back(std::move(line));
      }
    }
    return broken;
  }

  static std::string Names(const std::set<size_t>& devices) {
    std::string out = "{";
    for (size_t i : devices) {
      out += (out.size() > 1 ? "," : "") + std::to_string(i);
    }
    return out + "}";
  }

private:
  static std::string MeshPeerIdOf(size_t i) {
    return std::string("12D3KooWMembershipBedSide") + static_cast<char>('A' + i);
  }

  void DeliverEnvelope(const Envelope& env) {
    if (env.group_kind) {
      if (group_.deliver) {
        group_.deliver(env.from, env.to, *env.group_kind, env.msg.detail_json);
      } else {
        ADD_FAILURE() << "a group's message, and no group was handed in";
      }
      return;
    }
    (void)sides_[env.to].Deliver(env.msg, env.sender);
  }

  void Route(size_t from, const std::string& peer, const CallControl& msg) {
    for (size_t to = 0; to < sides_.size(); ++to) {
      if (to != from && sides_[to].local_identity == peer) {
        std::lock_guard lock(wire_mu_);
        inboxes_[to].push_back({from, to, msg, sides_[from].local_identity, msg.type});
        return;
      }
    }
    ADD_FAILURE() << "call control to unknown peer '" << peer << "'";
  }

  void DeliverDirectHello(size_t from, LivePairConnectParams params) {
    for (size_t to = 0; to < sides_.size(); ++to) {
      if (to == from || (params.peer_key != sides_[to].local_identity && params.peer_key != MeshPeerIdOf(to))) {
        continue;
      }
      test::FakeCallMediaTransport& target = *sides_[to].transport;
      if (!target.inbound.Installed()) {
        return;
      }
      params.peer_key = sides_[from].local_identity; // as on the wire: the inbound hello names the dialer
      target.active = true;
      target.active_params = params;
      target.inbound.DeliverThen(std::move(params), [](LivePairConnectParams, LivePairCallbacks cbs) {
        if (cbs.on_connected) {
          cbs.on_connected();
        }
      });
      return;
    }
  }

  /** The clock moves past every join stamp held anywhere, so join order is the order the scenario plays. */
  void WaitPastJoinStamps(const std::string& call_id) {
    int64_t latest = 0;
    for (const test::StackSide& side : sides_) {
      for (const test::StackSide& member : sides_) {
        auto row = side.stack->Sessions()->FindParticipant(call_id, member.local_identity);
        if (row && row->has_value() && (*row)->joined_at) {
          latest = std::max(latest, *(*row)->joined_at);
        }
      }
    }
    while (util::NowUnixMs() <= latest) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  FakeMediaRelayHop hop_; // outlives the stacks (their relay clients point at it)
  std::vector<test::StackSide> sides_;
  std::vector<std::unique_ptr<FakeHopClient>> relays_;
  std::mutex wire_mu_;
  std::vector<std::deque<Envelope>> inboxes_;
  std::vector<Envelope> held_;
  BedGroup group_;
};

/** Where `who` stands in the call on device `on` (Invited: it holds no row of them). */
inline CallParticipantState StateOn(GroupCallBed& bed, size_t on, const std::string& call_id, size_t who) {
  auto row = bed.Side(on).stack->Sessions()->FindParticipant(call_id, bed.Id(who));
  return row && row->has_value() ? (*row)->state : CallParticipantState::Invited;
}

/** A test over one bed: the runtime around it, and a call everyone answers. */
class GroupCallBedTest : public ::testing::Test {
protected:
  void SetUp() override {
    EnsureSodiumInit();
    AppRuntime::Initialize(MediaSessionsManualRuntimeConfig());
    AppRuntime::InitializeUI();
  }

  void TearDown() override {
    if (bed_) {
      bed_->SoftStop();
    }
    AppRuntime::ShutdownUI();
    AppRuntime::Shutdown();
    if (bed_) {
      bed_->Destroy();
      bed_.reset();
    }
  }

  GroupCallBed& Make(size_t n) {
    bed_ = std::make_unique<GroupCallBed>(n);
    return *bed_;
  }

  /** Device 0 calls everyone else; each answers in turn; the call runs until every answerer is in it. */
  std::string CallEveryone(GroupCallBed& bed) {
    std::vector<size_t> invitees;
    for (size_t i = 1; i < bed.Size(); ++i) {
      invitees.push_back(i);
    }
    return Call(bed, 0, invitees);
  }

  /** `caller` calls `invitees`; each answers in turn; the call runs until all of them are in it. */
  std::string Call(GroupCallBed& bed, size_t caller, const std::vector<size_t>& invitees) {
    const std::string call_id = bed.StartGroupCall(caller, invitees);
    if (call_id.empty()) {
      return {};
    }
    for (size_t i : invitees) {
      EXPECT_TRUE(bed.Accept(i, call_id)) << "device " << i << " holds no ring";
      bed.RunFor(300);
    }
    bed.RunUntil(
        [&]() {
          if (bed.Side(caller).ui->Phase() != CallPhase::InCall) {
            return false;
          }
          return std::all_of(invitees.begin(), invitees.end(),
                             [&](size_t i) { return bed.Side(i).ui->Phase() == CallPhase::InCall; });
        },
        20000);
    bed.RunFor(2000); // the hop settles; every publisher's frames flow
    return call_id;
  }

  std::unique_ptr<GroupCallBed> bed_;
};

} // namespace pp::calls::bed
