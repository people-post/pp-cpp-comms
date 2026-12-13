#pragma once

// The group-call test bed (membership-convergence MC006): N full call stacks on one group call over one in-process hop,
// each device with its own copy of the group's member list, and a switchboard on call control that drops or holds a
// message by kind, sender and receiver. After a scenario settles, Check() reads every device and names each broken
// invariant (docs/projects/membership-convergence/DESIGN.md § The test bed).
//
// With the group's own stack (`WithGroups`), each device's copy is a real roster store read through the real
// LiveSessionConversation; the owner (device 0) signs statements with its account key, and the statements and the
// catch-up's requests and replies go through the same switchboard, handled by the conversation's group_roster_sync as
// the membership workflow does (BeginCatchUp, Answer, ApplyReply, one limiter per device).

#include "calls/testing/InMemoryCallStores.h"
#include "calls/testing/call_stack_compose_support.h"
#include "live/types/MediaSessionsOwner.h"
#include "calls/CallControlCodec.h"
#include "calls/ICallSessionStore.h"
#include "conversation/GroupRosterStatement.h"
#include "conversation/GroupRosterSync.h"
#include "conversation/GroupRosterSyncCodec.h"
#include "conversation/LiveSessionConversation.h"
#include "conversation/testing/InMemoryGroupStores.h"

#include "mesh/l4/media_relay/client/IMediaRelayClient.h"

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
#include <utility>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls::bed {

class FakeHopClient;

/**
 * The media_relay hops every participant can reach, keyed by hop PeerId: a session per (hop, call
 * id); a frame goes to each other attached member of the sender's session that subscribed (stream,
 * channel) and started its reader — as the Amp coordinator forwards (never back to the sender).
 */
class FakeMediaRelayHop {
public:
  void Attach(const FakeHopClient* client, const std::string& hop_peer_id, const std::string& session_id,
              std::function<void(mesh::MediaDataFrame)> on_frame) {
    std::unique_lock lock(mu_);
    {
      std::lock_guard stats(stats_mu_);
      attached_ever_[client].insert(hop_peer_id);
    }
    Member& m = members_[client];
    m = Member{};
    m.hop_peer_id = hop_peer_id;
    m.session_id = session_id;
    m.on_frame = std::move(on_frame);
  }

  void Detach(const FakeHopClient* client) {
    std::unique_lock lock(mu_); // waits for in-flight deliveries to this member
    members_.erase(client);
  }

  void StartReading(const FakeHopClient* client) {
    std::unique_lock lock(mu_);
    if (auto it = members_.find(client); it != members_.end()) {
      it->second.reading = true;
    }
  }

  mesh::MediaRelayRoe<void> Subscribe(const FakeHopClient* client, uint32_t stream_id, uint16_t channel_id) {
    std::unique_lock lock(mu_);
    auto it = members_.find(client);
    if (it == members_.end()) {
      return mesh::MediaRelayFailure::Of(mesh::MediaRelayErr::Generic, "not attached");
    }
    it->second.subscriptions.insert(SubKey(stream_id, channel_id));
    return {};
  }

  mesh::MediaRelayRoe<void> Unsubscribe(const FakeHopClient* client, uint32_t stream_id, uint16_t channel_id) {
    std::unique_lock lock(mu_);
    if (auto it = members_.find(client); it != members_.end()) {
      it->second.subscriptions.erase(SubKey(stream_id, channel_id));
    }
    return {};
  }

  mesh::MediaRelayRoe<void> Forward(const FakeHopClient* sender, const mesh::MediaDataFrame& frame) {
    std::shared_lock lock(mu_);
    const auto from = members_.find(sender);
    if (from == members_.end()) {
      return mesh::MediaRelayFailure::Of(mesh::MediaRelayErr::NotAttached, "not attached");
    }
    {
      std::lock_guard stats(stats_mu_);
      published_[sender].insert(frame.stream_id);
    }
    for (const auto& [client, member] : members_) {
      if (client == sender || member.hop_peer_id != from->second.hop_peer_id ||
          member.session_id != from->second.session_id || !member.reading ||
          member.subscriptions.count(SubKey(frame.stream_id, frame.channel_id)) == 0) {
        continue;
      }
      member.on_frame(frame);
    }
    return {};
  }

  bool IsAttached(const FakeHopClient* client) const {
    std::shared_lock lock(mu_);
    return members_.count(client) > 0;
  }

  /** True when the client is attached to `session_id` on hop `hop_peer_id`. */
  bool InSession(const FakeHopClient* client, const std::string& hop_peer_id, const std::string& session_id) const {
    std::shared_lock lock(mu_);
    const auto it = members_.find(client);
    return it != members_.end() && it->second.hop_peer_id == hop_peer_id && it->second.session_id == session_id;
  }

  /** True once the client ever attached to `hop_peer_id` (any session). */
  bool EverAttached(const FakeHopClient* client, const std::string& hop_peer_id) const {
    std::lock_guard stats(stats_mu_);
    const auto it = attached_ever_.find(client);
    return it != attached_ever_.end() && it->second.count(hop_peer_id) > 0;
  }

  /** Stream ids this client has published through the hop. */
  std::set<uint32_t> PublishedStreams(const FakeHopClient* client) const {
    std::lock_guard stats(stats_mu_);
    const auto it = published_.find(client);
    return it == published_.end() ? std::set<uint32_t>{} : it->second;
  }

private:
  struct Member {
    std::string hop_peer_id;
    std::string session_id;
    std::function<void(mesh::MediaDataFrame)> on_frame;
    bool reading = false;
    std::set<uint64_t> subscriptions;
  };

  static uint64_t SubKey(uint32_t stream_id, uint16_t channel_id) {
    return (static_cast<uint64_t>(stream_id) << 16) | channel_id;
  }

  mutable std::shared_mutex mu_;
  std::map<const FakeHopClient*, Member> members_;
  mutable std::mutex stats_mu_;
  std::map<const FakeHopClient*, std::set<uint32_t>> published_;
  std::map<const FakeHopClient*, std::set<std::string>> attached_ever_;
};

/** A participant's media_relay client, attached to the shared FakeMediaRelayHop. */
class FakeHopClient final : public mesh::IMediaRelayClient {
public:
  FakeHopClient(FakeMediaRelayHop& hop, std::string local_peer_id)
      : hop_(hop), local_peer_id_(std::move(local_peer_id)) {}

  Roe<std::string> LocalPeerIdBase58() const override { return local_peer_id_; }
  bool IsStarted() const override { return true; }

  mesh::MediaRelayRoe<mesh::MediaRelayQuote> RequestQuote(const std::string& hop_peer_key,
                                                          const mesh::MediaRelayQuoteRequest& /*request*/,
                                                          int /*timeout_ms*/) override {
    std::lock_guard lock(mu_);
    if (unreachable_.count(hop_peer_key) > 0) {
      return mesh::MediaRelayFailure::Of(mesh::MediaRelayErr::Generic, "hop unreachable from " + local_peer_id_);
    }
    ++quote_calls_;
    quoted_hops_.push_back(hop_peer_key);
    mesh::MediaRelayQuote q;
    q.ok = true;
    q.quote_id = local_peer_id_ + "-quote-" + std::to_string(quote_calls_);
    q.a_up_bps = 64000;
    q.pricing_mode = "volunteer";
    return q;
  }

  mesh::MediaRelayRoe<mesh::MediaRelayAttachResult> AcceptAndAttach(const std::string& hop_peer_key,
                                                                    const std::string& /*quote_id*/,
                                                                    const std::string& session_id,
                                                                    const std::string& /*auth_stub*/,
                                                                    std::function<void(mesh::MediaDataFrame)> on_frame,
                                                                    int /*timeout_ms*/) override {
    {
      std::lock_guard lock(mu_);
      if (unreachable_.count(hop_peer_key) > 0) {
        return mesh::MediaRelayFailure::Of(mesh::MediaRelayErr::Generic, "hop unreachable from " + local_peer_id_);
      }
    }
    hop_.Attach(this, hop_peer_key, session_id, std::move(on_frame));
    mesh::MediaRelayAttachResult r;
    r.ok = true;
    r.session_token = "tok-" + local_peer_id_;
    return r;
  }

  void StartClientFrameReader() override { hop_.StartReading(this); }

  mesh::MediaRelayRoe<mesh::MediaRelayAttachResult> AttachAsLocalHop(
      const std::string& /*session_id*/, std::function<void(mesh::MediaDataFrame)> /*on_frame*/) override {
    return mesh::MediaRelayFailure::Of(mesh::MediaRelayErr::Generic, "not a local hop");
  }

  mesh::MediaRelayRoe<void> Subscribe(uint32_t stream_id, uint16_t channel_id) override {
    return hop_.Subscribe(this, stream_id, channel_id);
  }
  mesh::MediaRelayRoe<void> Unsubscribe(uint32_t stream_id, uint16_t channel_id) override {
    return hop_.Unsubscribe(this, stream_id, channel_id);
  }
  mesh::MediaRelayRoe<void> SendFrame(const mesh::MediaDataFrame& frame) override { return hop_.Forward(this, frame); }
  void Detach() override { hop_.Detach(this); }
  bool IsAttached() const override { return hop_.IsAttached(this); }
  bool IsLocalHopAttached() const override { return false; }

  /** This participant cannot reach `hop_peer_id` (quote and attach fail) — e.g. behind a filter. */
  void MakeUnreachable(const std::string& hop_peer_id) {
    std::lock_guard lock(mu_);
    unreachable_.insert(hop_peer_id);
  }

  int QuoteCalls() const {
    std::lock_guard lock(mu_);
    return quote_calls_;
  }
  std::vector<std::string> QuotedHops() const {
    std::lock_guard lock(mu_);
    return quoted_hops_;
  }

private:
  FakeMediaRelayHop& hop_;
  const std::string local_peer_id_;
  mutable std::mutex mu_;
  int quote_calls_ = 0;
  std::vector<std::string> quoted_hops_;
  std::set<std::string> unreachable_;
};

/**
 * A message on its way: who sent it to whom, and its kind — call control (`kind`), or the group's own (`group_kind`:
 * a statement, a catch-up's request or reply, the detail in `msg.payload_json`).
 */
struct Envelope {
  size_t from = 0;
  size_t to = 0;
  ThreadMessage msg;
  std::string sender;
  std::optional<CallControlType> kind;
  std::optional<GroupMembershipControlType> group_kind;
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
    std::optional<GroupMembershipControlType> group_kind;
  };

  void Add(Rule rule) { rules_.push_back({rule, 0}); }

  /** Drop `share` of the call control of `kinds` (empty: every kind) between any two devices, from `seed`. */
  void SeedDrops(uint32_t seed, double share, std::set<CallControlType> kinds = {}) {
    rng_.seed(seed);
    seeded_kinds_ = std::move(kinds);
    seeded_share_ = share;
  }

  Fate Judge(const Envelope& env) {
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

  /** What was dropped or held, one line each ("drop call_roster 2→0"). */
  const std::vector<std::string>& Log() const { return log_; }

private:
  double Draw() { return std::uniform_real_distribution<double>(0.0, 1.0)(rng_); }

  void Note(const Envelope& env, Fate fate) {
    const std::string kind = env.kind         ? CallControlTypeToWire(*env.kind)
                             : env.group_kind ? GroupMembershipControlTypeToWire(*env.group_kind)
                                              : std::string("?");
    log_.push_back(std::string(fate == Fate::Drop ? "drop " : "hold ") + kind + " " + std::to_string(env.from) + "→" +
                   std::to_string(env.to));
  }

  std::vector<std::pair<Rule, int>> rules_;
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
 * N devices on one group call. Device 0 is usually the caller. Each device's copy of the group's member list is
 * `group_of[i]` (unset: everyone), which is how a stale copy is staged until the bed carries the group's own stack.
 */
class GroupCallBed {
public:
  static constexpr char kGroupId[] = "group-bed";
  static constexpr char kThreadId[] = "thread-group-bed";
  static constexpr char kHopPeerId[] = "12D3KooWMembershipBedMediaRelayHop";
  static constexpr char kHopMultiaddr[] = "/ip4/1.2.3.4/udp/443/adp/2/p2p/12D3KooWMembershipBedMediaRelayHop";

  struct WithGroups {};

  explicit GroupCallBed(size_t n) : GroupCallBed(n, false) {}
  /** The bed with the group's own stack: each device's copy a roster store (FoundGroup, OwnerSigns). */
  GroupCallBed(size_t n, WithGroups /*groups*/) : GroupCallBed(n, true) {}

private:
  GroupCallBed(size_t n, bool with_groups)
      : group_of(n), sides_(n), relays_(n), inboxes_(n), rosters_(n), limiters_(n) {
    for (size_t i = 0; i < n; ++i) {
      relays_[i] = std::make_unique<FakeHopClient>(hop_, MeshPeerIdOf(i));
      sides_[i].mesh_config.bootstrap_peers = {kHopMultiaddr};
      sides_[i].on_send = [this, i](const std::string& peer, const ThreadMessage& msg) { Route(i, peer, msg); };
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
      if (with_groups) {
        ReadRosterStore(i);
      }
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

public:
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
    conversations_.clear();
    rosters_.clear();
  }

  // ---- The group's own stack (WithGroups) ----

  /** The owner (device 0) founds the group with `members` (indexes, the owner among them) at epoch 1; each holds it. */
  void FoundGroup(const std::vector<size_t>& members) {
    const GroupRosterStatement statement = Sign(1, members);
    for (size_t i : members) {
      Hold(i, statement);
    }
  }

  /**
   * The owner signs the next statement listing `members` and sends it to each of them but itself (through the
   * switchboard: a statement can be dropped). Returns its epoch.
   */
  uint64_t OwnerSigns(const std::vector<size_t>& members) {
    const uint64_t epoch = group_roster_sync::CopyState(*rosters_[0], kGroupId).statement_epoch + 1;
    const GroupRosterStatement statement = Sign(epoch, members);
    Hold(0, statement);
    for (size_t i : members) {
      if (i != 0) {
        SendGroup(0, i, GroupMembershipControlType::GroupRosterStatement,
                  group_roster_sync_codec::EncodeStatement(statement));
      }
    }
    Pump();
    return epoch;
  }

  /** Device `i`'s copy of the group (none: it holds no roster for it). */
  std::optional<GroupCopyState> CopyOf(size_t i) const {
    return group_roster_sync::HeldCopyState(*rosters_[i], kGroupId);
  }

  /** (1) Every device that holds the group holds the same copy and the same members. One line per break. */
  std::vector<std::string> CheckGroups() const {
    std::vector<std::string> broken;
    std::optional<size_t> first;
    for (size_t i = 0; i < sides_.size(); ++i) {
      const std::optional<GroupCopyState> copy = CopyOf(i);
      if (!copy) {
        continue;
      }
      if (!first) {
        first = i;
        continue;
      }
      const GroupCopyState theirs = *CopyOf(*first);
      if (!(*copy == theirs)) {
        broken.push_back("(1) device " + std::to_string(i) + " holds statement " +
                         std::to_string(copy->statement_epoch) + ", device " + std::to_string(*first) + " " +
                         std::to_string(theirs.statement_epoch) +
                         (copy->statement_epoch == theirs.statement_epoch ? " (other changes)" : ""));
      }
      if (GroupMembersNow(*rosters_[i], kGroupId) != GroupMembersNow(*rosters_[*first], kGroupId)) {
        broken.push_back("(1) device " + std::to_string(i) + " lists other members than device " +
                         std::to_string(*first));
      }
    }
    return broken;
  }

  size_t Size() const { return sides_.size(); }
  test::StackSide& Side(size_t i) { return sides_[i]; }
  const std::string& Id(size_t i) const { return sides_[i].local_identity; }

  /** Each device's copy of the group's member list, as indexes (unset: everyone). */
  std::vector<std::optional<std::set<size_t>>> group_of;
  Switchboard board;

  /** `caller` starts the group's call inviting `invitees`; every device holds the group's thread. */
  std::string StartGroupCall(size_t caller, const std::vector<size_t>& invitees) {
    Thread thread;
    thread.id = kThreadId;
    thread.kind = ThreadKind::Group;
    thread.title = "Group";
    thread.group_id = kGroupId;
    thread.updated_at = util::NowUnixMs();
    for (test::StackSide& side : sides_) {
      EXPECT_TRUE(side.store->UpsertThread(thread));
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
    auto msg = CallControlCodec::BuildSystemMessage(kThreadId, kind, "", detail_json, Id(from));
    ASSERT_TRUE(msg) << msg.error().message;
    Route(from, Id(to), *msg);
    Pump();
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
   * (3) one media epoch; (4) each plays exactly its Joined others; with the group's own stack, (1) every device that
   * holds the group holds the same copy (CheckGroups). Returns one line per break; empty when all hold.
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
    if (!rosters_.empty() && rosters_[0]) {
      for (std::string& line : CheckGroups()) {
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
      DeliverGroup(env);
      return;
    }
    (void)sides_[env.to].Deliver(env.msg, env.sender);
  }

  /** Device `i`'s call stack reads the group through the real conversation over its own roster store. */
  void ReadRosterStore(size_t i) {
    test::StackSide& side = sides_[i];
    rosters_[i] = std::make_unique<InMemoryGroupRosterStore>(*side.store);
    InMemoryGroupRosterStore* rosters = rosters_[i].get();
    auto real = std::make_shared<LiveSessionConversation>(
        *side.store, *side.contacts, [rosters]() { return rosters; },
        [this, i](const std::string& /*group_id*/, const std::string& peer) { AskCatchUp(i, peer); });
    conversations_.push_back(real);
    FakeLiveSessionConversation& fake = *side.conversation; // the stack holds it: its answers become the real ones
    fake.group_members = [real](const std::string& group_id) { return real->GroupMembers(group_id); };
    fake.standing = [real](const std::string& group_id, const std::string& account) {
      return real->StandingIn(group_id, account);
    };
    fake.copy_state = [real](const std::string& group_id) { return real->CopyStateOf(group_id); };
    fake.compare = [real](const std::string& group_id, const GroupCopyState& theirs, const std::string& peer) {
      return real->NoteCopyState(group_id, theirs, peer);
    };
  }

  /** The owner's statement at `epoch` listing `members`, signed with its account key. */
  GroupRosterStatement Sign(uint64_t epoch, const std::vector<size_t>& members) {
    GroupRosterStatement draft;
    draft.group_id = kGroupId;
    draft.roster_epoch = epoch;
    draft.owner_identity = Id(0);
    for (size_t i : members) {
      draft.members.push_back({.identity = Id(i), .role = i == 0 ? MemberRole::Owner : MemberRole::Member});
    }
    const std::string key = sides_[0].identity->Get().value().account_signing_public_key_b64;
    auto signed_ = group_roster_statement::SignStatement(*sides_[0].identity, key, std::move(draft));
    EXPECT_TRUE(signed_) << (signed_ ? "" : signed_.error().message);
    return signed_ ? *signed_ : GroupRosterStatement{};
  }

  /** Device `i` takes `statement` (a device that held no roster for the group joins it, as an add's newcomer). */
  void Hold(size_t i, const GroupRosterStatement& statement) {
    if (!CopyOf(i)) {
      GroupMetadata metadata;
      metadata.group_id = kGroupId;
      metadata.owner_identity = Id(0);
      metadata.sync_state = GroupSyncState::Active;
      ASSERT_TRUE(rosters_[i]->UpsertMetadata(metadata));
    }
    auto kept = group_roster_sync::KeepAndCatchUp(*rosters_[i], statement, {}, util::NowUnixMs());
    ASSERT_TRUE(kept) << kept.error().message;
  }

  /** Device `i` asks `peer` for the group's roster (GroupMembershipWorkflow::StartCatchUp: one fresh ask per gap). */
  void AskCatchUp(size_t i, const std::string& peer) {
    const std::optional<size_t> to = IndexOf(peer);
    if (!to || !limiters_[i].Allow(kGroupId, util::MonotonicNowMs())) {
      return;
    }
    auto request = group_roster_sync::BeginCatchUp(*rosters_[i], kGroupId, util::NowUnixMs());
    if (request && *request) {
      SendGroup(i, *to, GroupMembershipControlType::GroupRosterRequest,
                group_roster_sync_codec::EncodeRequest(**request));
    }
  }

  /** A group message reaches `env.to`: a statement is kept, a request answered (and an asker ahead asked back), a reply applied. */
  void DeliverGroup(const Envelope& env) {
    InMemoryGroupRosterStore& roster = *rosters_[env.to];
    const std::string& detail = env.msg.payload_json;
    switch (*env.group_kind) {
      case GroupMembershipControlType::GroupRosterStatement:
        if (auto statement = group_roster_sync_codec::DecodeStatement(detail)) {
          Hold(env.to, *statement);
        }
        return;
      case GroupMembershipControlType::GroupRosterRequest: {
        auto request = group_roster_sync_codec::DecodeRequest(detail);
        if (!request) {
          return;
        }
        if (auto answer = group_roster_sync::Answer(roster, *request, Id(env.from)); answer && *answer) {
          SendGroup(env.to, env.from, GroupMembershipControlType::GroupRosterReply,
                    group_roster_sync_codec::EncodeReply(**answer));
        }
        if (group_roster_sync::AskerHoldsWhatWeLack(*request, group_roster_sync::CopyState(roster, kGroupId))) {
          AskCatchUp(env.to, Id(env.from));
        }
        return;
      }
      case GroupMembershipControlType::GroupRosterReply:
        if (auto reply = group_roster_sync_codec::DecodeReply(detail)) {
          (void)group_roster_sync::ApplyReply(roster, *reply, Id(env.to), Id(env.from), {}, util::NowUnixMs());
        }
        return;
      default:
        ADD_FAILURE() << "no group message of that kind in the bed";
    }
  }

  void SendGroup(size_t from, size_t to, GroupMembershipControlType kind, std::string detail) {
    Envelope env{.from = from, .to = to, .sender = Id(from), .group_kind = kind};
    env.msg.payload_json = std::move(detail);
    std::lock_guard lock(wire_mu_);
    inboxes_[to].push_back(std::move(env));
  }

  std::optional<size_t> IndexOf(const std::string& identity) const {
    for (size_t i = 0; i < sides_.size(); ++i) {
      if (Id(i) == identity) {
        return i;
      }
    }
    return std::nullopt;
  }

  void Route(size_t from, const std::string& peer, const ThreadMessage& msg) {
    for (size_t to = 0; to < sides_.size(); ++to) {
      if (to != from && sides_[to].local_identity == peer) {
        std::lock_guard lock(wire_mu_);
        inboxes_[to].push_back(
            {from, to, msg, sides_[from].local_identity, CallControlCodec::ControlTypeFromMessage(msg)});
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
  // The group's own stack (WithGroups): each device's roster store, the conversation over it, its catch-up limiter.
  std::vector<std::unique_ptr<InMemoryGroupRosterStore>> rosters_;
  std::vector<std::shared_ptr<LiveSessionConversation>> conversations_;
  std::vector<group_roster_sync::CatchUpLimiter> limiters_;
};

} // namespace pp::calls::bed
