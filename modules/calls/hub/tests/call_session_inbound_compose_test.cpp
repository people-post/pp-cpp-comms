#include "calls/CallSessionLogic.h"
#include "calls/CallSummaryLogic.h"
#include "calls/testing/FailingCallSessionStore.h"
#include "calls/testing/InMemoryCallStores.h"
#include "calls/types/CallLifecycleTypes.h"
#include "calls/hub/tests/calls_loopback_outbox.h"
#include "calls/hub/tests/calls_on_owner.h"
#include "calls/hub/CallDirectPath.h"
#include "live/LiveMediaClaim.h"
#include "calls/hub/CallSessionManager.h"
#include "calls/hub/CallHopPath.h"
#include "live/hub/LiveHopRelayDeps.h"
#include "calls/types/CallLifecycleTypes.h"

#include "media/MediaEngine.h"
#include "media/MediaEngineAdapter.h"
#include "calls/CallControlCodec.h"
#include "live/LiveKeyRing.h"
#include "calls/CallMediaKeyExchange.h"
#include "calls/CallGuests.h"
#include "calls/types/ICallMediaKeyStore.h"
#include "calls/ICallSessionStore.h"
#include "calls/CallTypes.h"
#include "conversation/testing/FakeLiveSessionConversation.h"
#include "conversation/testing/InMemoryConversationStore.h"
#include "conversation/types/ThreadRecordTypes.h"
#include "common/ValueJson.h"
#include "live/types/ILiveTransport.h"
#include "core/people/ContactsStore.h"
#include "core/people/IdentityStore.h"
#include "core/crypto/CryptoConstants.h"
#include "core/crypto/CryptoUtil.h"
#include "common/runtime/AppRuntime.h"
#include "live/types/MediaSessionsOwner.h"
#include "common/Utilities.h"

#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <atomic>
#include <optional>
#include "live/testing/InboundHelloFake.h"
#include "calls/hub/CallDirectPath.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <tuple>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls {
namespace {

ByteVector TestDek() {
  ByteVector dek(kDataEncryptionKeySize);
  for (size_t i = 0; i < dek.size(); ++i) {
    dek[i] = static_cast<uint8_t>(0xc0 + i);
  }
  return dek;
}

ByteVector TestMediaKey() {
  ByteVector key(32);
  for (size_t i = 0; i < key.size(); ++i) {
    key[i] = static_cast<uint8_t>(0x20 + i);
  }
  return key;
}

class FakeDialRegistry final : public mesh::IDialRegistry {
public:
  Roe<void> RegisterEndpoint(const std::string& peer_key, const std::string& multiaddr) override {
    endpoints[peer_key] = multiaddr;
    return {};
  }
  bool IsDialable(const std::string& peer_key) const override {
    return endpoints.find(peer_key) != endpoints.end() || force_dialable.count(peer_key) > 0;
  }
  std::optional<std::string> PreferredMultiaddr(const std::string& peer_key) const override {
    const auto it = endpoints.find(peer_key);
    if (it != endpoints.end()) {
      return it->second;
    }
    return std::nullopt;
  }
  void ClearDialBackoff(const std::string& /*peer_key*/) override {}
  void AbortInflightDial(const std::string& /*peer_key*/) override {}
  void ClearPeerCircuitHop(const std::string& /*peer_key*/) override {}

  std::unordered_map<std::string, std::string> endpoints;
  std::unordered_map<std::string, bool> force_dialable;
};

class FakeCallMediaTransport final : public ILiveTransport {
public:
  void Start() override { started = true; }
  void Stop() override { started = false; }
  void SetInboundHandler(LiveInboundHandler handler) override { inbound.Set(std::move(handler)); }
  void ClearInboundHandler() override { inbound.Clear(); }
  bool IsActive() const override { return active; }
  LivePairConnectParams ActiveParams() const override { return active_params; }
  LivePairSessionPhase Phase() const override {
    return active ? LivePairSessionPhase::MediaReady : LivePairSessionPhase::Idle;
  }
  void Detach(const std::string& /*call_id*/) override {
    active = false;
    ++detach_calls;
  }
  void DetachAll() override { Detach({}); }
  void ConnectAsync(const LivePairConnectParams& params, LivePairCallbacks callbacks,
                    std::function<void(LiveTransportRoe)> on_done, int /*timeout_ms*/) override {
    ++connect_async_calls;
    last_params = params;
    active = true;
    active_params = params;
    if (callbacks.on_connected) {
      callbacks.on_connected();
    }
    if (on_done) {
      on_done({});
    }
  }
  LiveTransportRoe Connect(const LivePairConnectParams& params, LivePairCallbacks callbacks, int timeout_ms) override {
    LiveTransportRoe out;
    ConnectAsync(params, std::move(callbacks), [&](LiveTransportRoe r) { out = std::move(r); }, timeout_ms);
    return out;
  }
  Roe<void> SendAudio(const std::vector<uint8_t>& /*opus*/, uint32_t /*seq*/, uint8_t /*mark*/) override { return {}; }
  Roe<void> SendMedia(uint8_t /*channel*/, const std::vector<uint8_t>& /*payload*/, uint32_t /*seq*/, uint8_t /*mark*/,
                      uint64_t /*instance*/, uint32_t /*capture_ts*/) override {
    return {};
  }

  bool started = false;
  bool active = false;
  int connect_async_calls = 0;
  int detach_calls = 0;
  LivePairConnectParams last_params;
  LivePairConnectParams active_params;
  test::InboundHelloFake inbound;
};

/** Unwrap a sent CallAccept's control-message payload_json ({"control_type":..,"detail":..}) and
 *  decode its detail — mirrors CallSessionManager::SendCallDirectMessage's wire wrapping. */
Roe<CallAcceptDetail> DecodeSentAccept(const std::string& payload_json) {
  auto payload = TryParseObject(payload_json);
  auto detail_json = payload ? payload->getString("detail") : std::nullopt;
  if (!detail_json) {
    return Error("sent payload missing detail");
  }
  return CallControlCodec::DecodeAccept(*detail_json);
}

void DrainUntil(const std::function<bool()>& done, int max_ms = 4000) {
  const int slices = std::max(1, max_ms / 10);
  for (int i = 0; i < slices; ++i) {
    AppRuntime::RunUIAndOwnerTasks();
    if (done()) {
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  AppRuntime::RunUIAndOwnerTasks();
}

class CallSessionInboundComposeTest : public ::testing::Test {
protected:
  void SetUp() override {
    EnsureSodiumInit();
    AppRuntime::Initialize(MediaSessionsManualRuntimeConfig());
    AppRuntime::InitializeUI();

    data_dir_ = std::filesystem::temp_directory_path() / ("pp_csm_" + util::GenerateUuid());
    std::filesystem::remove_all(data_dir_);
    std::filesystem::create_directories(data_dir_);

    store_ = std::make_unique<InMemoryConversationStore>();
    ASSERT_TRUE(store_->ListThreads());
    sessions_ = std::make_unique<FailingCallSessionStore>();
    keys_ = std::make_unique<InMemoryCallMediaKeyStore>();
    ASSERT_TRUE(keys_->SetDek(TestDek()));
    contacts_ = std::make_unique<ContactsStore>(data_dir_.string());
    identity_ = std::make_unique<IdentityStore>(data_dir_.string(), "csm-test");
    ASSERT_TRUE(identity_->SetDek(TestDek()));
    auto loaded = identity_->LoadOrCreate();
    ASSERT_TRUE(loaded) << loaded.error().message;
    local_identity_ = loaded->account_id;
    ASSERT_FALSE(local_identity_.empty());

    media_ = std::make_unique<MediaEngine>();
    media_port_ = std::make_unique<MediaEngineAdapter>(*media_);
    media_->SetSkipDeviceOpenForTest(true);
    dial_ = std::make_unique<FakeDialRegistry>();
    transport_ = std::make_unique<FakeCallMediaTransport>();

    CallDeliveryPorts delivery;
    delivery.send_control = [this](const std::string& peer, const ThreadMessage& control, bool urgent) -> Roe<void> {
      if (fail_sends_ || peer == unreachable_peer_) {
        return Error("offline (test)");
      }
      const ThreadMessage& msg = control;
      ++sent_control_messages_;
      last_sent_payload_ = msg.payload_json;
      if (auto payload = TryParseObject(msg.payload_json); payload) {
        const auto type = payload->getString("control_type");
        if (type == "call_accept") {
          last_sent_accept_payload_ = msg.payload_json;
        } else if (type == "call_roster") {
          ++sent_rosters_;
          rosters_sent_to_.push_back(peer);
          last_sent_roster_payload_ = msg.payload_json;
        } else if (type == "call_invite") {
          invite_urgent_.push_back(urgent);
          last_sent_invite_payload_ = msg.payload_json;
          invites_sent_to_.push_back(peer);
        } else if (type == "call_ended") {
          ++sent_ended_;
        } else if (type == "call_media_key") {
          media_keys_sent_to_.push_back(peer);
          last_sent_key_payload_ = msg.payload_json;
        } else if (type == "call_remove") {
          removes_sent_to_.push_back(peer);
          last_sent_remove_payload_ = msg.payload_json;
        }
      }
      return {};
    };
    delivery.send_control_to_many = ControlSendsOneByOne(delivery.send_control);
    delivery.send_to_thread = [this](const std::string& thread_id, const std::string& text,
                                     const SendRelayOptions& options) -> Roe<ThreadMessage> {
      ThreadMessage msg;
      msg.id = util::GenerateUuid();
      msg.thread_id = thread_id;
      msg.text = text;
      msg.sender_contact_id = kLocalSelfContactId;
      msg.content_type = options.content_type.value_or(ChatContentType::System);
      msg.payload_json = options.payload_json.value_or("");
      summaries_.push_back(msg);
      return msg;
    };
    delivery.sync_inbox_from_wake = [this](bool /*force*/) { ++inbox_syncs_; };
    delivery.note_missed_group_call = [this](const std::string& thread_id, bool video) {
      missed_group_calls_.push_back({thread_id, video});
    };
    delivery.grant_call_peers = [this](std::vector<std::string> accounts) {
      granted_.insert(granted_.end(), accounts.begin(), accounts.end());
    };
    // The conversation a call belongs to: the pair's "dm:" + peer, a group's "thread:" + its id.
    conversation_.group_thread = [](const std::string& group_id) -> std::optional<std::string> {
      return "thread:" + group_id;
    };
    if (with_group_standing_) {
      // V062: the group's roster as this device holds it (`holds_roster_` false: a guest's device, none held).
      conversation_.standing = [this](const std::string&,
                                      const std::string& account) -> std::optional<SessionGroupStanding> {
        if (!holds_roster_) {
          return std::nullopt;
        }
        auto it = standings_.find(account);
        return it == standings_.end() ? SessionGroupStanding{} : it->second;
      };
    }

    reads_ = std::make_unique<CallReads>(*sessions_, *identity_, *store_, &conversation_, nullptr);
    host_ = std::make_unique<LiveHost>(LiveHost::Deps{media_port_.get()});
    host_->UseDevice(&live_device_);
    device_ = std::make_unique<CallDevice>(*store_, *store_, *contacts_, *identity_, *sessions_, *reads_, *keys_,
                                           std::move(delivery), &conversation_, *host_);
    csm_ = std::make_unique<CallSessionManager>(*device_);
    device_->SetOutbox(csm_events_.Get()); // the fixture plays the stack
    // The manager owns the 1:1 path, as in the product: attach it on the fake transport.
    CallDirectPathDeps direct;
    direct.transport = transport_.get();
    direct.reach.dial = dial_.get();
    direct.reach.lane = AppRuntime::MakeLaneForTesting(); // stands in for the mesh's io lane
    device_->AttachDirectPath(std::move(direct));

    dial_->force_dialable["account:peer"] = true;
    dial_->endpoints["account:peer"] = "/ip4/10.0.0.2/udp/1/p2p/12D3KooWPeer";
  }

  void TearDown() override {
    if (csm_) {
      // Brief wait so Connect/StartDuplex workers release profile.db before remove_all (Windows).
      OnCallsOwner([&] { return device_->PrepareDirectPathForStop(500); });
    }
    // Always Stop — StartDuplex may arm capture after PrepareForTeardown cleared media_call_id_.
    if (media_) {
      media_->Stop();
    }
    // Drain UI/worker replies while CSM/bridge still alive (avoid UAF on late Accept/Decline).
    (void)AppRuntime::DrainWorkersThenUI(std::chrono::milliseconds(2000));
    // Drain only proves a marker task passed; a worker task posted by the body (offerer Accept
    // roster fan-out → SendCallDirectMessage → the thread store) can still be running on
    // another pool thread. Join the pool before destroying anything it may touch — ASan:
    // heap-use-after-free in the thread store's UpsertThread from FanOutToJoinedAndRinging
    // (Windows CI SEGFAULT in InboundAcceptAsOffererSchedulesDirectMedia).
    AppRuntime::Shutdown();
    csm_.reset();
    device_.reset();
    host_.reset();
    reads_.reset();
    transport_.reset();
    dial_.reset();
    media_port_.reset();
    media_.reset();
    if (keys_) {
      keys_->ClearDek();
    }
    keys_.reset();
    sessions_.reset();
    identity_.reset();
    contacts_.reset();
    store_.reset();
    AppRuntime::ShutdownUI();
    // Never throw from TearDown — Windows "file in use" must not abort the suite.
    std::error_code ec;
    std::filesystem::remove_all(data_dir_, ec);
  }

  Roe<ThreadMessage> MakeInviteMessage(const std::string& call_id, std::optional<int64_t> expires_at = std::nullopt,
                                       std::optional<bool> video_allowed = std::nullopt,
                                       std::optional<std::string> group_id = std::nullopt,
                                       std::vector<std::string> circuit_parked = {}) {
    CallInviteDetail invite;
    invite.circuit_parked = std::move(circuit_parked);
    invite.call_id = call_id;
    invite.origin_group_id = group_id;
    invite.inviter_identity = "account:peer";
    invite.invitee_identity = local_identity_;
    invite.media_mode = CallMediaMode::Voice;
    invite.video_allowed = video_allowed.value_or(false);
    invite.media_epoch = 1;
    invite.media_key_id = "mk:1";
    invite.listen_multiaddrs = {"/ip4/10.0.0.2/tcp/4001/p2p/12D3KooWPeer"};
    invite.libp2p_peer_id = "12D3KooWPeer";
    if (expires_at) {
      invite.expires_at = *expires_at;
    } else {
      invite.expires_at = util::NowUnixMs() + kDefaultCallInviteTtlMs;
    }
    auto detail = CallControlCodec::EncodeInvite(invite);
    if (!detail) {
      return detail.error();
    }
    return CallControlCodec::BuildSystemMessage("thread:inbox", CallControlType::CallInvite, "Incoming call", *detail,
                                                "account:peer");
  }

  /** Answerer Invite → AcceptClicked → Leave → Ended. Returns false on assertion failure path. */
  void RunAnswererInviteAcceptLeave(const std::string& call_id) {
    auto msg = MakeInviteMessage(call_id);
    ASSERT_TRUE(msg) << msg.error().message;
    ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));
    ASSERT_TRUE(keys_->PutEpochKey(call_id, 1, TestMediaKey()));

    OnCallsOwner([&] { return csm_->Apply(CallLifecycleEvent::InviteSeen, call_id); });
    OnCallsOwner([&] { return csm_->Apply(CallLifecycleEvent::AcceptClicked, call_id); });
    DrainUntil([&]() {
      return device_->Live().Phase() == CallPhase::JoinedLocal ||
             device_->Live().Phase() == CallPhase::MediaConnecting || device_->Live().Phase() == CallPhase::InCall ||
             media_->IsActive();
    });
    ASSERT_NE(device_->Live().Phase(), CallPhase::Accepting) << device_->LastError();
    ASSERT_NE(device_->Live().Phase(), CallPhase::Ringing) << device_->LastError();
    EXPECT_TRUE(device_->Live().MediaAttempted(call_id));

    OnCallsOwner([&] { return csm_->Apply(CallLifecycleEvent::LeaveClicked, call_id); });
    EXPECT_EQ(device_->Live().Phase(), CallPhase::Idle);
    DrainUntil([&]() {
      auto session = sessions_->LoadSession(call_id);
      return session && session->has_value() && (*session)->state == CallSessionState::Ended;
    });
    auto session = sessions_->LoadSession(call_id);
    ASSERT_TRUE(session && session->has_value());
    EXPECT_EQ((*session)->state, CallSessionState::Ended);
    DrainUntil([&]() {
      auto after = reads_->ActiveLocalCall();
      return after && !after->has_value();
    });
  }

  /** A connected call with the peer seeded in the store and the live calls (`group`: a group's call). */
  void SeedConnectedCall(const std::string& call_id, const bool group,
                         const std::vector<std::string>& peers = {"account:peer"}) {
    CallSession session;
    session.call_id = call_id;
    session.origin_thread_id = "thread:1";
    if (group) {
      session.origin_group_id = "group:1";
    }
    session.media_mode = CallMediaMode::Voice;
    session.state = CallSessionState::Active;
    session.created_at = util::NowUnixMs();
    session.media_epoch = 1;
    session.media_key_id = "mk:1";
    session.initiator_identity = local_identity_; // placed here (AdmitPlaced below)
    ASSERT_TRUE(sessions_->UpsertSession(session));
    std::vector<std::string> everyone = peers;
    everyone.push_back(local_identity_);
    for (const std::string& who : everyone) {
      CallParticipant row;
      row.call_id = call_id;
      row.identity = who;
      row.state = CallParticipantState::Joined;
      row.joined_at = session.created_at;
      ASSERT_TRUE(sessions_->UpsertParticipant(row));
    }
    ASSERT_TRUE(keys_->PutEpochKey(call_id, 1, TestMediaKey()));
    device_->LiveCallsForTest().AdmitPlaced(call_id, peers); // as StartCall does
    OnCallsOwner([&] { device_->LiveCallsForTest().NoteOutboundStarted(call_id); });
    OnCallsOwner([&] { device_->LiveCallsForTest().NoteMediaConnected(call_id); });
    ASSERT_EQ(device_->Live().Phase(), CallPhase::InCall);
  }

  Roe<void> PeerLeaves(const std::string& call_id, const std::string& who) {
    CallLeaveDetail leave;
    leave.call_id = call_id;
    leave.identity = who;
    auto detail = CallControlCodec::EncodeLeave(leave);
    if (!detail) {
      return detail.error();
    }
    auto msg = CallControlCodec::BuildSystemMessage("thread:1", CallControlType::CallLeave, "Left", *detail, who);
    if (!msg) {
      return msg.error();
    }
    return OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, who); });
  }

  /** The live call's peers (empty: no live call). */
  std::vector<std::string> LivePeers(const std::string& call_id) {
    const LiveCall* call = device_->Live().Find(call_id);
    return call ? call->Peers() : std::vector<std::string>{};
  }

  uint32_t MediaEpoch(const std::string& call_id) {
    auto loaded = sessions_->LoadSession(call_id);
    return loaded && loaded->has_value() ? (*loaded)->media_epoch : 0;
  }

  void Sweep() {
    OnCallsOwner([&] { csm_->SweepExpiredInvites(); });
  }

  CallSessionState SessionState(const std::string& call_id) {
    auto loaded = sessions_->LoadSession(call_id);
    return loaded && loaded->has_value() ? (*loaded)->state : CallSessionState::Ended;
  }

  /** The call the device shows (active, else the ring); empty when idle. */
  std::string ShownCallId() const {
    const LiveCall* shown = device_->Live().Shown();
    return shown ? shown->Id() : std::string{};
  }

  void SeedOffererRingingCall(const std::string& call_id, bool video_allowed = false) {
    CallSession session;
    session.call_id = call_id;
    session.origin_thread_id = "thread:out";
    session.media_mode = CallMediaMode::Voice;
    session.video_allowed = video_allowed;
    session.state = CallSessionState::Ringing;
    session.created_at = util::NowUnixMs();
    session.media_epoch = 1;
    session.media_key_id = "mk:1";
    ASSERT_TRUE(sessions_->UpsertSession(session));
    CallParticipant self;
    self.call_id = call_id;
    self.identity = local_identity_;
    self.state = CallParticipantState::Joined;
    self.joined_at = session.created_at;
    ASSERT_TRUE(sessions_->UpsertParticipant(self));
    CallParticipant peer;
    peer.call_id = call_id;
    peer.identity = "account:peer";
    peer.state = CallParticipantState::Ringing;
    ASSERT_TRUE(sessions_->UpsertParticipant(peer));
    ASSERT_TRUE(keys_->PutEpochKey(call_id, 1, TestMediaKey()));
    device_->LiveCallsForTest().AdmitPlaced(call_id, {"account:peer"}); // as StartCall does
  }

  std::filesystem::path data_dir_;
  std::unique_ptr<InMemoryConversationStore> store_;
  /** The in-memory rows; their reads can be made to fail. */
  std::unique_ptr<FailingCallSessionStore> sessions_;
  std::unique_ptr<InMemoryCallMediaKeyStore> keys_;
  std::unique_ptr<ContactsStore> contacts_;
  std::unique_ptr<IdentityStore> identity_;
  std::unique_ptr<MediaEngine> media_;
  std::unique_ptr<MediaEngineAdapter> media_port_;
  /** The device's live side the device is lent (as the app's session lends it). */
  LiveDevice live_device_;
  /** Live's host (as the stack builds it): the engine's port and the lent device. */
  std::unique_ptr<LiveHost> host_;
  std::unique_ptr<FakeDialRegistry> dial_;
  std::unique_ptr<FakeCallMediaTransport> transport_;
  /** The conversation calls read (before the reads and the device, which keep it). */
  FakeLiveSessionConversation conversation_;
  /** The manager's 1:1 path (owned by csm_). */
  std::unique_ptr<CallReads> reads_;
  std::unique_ptr<CallDevice> device_;
  std::unique_ptr<CallSessionManager> csm_;
  CallsLoopbackOutbox<SessionEvent> csm_events_{[this](SessionEvent& event) {
    if (csm_) {
      device_->Handle(event);
    }
  }};
  std::string local_identity_;
  int sent_control_messages_ = 0;
  /** Every call-control send fails (e.g. the relay is unreachable). */
  bool fail_sends_ = false;
  /** Sends to this peer fail (no route). */
  std::string unreachable_peer_;
  std::atomic<int> inbox_syncs_{0}; // bumped from the deferred-key poll on workers
  std::string last_sent_payload_;
  /** The last CallAccept on the wire (the answerer start may send more after it). */
  std::string last_sent_accept_payload_;
  int sent_rosters_ = 0;
  std::vector<std::string> media_keys_sent_to_; // who each call_media_key went to, in order
  std::vector<std::string> invites_sent_to_;    // who each call_invite went to, in order
  std::vector<std::string> removes_sent_to_;    // who each call_remove went to, in order
  std::vector<std::string> rosters_sent_to_;    // who each call_roster went to, in order
  std::string last_sent_roster_payload_;
  std::string last_sent_key_payload_;
  std::string last_sent_remove_payload_;
  /** Who the calls asked to get our relay grant, in order. */
  std::vector<std::string> granted_;
  /** CallEnded put on the wire. */
  int sent_ended_ = 0;
  /** `urgent` of every CallInvite put on the wire, in order. */
  std::vector<bool> invite_urgent_;
  std::string last_sent_invite_payload_;
  std::vector<ThreadMessage> summaries_;
  /** Each group call that rang here unanswered and undeclined, as the device told the app (thread, video). */
  std::vector<std::pair<std::string, bool>> missed_group_calls_;
  /** V062: bind the group standing port (set before SetUp); the roster it reads; whether one is held here. */
  bool with_group_standing_ = false;
  bool holds_roster_ = true;
  std::map<std::string, SessionGroupStanding> standings_;
};

TEST_F(CallSessionInboundComposeTest, InboundInviteCreatesPendingAndRingingSession) {
  const std::string call_id = "call:invite-1";
  auto msg = MakeInviteMessage(call_id);
  ASSERT_TRUE(msg) << msg.error().message;

  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); })) << "inbound invite";

  auto pending = reads_->TopPendingInvite();
  ASSERT_TRUE(pending && pending->has_value());
  EXPECT_EQ((*pending)->call_id, call_id);
  EXPECT_EQ((*pending)->inviter_identity, "account:peer");
  EXPECT_EQ((*pending)->status, "pending");

  auto session = sessions_->LoadSession(call_id);
  ASSERT_TRUE(session && session->has_value());
  EXPECT_EQ((*session)->state, CallSessionState::Ringing);

  auto self = sessions_->FindParticipant(call_id, local_identity_);
  ASSERT_TRUE(self && self->has_value());
  EXPECT_EQ((*self)->state, CallParticipantState::Ringing);
}

// An invite names its sender as the inviter. One sent by account:mallory naming account:peer
// would ring as peer and make peer the call's initiator: it does not ring at all.
TEST_F(CallSessionInboundComposeTest, AnInviteNamingSomeoneElseAsTheCallerDoesNotRing) {
  const std::string call_id = "call:spoofed-inviter";
  auto msg = MakeInviteMessage(call_id); // inviter_identity "account:peer"
  ASSERT_TRUE(msg) << msg.error().message;

  (void)OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:mallory"); });

  auto pending = reads_->TopPendingInvite();
  EXPECT_FALSE(pending && pending->has_value()) << "no ring for a forged caller";
  auto session = sessions_->LoadSession(call_id);
  EXPECT_FALSE(session && session->has_value());
}

TEST_F(CallSessionInboundComposeTest, StaleInviteDroppedByRelayAge) {
  const std::string call_id = "call:stale";
  auto msg = MakeInviteMessage(call_id);
  ASSERT_TRUE(msg);

  const int64_t created = 1'000;
  const int64_t relay_now = created + kDefaultCallInviteTtlMs + kCallInviteRelayAgeSlackMs + 1;
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer", created, relay_now); }));

  auto pending = reads_->TopPendingInvite();
  ASSERT_TRUE(pending);
  EXPECT_FALSE(pending->has_value());
}

// An invite read after the call ended here (its leave came first, or a replay) rings nothing.
TEST_F(CallSessionInboundComposeTest, AReplayedInviteForACallAlreadyEndedRingsNothing) {
  const std::string call_id = "call:over";
  auto msg = MakeInviteMessage(call_id);
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->DeclineInvite(call_id); }));

  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); })); // the replay
  auto pending = reads_->TopPendingInvite();
  ASSERT_TRUE(pending);
  EXPECT_FALSE(pending->has_value());
}

/** Lets the ring of `call_id` run out, then sweeps. */
#define EXPIRE_RING_AND_SWEEP(call_id)                                      \
  do {                                                                      \
    auto pending_ = sessions_->LoadPendingInvite(call_id, local_identity_); \
    ASSERT_TRUE(pending_ && pending_->has_value());                         \
    (*pending_)->expires_at = 1;                                            \
    ASSERT_TRUE(sessions_->UpsertPendingInvite(**pending_));                \
    OnCallsOwner([&] {                                                      \
      csm_->SweepExpiredInvites();                                          \
      return Roe<void>{};                                                   \
    });                                                                     \
  } while (0)

// A group call someone else started rang here and ran out: the chat is told once, however often the sweep runs.
TEST_F(CallSessionInboundComposeTest, AGroupRingThatRunsOutIsReportedMissedOnce) {
  const std::string call_id = "call:group-ring-out";
  auto msg = MakeInviteMessage(call_id, std::nullopt, std::nullopt, "g1");
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));
  EXPIRE_RING_AND_SWEEP(call_id);
  ASSERT_EQ(missed_group_calls_.size(), 1u);
  EXPECT_EQ(missed_group_calls_[0].first, "thread:g1");
  EXPECT_FALSE(missed_group_calls_[0].second);
  OnCallsOwner([&] {
    csm_->SweepExpiredInvites();
    return Roe<void>{};
  });
  EXPECT_EQ(missed_group_calls_.size(), 1u);
}

// The "already reported" memory is for duplicates that come within moments: it keeps the most recent ones only.
TEST_F(CallSessionInboundComposeTest, TheMissedGroupRingMemoryIsBounded) {
  const size_t rings = CallSessionWorkflow::kMissedGroupRingsRemembered + 5;
  for (size_t i = 0; i < rings; ++i) {
    const std::string call_id = "call:group-bound-" + std::to_string(i);
    auto msg = MakeInviteMessage(call_id, std::nullopt, std::nullopt, "g1");
    ASSERT_TRUE(msg);
    ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));
    EXPIRE_RING_AND_SWEEP(call_id);
  }
  EXPECT_EQ(missed_group_calls_.size(), rings) << "each ring was reported once";
  size_t remembered = 0;
  OnCallsOwner([&] { remembered = device_->Workflow().MissedGroupRingsRememberedForTest(); });
  EXPECT_EQ(remembered, CallSessionWorkflow::kMissedGroupRingsRemembered);
}

TEST_F(CallSessionInboundComposeTest, AGroupRingTheOthersEndedWhileItRangIsMissed) {
  const std::string call_id = "call:group-ring-ended";
  auto msg = MakeInviteMessage(call_id, std::nullopt, std::nullopt, "g1");
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));
  CallEndedDetail ended;
  ended.call_id = call_id;
  auto detail = CallControlCodec::EncodeEnded(ended);
  ASSERT_TRUE(detail);
  auto end_msg = CallControlCodec::BuildSystemMessage("thread:g1", CallControlType::CallEnded, "Call ended", *detail,
                                                      "account:peer");
  ASSERT_TRUE(end_msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*end_msg, "account:peer"); }));
  EXPECT_EQ(missed_group_calls_.size(), 1u);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*end_msg, "account:peer"); })); // a replay
  EXPECT_EQ(missed_group_calls_.size(), 1u);
}

TEST_F(CallSessionInboundComposeTest, ADeclinedGroupRingIsNotMissed) {
  const std::string call_id = "call:group-ring-declined";
  auto msg = MakeInviteMessage(call_id, std::nullopt, std::nullopt, "g1");
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->DeclineInvite(call_id); }));
  EXPECT_TRUE(missed_group_calls_.empty());
}

TEST_F(CallSessionInboundComposeTest, AOneToOneRingThatRunsOutIsNotReportedHere) {
  const std::string call_id = "call:one-ring-out";
  auto msg = MakeInviteMessage(call_id);
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));
  EXPIRE_RING_AND_SWEEP(call_id);
  EXPECT_TRUE(missed_group_calls_.empty()) << "the caller's summary message is the 1:1 path";
}

TEST_F(CallSessionInboundComposeTest, AGroupInviteTooLateToRingIsMissedOnce) {
  const std::string call_id = "call:group-stale";
  auto msg = MakeInviteMessage(call_id, std::nullopt, std::nullopt, "g1");
  ASSERT_TRUE(msg);
  const int64_t created = 1'000;
  const int64_t relay_now = created + kDefaultCallInviteTtlMs + kCallInviteRelayAgeSlackMs + 1;
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer", created, relay_now); }));
  EXPECT_EQ(missed_group_calls_.size(), 1u);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer", created, relay_now); }));
  EXPECT_EQ(missed_group_calls_.size(), 1u) << "a replay of the invite counts nothing more";
}

TEST_F(CallSessionInboundComposeTest, DeclineClearsPendingInvite) {
  const std::string call_id = "call:decline";
  auto msg = MakeInviteMessage(call_id);
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));

  ASSERT_TRUE(OnCallsOwner([&] { return csm_->DeclineInvite(call_id); })) << "decline";
  auto pending = reads_->TopPendingInvite();
  ASSERT_TRUE(pending);
  EXPECT_FALSE(pending->has_value());
  EXPECT_GE(sent_control_messages_, 1);
}

// A device whose sends are refused (signed out, or offline) still declines locally: no invite left ringing for up to
// the invite's lifetime, the participant Declined, and a new call can be placed at once.
TEST_F(CallSessionInboundComposeTest, ADeclineWhoseSendIsRefusedStillClearsTheInviteAndFreesTheLine) {
  const std::string call_id = "call:decline-refused";
  auto msg = MakeInviteMessage(call_id);
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));

  fail_sends_ = true;
  const int sent_before = sent_control_messages_;
  EXPECT_TRUE(OnCallsOwner([&] { return csm_->DeclineInvite(call_id); })) << "the local decline is done";
  EXPECT_EQ(sent_control_messages_, sent_before) << "the peer was not told";

  auto pending = reads_->TopPendingInvite();
  ASSERT_TRUE(pending);
  EXPECT_FALSE(pending->has_value()) << "no invite left ringing";
  auto self = sessions_->FindParticipant(call_id, local_identity_);
  ASSERT_TRUE(self && self->has_value());
  EXPECT_EQ((*self)->state, CallParticipantState::Declined);
  auto session = sessions_->LoadSession(call_id);
  ASSERT_TRUE(session && session->has_value());
  EXPECT_EQ((*session)->state, CallSessionState::Ended);

  fail_sends_ = false;
  Thread thread;
  thread.id = "thread-dm-out";
  thread.kind = ThreadKind::Direct;
  thread.title = "Peer";
  thread.updated_at = util::NowUnixMs();
  ASSERT_TRUE(store_->UpsertThread(thread));
  auto started = OnCallsOwner([&] { return csm_->StartCall(thread.id, false, {"account:peer"}); });
  EXPECT_TRUE(started) << (started ? "" : started.error().message);
}

// V037 intents: a second Accept click is not a second accept (the accept no longer waits for the
// circuit park, so it has already gone through by the second click).
TEST_F(CallSessionInboundComposeTest, AcceptClickedDedupesWhileInFlight) {
  const std::string call_id = "call:dedupe";
  auto msg = MakeInviteMessage(call_id);
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));
  ASSERT_TRUE(keys_->PutEpochKey(call_id, 1, TestMediaKey()));
  int parks = 0;
  device_->NodePorts().park_circuit = ([&](int /*timeout_ms*/, std::function<void(bool)> /*done*/) { ++parks; });

  OnCallsOwner([&] { return csm_->Apply(CallLifecycleEvent::AcceptClicked, {}); }); // the ring's call
  OnCallsOwner([&] { return csm_->Apply(CallLifecycleEvent::AcceptClicked, call_id); });
  AppRuntime::RunAllOwnerTasks();
  EXPECT_EQ(parks, 1) << "the second click started no second accept";
  EXPECT_TRUE(device_->AcceptingCallId().empty());
  EXPECT_NE(device_->Live().Phase(), CallPhase::Ringing);
  EXPECT_TRUE(device_->LastError().empty()) << device_->LastError();
}

// Accept asks for the circuit park but does not wait for it: a seed silently gone held every
// answer for the whole park (≤ 12 s). The accept commits at once; the park lands when it lands.
TEST_F(CallSessionInboundComposeTest, AcceptParksWithoutWaitingForThePark) {
  const std::string call_id = "call:park";
  auto msg = MakeInviteMessage(call_id);
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));
  ASSERT_TRUE(keys_->PutEpochKey(call_id, 1, TestMediaKey()));

  std::function<void(bool)> park_done;
  device_->NodePorts().park_circuit =
      ([&](int /*timeout_ms*/, std::function<void(bool)> done) { park_done = std::move(done); });
  const Roe<void> accepted = OnCallsOwner([&] { return csm_->AcceptInvite(call_id); });
  AppRuntime::RunAllOwnerTasks();
  ASSERT_TRUE(park_done) << "accept asked for the circuit park";
  EXPECT_TRUE(accepted) << accepted.error().message; // the accept does not wait for the park
  auto self = sessions_->FindParticipant(call_id, local_identity_);
  ASSERT_TRUE(self && self->has_value());
  EXPECT_EQ((*self)->state, CallParticipantState::Joined);
  EXPECT_GE(sent_control_messages_, 1) << "CallAccept sent before the park answered";

  OnCallsOwner([&] { park_done(false); }); // a late (failed) park changes nothing
  AppRuntime::RunAllOwnerTasks();
  self = sessions_->FindParticipant(call_id, local_identity_);
  ASSERT_TRUE(self && self->has_value());
  EXPECT_EQ((*self)->state, CallParticipantState::Joined);
}

TEST_F(CallSessionInboundComposeTest, InviteAcceptLeaveProductCompose) {
  // B-CALL-DIRECT product glue: Invite → AcceptClicked → media → Leave → Idle.
  const std::string call_id = "call:compose";
  auto msg = MakeInviteMessage(call_id);
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));
  ASSERT_TRUE(keys_->PutEpochKey(call_id, 1, TestMediaKey()));

  OnCallsOwner([&] { return csm_->Apply(CallLifecycleEvent::InviteSeen, call_id); });
  EXPECT_EQ(device_->Live().Phase(), CallPhase::Ringing);

  OnCallsOwner([&] { return csm_->Apply(CallLifecycleEvent::AcceptClicked, call_id); });
  // The accept runs on the calls owner at once (no park here): the ring is gone, the call connecting.
  EXPECT_NE(device_->Live().Phase(), CallPhase::Ringing);
  EXPECT_NE(device_->Live().Phase(), CallPhase::Idle);

  DrainUntil([&]() {
    return device_->Live().Phase() == CallPhase::JoinedLocal || device_->Live().Phase() == CallPhase::MediaConnecting ||
           device_->Live().Phase() == CallPhase::InCall || media_->IsActive();
  });

  EXPECT_NE(device_->Live().Phase(), CallPhase::Accepting) << device_->LastError();
  EXPECT_NE(device_->Live().Phase(), CallPhase::Ringing) << device_->LastError();
  EXPECT_TRUE(device_->Live().MediaAttempted(call_id));

  auto active = reads_->ActiveLocalCall();
  ASSERT_TRUE(active && active->has_value());
  EXPECT_EQ((*active)->call_id, call_id);

  // Duplicate invite while Joined must not demote to Ringing.
  auto again = MakeInviteMessage(call_id);
  ASSERT_TRUE(again);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*again, "account:peer"); }));
  auto self = sessions_->FindParticipant(call_id, local_identity_);
  ASSERT_TRUE(self && self->has_value());
  EXPECT_EQ((*self)->state, CallParticipantState::Joined);

  OnCallsOwner([&] { return csm_->Apply(CallLifecycleEvent::LeaveClicked, call_id); });
  EXPECT_EQ(device_->Live().Phase(), CallPhase::Idle);
  DrainUntil([&]() {
    auto session = sessions_->LoadSession(call_id);
    return session && session->has_value() && (*session)->state == CallSessionState::Ended;
  });

  auto session = sessions_->LoadSession(call_id);
  ASSERT_TRUE(session && session->has_value());
  EXPECT_EQ((*session)->state, CallSessionState::Ended);

  DrainUntil([&]() {
    auto after = reads_->ActiveLocalCall();
    return after && !after->has_value();
  });
  auto after = reads_->ActiveLocalCall();
  ASSERT_TRUE(after);
  EXPECT_FALSE(after->has_value());
}

TEST_F(CallSessionInboundComposeTest, InviteAcceptLeaveKCycleTeardown) {
  // B-TEARDOWN: Leave→Idle then a second Invite→Accept→Leave must succeed (no orphan bind).
  RunAnswererInviteAcceptLeave("call:cycle-1");
  ASSERT_EQ(device_->Live().Phase(), CallPhase::Idle);
  EXPECT_FALSE(device_->Seat().IsBound("call:cycle-1"));

  RunAnswererInviteAcceptLeave("call:cycle-2");
  ASSERT_EQ(device_->Live().Phase(), CallPhase::Idle);
  auto after = reads_->ActiveLocalCall();
  ASSERT_TRUE(after);
  EXPECT_FALSE(after->has_value());
}

TEST_F(CallSessionInboundComposeTest, WireSkewStaleInviteDropped) {
  const std::string call_id = "call:wire-stale";
  const int64_t expires = util::NowUnixMs() - kCallInviteWireSkewSlackMs - 1;
  auto msg = MakeInviteMessage(call_id, expires);
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));

  auto pending = reads_->TopPendingInvite();
  ASSERT_TRUE(pending);
  EXPECT_FALSE(pending->has_value());
}

TEST_F(CallSessionInboundComposeTest, InboundCallEndedEndsActiveSession) {
  const std::string call_id = "call:ended";
  CallSession session;
  session.call_id = call_id;
  session.origin_thread_id = "thread:1";
  session.media_mode = CallMediaMode::Voice;
  session.state = CallSessionState::Active;
  session.created_at = util::NowUnixMs();
  session.media_epoch = 1;
  session.media_key_id = "mk:1";
  ASSERT_TRUE(sessions_->UpsertSession(session));
  CallParticipant local;
  local.call_id = call_id;
  local.identity = local_identity_;
  local.state = CallParticipantState::Joined;
  local.joined_at = session.created_at;
  ASSERT_TRUE(sessions_->UpsertParticipant(local));
  CallParticipant peer; // the peer who ends it is in the call
  peer.call_id = call_id;
  peer.identity = "account:peer";
  peer.state = CallParticipantState::Joined;
  peer.joined_at = session.created_at;
  ASSERT_TRUE(sessions_->UpsertParticipant(peer));

  device_->LiveCallsForTest().AdmitPlaced(call_id, {"account:peer"}); // as StartCall does
  OnCallsOwner([&] { device_->LiveCallsForTest().NoteOutboundStarted(call_id); });
  OnCallsOwner([&] { device_->LiveCallsForTest().NoteMediaConnected(call_id); });
  ASSERT_EQ(device_->Live().Phase(), CallPhase::InCall);

  CallEndedDetail ended;
  ended.call_id = call_id;
  ended.duration_ms = 1500;
  auto detail = CallControlCodec::EncodeEnded(ended);
  ASSERT_TRUE(detail);
  auto msg = CallControlCodec::BuildSystemMessage("thread:1", CallControlType::CallEnded, "Call ended", *detail,
                                                  "account:peer");
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));

  auto loaded = sessions_->LoadSession(call_id);
  ASSERT_TRUE(loaded && loaded->has_value());
  EXPECT_EQ((*loaded)->state, CallSessionState::Ended);
  EXPECT_EQ(device_->Live().Phase(), CallPhase::Idle)
      << "CallEnded → EndCallLocal must Apply RemoteEnded (no local LeaveClicked)";
  EXPECT_TRUE(ShownCallId().empty());
}

TEST_F(CallSessionInboundComposeTest, InboundAcceptAsOffererSchedulesDirectMedia) {
  // B-CALL-DIRECT offerer glue only: inbound CallAccept → schedule_start(..., offerer=true)
  // + session/peer Joined. Do not drive Bridge BeginSession / StartDuplex / Connect grace —
  // those belong to Bridge/engine tests (and TearDown must not inherit an armed Connect).
  const std::string call_id = "call:offerer-accept";
  SeedOffererRingingCall(call_id);

  // The call's coordinator starts its real 1:1 path (over the fake transport): what it runs with is looked at.
  OnCallsOwner([&] { device_->LiveCallsForTest().NoteOutboundStarted(call_id); });
  device_->LiveCallsForTest().NotePath(call_id,
                                       CallMediaPath::Direct); // the call's pick arms its path (LS009 change 8)

  CallAcceptDetail accept;
  accept.call_id = call_id;
  accept.identity = "account:peer";
  accept.listen_multiaddrs = {"/ip4/10.0.0.2/tcp/4001/p2p/12D3KooWPeer"};
  accept.libp2p_peer_id = "12D3KooWPeer";
  auto detail = CallControlCodec::EncodeAccept(accept);
  ASSERT_TRUE(detail);
  auto msg = CallControlCodec::BuildSystemMessage("thread:out", CallControlType::CallAccept, "Accepted", *detail,
                                                  "account:peer");
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));

  OnCallsOwner([&] {
    CallMedia* call = device_->CallMediaOf().Find(call_id);
    ASSERT_NE(call, nullptr);
    ASSERT_NE(call->DirectIfBuilt(), nullptr) << "the 1:1 path started";
    EXPECT_TRUE(call->DirectIfBuilt()->Path().Is(LiveSessionPath::State::Connecting));
    EXPECT_EQ(device_->PairParticipant(call_id), std::optional<std::string>("account:peer"));
    call->StopMedia(); // TearDown inherits no armed connect
  });

  auto session = sessions_->LoadSession(call_id);
  ASSERT_TRUE(session && session->has_value());
  EXPECT_EQ((*session)->state, CallSessionState::Active);
  auto peer = sessions_->FindParticipant(call_id, "account:peer");
  ASSERT_TRUE(peer && peer->has_value());
  EXPECT_EQ((*peer)->state, CallParticipantState::Joined);
}

// H013: the callee's CallAccept says where it is parked, so the caller's circuit tries those first.
TEST_F(CallSessionInboundComposeTest, AcceptAdvertisesTheRelaysWeAreParkedOn) {
  const std::string call_id = "call:advertise-parked";
  OnCallsOwner([&] {
    device_->NodePorts().parked_relays = ([]() { return std::vector<std::string>{"QmRelayA", "QmRelayB"}; });
    return Roe<void>{};
  });
  auto msg = MakeInviteMessage(call_id);
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));
  ASSERT_TRUE(keys_->PutEpochKey(call_id, 1, TestMediaKey()));
  const Roe<void> accepted = OnCallsOwner([&] { return csm_->AcceptInvite(call_id); });
  ASSERT_TRUE(accepted) << accepted.error().message;

  auto sent = DecodeSentAccept(last_sent_accept_payload_);
  ASSERT_TRUE(sent);
  EXPECT_EQ(sent->circuit_parked, (std::vector<std::string>{"QmRelayA", "QmRelayB"}));
}

// H013: the caller keeps what the answerer advertised for the call's reach.
TEST_F(CallSessionInboundComposeTest, InboundAcceptReportsTheAnswerersParkedRelays) {
  const std::string call_id = "call:peer-parked";
  SeedOffererRingingCall(call_id);
  std::string noted_call;
  std::vector<std::string> noted_relays;
  OnCallsOwner([&] {
    device_->NodePorts().on_peer_parked_relays = ([&](const std::string& cid, const std::vector<std::string>& relays) {
      noted_call = cid;
      noted_relays = relays;
    });
    device_->LiveCallsForTest().NoteOutboundStarted(call_id);
  });

  CallAcceptDetail accept;
  accept.call_id = call_id;
  accept.identity = "account:peer";
  accept.circuit_parked = {"QmRelayC", "QmRelayD"};
  auto detail = CallControlCodec::EncodeAccept(accept);
  ASSERT_TRUE(detail);
  auto msg = CallControlCodec::BuildSystemMessage("thread:out", CallControlType::CallAccept, "Accepted", *detail,
                                                  "account:peer");
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));
  EXPECT_EQ(noted_call, call_id);
  EXPECT_EQ(noted_relays, (std::vector<std::string>{"QmRelayC", "QmRelayD"}));
}

// H013: a give-up counts only from the call's own peer.
TEST_F(CallSessionInboundComposeTest, AConnectGiveUpFromSomeoneElseIsIgnored) {
  const std::string call_id = "call:give-up-other";
  auto invite = MakeInviteMessage(call_id);
  ASSERT_TRUE(invite);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*invite, "account:peer"); }));
  CallConnectGiveUpDetail give_up;
  give_up.call_id = call_id;
  give_up.identity = "account:mallory";
  auto detail = CallControlCodec::EncodeConnectGiveUp(give_up);
  ASSERT_TRUE(detail);
  auto msg = CallControlCodec::BuildSystemMessage("thread:x", CallControlType::CallConnectGiveUp, "", *detail,
                                                  "account:mallory");
  ASSERT_TRUE(msg);
  EXPECT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:mallory"); }));
  EXPECT_TRUE(device_->Live().Find(call_id) && device_->Live().Find(call_id)->IsOpen()) << "not the peer's: ignored";
}

// video-voice-choice: callee answers an incoming video invite as voice-only. AcceptInvite must
// narrow its own session and send Accept.video_allowed=false.
TEST_F(CallSessionInboundComposeTest, VoiceOnlyAnswerNarrowsCalleeSessionAndSendsFalse) {
  const std::string call_id = "call:voice-only-narrow";
  auto msg = MakeInviteMessage(call_id, std::nullopt, /*video_allowed=*/true);
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));
  ASSERT_TRUE(keys_->PutEpochKey(call_id, 1, TestMediaKey()));

  OnCallsOwner([&] { return csm_->SetPendingAcceptVoiceOnly(true); });
  const Roe<void> accepted = OnCallsOwner([&] { return csm_->AcceptInvite(call_id); });
  EXPECT_TRUE(accepted) << accepted.error().message;

  auto session = sessions_->LoadSession(call_id);
  ASSERT_TRUE(session && session->has_value());
  EXPECT_FALSE((*session)->video_allowed);

  auto sent = DecodeSentAccept(last_sent_accept_payload_);
  ASSERT_TRUE(sent);
  ASSERT_TRUE(sent->video_allowed.has_value());
  EXPECT_FALSE(*sent->video_allowed);
}

// A voice-only accept on a call that was already voice-only writes nothing extra on the wire.
TEST_F(CallSessionInboundComposeTest, VoiceOnlyAnswerOnVoiceCallWritesNothing) {
  const std::string call_id = "call:voice-only-noop";
  auto msg = MakeInviteMessage(call_id); // voice invite (video_allowed=false)
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));
  ASSERT_TRUE(keys_->PutEpochKey(call_id, 1, TestMediaKey()));

  OnCallsOwner([&] { return csm_->SetPendingAcceptVoiceOnly(true); });
  const Roe<void> accepted = OnCallsOwner([&] { return csm_->AcceptInvite(call_id); });
  EXPECT_TRUE(accepted) << accepted.error().message;

  auto sent = DecodeSentAccept(last_sent_accept_payload_);
  ASSERT_TRUE(sent);
  EXPECT_FALSE(sent->video_allowed.has_value());

  auto session = sessions_->LoadSession(call_id);
  ASSERT_TRUE(session && session->has_value());
  EXPECT_FALSE((*session)->video_allowed);
}

// Our accept's roster fan-out is a follow-up the owner runs after the accept reported.
TEST_F(CallSessionInboundComposeTest, AcceptFansOutTheRoster) {
  const std::string call_id = "call:roster-after-accept";
  auto msg = MakeInviteMessage(call_id);
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));
  ASSERT_TRUE(keys_->PutEpochKey(call_id, 1, TestMediaKey()));
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->AcceptInvite(call_id); }));
  DrainUntil([&] { return sent_rosters_ > 0; }, 500);
  EXPECT_GT(sent_rosters_, 0);
}

// Answering a call grants the caller (and anyone joined in it), so its signaling to us is a contact's on our relay, not
// a stranger's held to 3 an hour (the lab's stranger calls, grown calls).
TEST_F(CallSessionInboundComposeTest, AnsweringACallGrantsTheCaller) {
  const std::string call_id = "call:grant-on-answer";
  auto msg = MakeInviteMessage(call_id);
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));
  EXPECT_TRUE(granted_.empty()) << "ringing grants nobody: the call is not answered yet";
  ASSERT_TRUE(keys_->PutEpochKey(call_id, 1, TestMediaKey()));
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->AcceptInvite(call_id); }));
  EXPECT_NE(std::find(granted_.begin(), granted_.end(), "account:peer"), granted_.end());
  EXPECT_EQ(std::find(granted_.begin(), granted_.end(), local_identity_), granted_.end()) << "never ourselves";
}

// Someone joining a call we are in is granted — its own accept, or its own roster saying it joined; a roster's word
// about third parties grants nobody.
TEST_F(CallSessionInboundComposeTest, SomeoneJoiningACallWeAreInIsGrantedByItsOwnWordOnly) {
  const std::string call_id = "call:grant-on-join";
  SeedOffererRingingCall(call_id);
  OnCallsOwner([&] { device_->LiveCallsForTest().NoteOutboundStarted(call_id); });
  CallAcceptDetail accept;
  accept.call_id = call_id;
  accept.identity = "account:peer";
  accept.libp2p_peer_id = "12D3KooWPeer";
  auto accept_detail = CallControlCodec::EncodeAccept(accept);
  ASSERT_TRUE(accept_detail);
  auto accepted = CallControlCodec::BuildSystemMessage("thread:out", CallControlType::CallAccept, "Accepted",
                                                       *accept_detail, "account:peer");
  ASSERT_TRUE(accepted);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*accepted, "account:peer"); }));
  EXPECT_EQ(granted_, std::vector<std::string>{"account:peer"}) << "the callee answered our call";

  // Someone in the call invited Carol (their roster made her a ringing participant here); she joined, and her
  // roster, sent by her, names her and us joined, and Dave.
  CallParticipant carol;
  carol.call_id = call_id;
  carol.identity = "account:carol";
  carol.state = CallParticipantState::Ringing;
  ASSERT_TRUE(sessions_->UpsertParticipant(carol));
  CallRosterDetail roster;
  roster.call_id = call_id;
  for (const std::string& who :
       {local_identity_, std::string("account:peer"), std::string("account:carol"), std::string("account:dave")}) {
    CallRosterEntry entry;
    entry.identity = who;
    entry.state = CallParticipantState::Joined;
    roster.participants.push_back(entry);
  }
  auto detail = CallControlCodec::EncodeRoster(roster);
  ASSERT_TRUE(detail);
  auto from_carol = CallControlCodec::BuildSystemMessage("thread:out", CallControlType::CallRoster, "Call roster",
                                                         *detail, "account:carol");
  ASSERT_TRUE(from_carol);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*from_carol, "account:carol"); }));
  EXPECT_EQ(granted_, (std::vector<std::string>{"account:peer", "account:carol"}))
      << "Carol, by her own roster; not Dave, whom only her roster names";
}

// DropFollowUps (hub teardown, before the store and delivery go) drops a roster fan-out the accept already reported but
// the owner has not run yet.
TEST_F(CallSessionInboundComposeTest, DropFollowUpsDropsAQueuedRosterFanOut) {
  const std::string call_id = "call:roster-dropped";
  auto msg = MakeInviteMessage(call_id);
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));
  ASSERT_TRUE(keys_->PutEpochKey(call_id, 1, TestMediaKey()));
  bool accepted = false;
  OnCallsOwner([&] {
    accepted = static_cast<bool>(csm_->AcceptInvite(call_id));
    device_->DropFollowUps(); // the roster follow-up is queued, not yet run
  });
  DrainUntil([] { return false; }, 200);
  ASSERT_TRUE(accepted);
  EXPECT_EQ(sent_rosters_, 0) << "a roster queued before DropFollowUps still ran";
}

// A normal (video) accept on a video invite leaves the field unset and keeps video_allowed=true.
TEST_F(CallSessionInboundComposeTest, VideoAnswerLeavesFieldUnset) {
  const std::string call_id = "call:video-answer-normal";
  auto msg = MakeInviteMessage(call_id, std::nullopt, /*video_allowed=*/true);
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));
  ASSERT_TRUE(keys_->PutEpochKey(call_id, 1, TestMediaKey()));

  const Roe<void> accepted = OnCallsOwner([&] { return csm_->AcceptInvite(call_id); });
  EXPECT_TRUE(accepted) << accepted.error().message;

  auto sent = DecodeSentAccept(last_sent_accept_payload_);
  ASSERT_TRUE(sent);
  EXPECT_FALSE(sent->video_allowed.has_value());

  auto session = sessions_->LoadSession(call_id);
  ASSERT_TRUE(session && session->has_value());
  EXPECT_TRUE((*session)->video_allowed);
}

// Caller side: a 1:1 outgoing video call whose remote answers voice-only narrows the caller's
// session too (VideoAllowedForCall flips false).
TEST_F(CallSessionInboundComposeTest, CallerNarrowsOnVoiceOnlyAccept) {
  const std::string call_id = "call:caller-narrow";
  SeedOffererRingingCall(call_id, /*video_allowed=*/true);

  CallAcceptDetail accept;
  accept.call_id = call_id;
  accept.identity = "account:peer";
  accept.listen_multiaddrs = {"/ip4/10.0.0.2/tcp/4001/p2p/12D3KooWPeer"};
  accept.libp2p_peer_id = "12D3KooWPeer";
  accept.video_allowed = false;
  auto detail = CallControlCodec::EncodeAccept(accept);
  ASSERT_TRUE(detail);
  auto msg = CallControlCodec::BuildSystemMessage("thread:out", CallControlType::CallAccept, "Accepted", *detail,
                                                  "account:peer");
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));

  auto video_allowed = reads_->VideoAllowedForCall(call_id);
  ASSERT_TRUE(video_allowed && video_allowed->has_value());
  EXPECT_FALSE(**video_allowed);
}

// A roster from the peer is built from ITS view of the call and can arrive late over the relay
// (device test 2026-09-28: the callee's accept-time roster, listing both cameras off, reached the
// caller 2 s after the caller's camera auto-enabled). Our own entry in it is stale by definition —
// only we know our camera/mic — so it must never overwrite our own participant row.
TEST_F(CallSessionInboundComposeTest, PeerRosterNeverOverwritesOwnMediaState) {
  const std::string call_id = "call:roster-self";
  SeedOffererRingingCall(call_id, /*video_allowed=*/true);
  auto self_row = sessions_->FindParticipant(call_id, local_identity_);
  ASSERT_TRUE(self_row && self_row->has_value());
  CallParticipant self = **self_row;
  self.media.video_enabled = true;
  self.media.audio_muted = false;
  ASSERT_TRUE(sessions_->UpsertParticipant(self));

  CallRosterDetail roster;
  roster.call_id = call_id;
  CallRosterEntry stale_self;
  stale_self.identity = local_identity_;
  stale_self.state = CallParticipantState::Joined;
  stale_self.video_enabled = false;
  stale_self.audio_muted = true;
  CallRosterEntry peer;
  peer.identity = "account:peer";
  peer.state = CallParticipantState::Joined;
  peer.video_enabled = true;
  roster.participants = {stale_self, peer};
  auto detail = CallControlCodec::EncodeRoster(roster);
  ASSERT_TRUE(detail);
  auto msg = CallControlCodec::BuildSystemMessage("thread:out", CallControlType::CallRoster, "Call roster", *detail,
                                                  "account:peer");
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));

  auto after = sessions_->FindParticipant(call_id, local_identity_);
  ASSERT_TRUE(after && after->has_value());
  EXPECT_TRUE((*after)->media.video_enabled) << "own camera state came from a stale peer roster";
  EXPECT_FALSE((*after)->media.audio_muted) << "own mute state came from a stale peer roster";
  auto peer_row = sessions_->FindParticipant(call_id, "account:peer");
  ASSERT_TRUE(peer_row && peer_row->has_value());
  EXPECT_TRUE((*peer_row)->media.video_enabled) << "the peer's own entry still applies";
}

// A replayed Accept without the field (relay retransmit) must never re-widen an already-narrowed
// call; a fresh call whose Accept never carries the field stays at the caller's original choice.
TEST_F(CallSessionInboundComposeTest, CallerIgnoresMissingFieldAndNeverRewidens) {
  const std::string call_id = "call:caller-replay";
  SeedOffererRingingCall(call_id, /*video_allowed=*/true);

  CallAcceptDetail narrow_accept;
  narrow_accept.call_id = call_id;
  narrow_accept.identity = "account:peer";
  narrow_accept.video_allowed = false;
  auto narrow_detail = CallControlCodec::EncodeAccept(narrow_accept);
  ASSERT_TRUE(narrow_detail);
  auto narrow_msg = CallControlCodec::BuildSystemMessage("thread:out", CallControlType::CallAccept, "Accepted",
                                                         *narrow_detail, "account:peer");
  ASSERT_TRUE(narrow_msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*narrow_msg, "account:peer"); }));
  auto after_narrow = reads_->VideoAllowedForCall(call_id);
  ASSERT_TRUE(after_narrow && after_narrow->has_value());
  ASSERT_FALSE(**after_narrow);

  CallAcceptDetail replay_accept; // relay replay of the same Accept, missing the field this time
  replay_accept.call_id = call_id;
  replay_accept.identity = "account:peer";
  auto replay_detail = CallControlCodec::EncodeAccept(replay_accept);
  ASSERT_TRUE(replay_detail);
  auto replay_msg = CallControlCodec::BuildSystemMessage("thread:out", CallControlType::CallAccept, "Accepted",
                                                         *replay_detail, "account:peer");
  ASSERT_TRUE(replay_msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*replay_msg, "account:peer"); }));
  auto after_replay = reads_->VideoAllowedForCall(call_id);
  ASSERT_TRUE(after_replay && after_replay->has_value());
  EXPECT_FALSE(**after_replay) << "a replayed Accept without video_allowed must not re-widen the call";

  const std::string call_id2 = "call:caller-fresh";
  SeedOffererRingingCall(call_id2, /*video_allowed=*/true);
  CallAcceptDetail plain_accept;
  plain_accept.call_id = call_id2;
  plain_accept.identity = "account:peer";
  auto plain_detail = CallControlCodec::EncodeAccept(plain_accept);
  ASSERT_TRUE(plain_detail);
  auto plain_msg = CallControlCodec::BuildSystemMessage("thread:out", CallControlType::CallAccept, "Accepted",
                                                        *plain_detail, "account:peer");
  ASSERT_TRUE(plain_msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*plain_msg, "account:peer"); }));
  auto fresh_video_allowed = reads_->VideoAllowedForCall(call_id2);
  ASSERT_TRUE(fresh_video_allowed && fresh_video_allowed->has_value());
  EXPECT_TRUE(**fresh_video_allowed);
}

// A group call (≥2 invitees): a voice-only Accept from one invitee must only affect that
// participant, never the call-wide video_allowed the caller set.
TEST_F(CallSessionInboundComposeTest, GroupVoiceAnswerDoesNotNarrowCaller) {
  const std::string call_id = "call:group-voice-answer";
  CallSession session;
  session.call_id = call_id;
  session.origin_thread_id = "thread:out";
  session.origin_group_id = "group:out"; // started from a group thread
  session.media_mode = CallMediaMode::Voice;
  session.video_allowed = true;
  session.state = CallSessionState::Ringing;
  session.created_at = util::NowUnixMs();
  session.media_epoch = 1;
  session.media_key_id = "mk:1";
  ASSERT_TRUE(sessions_->UpsertSession(session));
  CallParticipant self;
  self.call_id = call_id;
  self.identity = local_identity_;
  self.state = CallParticipantState::Joined;
  self.joined_at = session.created_at;
  ASSERT_TRUE(sessions_->UpsertParticipant(self));
  CallParticipant peer1;
  peer1.call_id = call_id;
  peer1.identity = "account:peer1";
  peer1.state = CallParticipantState::Ringing;
  ASSERT_TRUE(sessions_->UpsertParticipant(peer1));
  CallParticipant peer2;
  peer2.call_id = call_id;
  peer2.identity = "account:peer2";
  peer2.state = CallParticipantState::Ringing;
  ASSERT_TRUE(sessions_->UpsertParticipant(peer2));
  device_->LiveCallsForTest().AdmitPlaced(call_id, {"account:peer1", "account:peer2"}); // as StartCall does
  ASSERT_TRUE(keys_->PutEpochKey(call_id, 1, TestMediaKey()));

  CallAcceptDetail accept;
  accept.call_id = call_id;
  accept.identity = "account:peer1";
  accept.video_allowed = false;
  auto detail = CallControlCodec::EncodeAccept(accept);
  ASSERT_TRUE(detail);
  auto msg = CallControlCodec::BuildSystemMessage("thread:out", CallControlType::CallAccept, "Accepted", *detail,
                                                  "account:peer1");
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer1"); }));

  auto video_allowed = reads_->VideoAllowedForCall(call_id);
  ASSERT_TRUE(video_allowed && video_allowed->has_value());
  EXPECT_TRUE(**video_allowed) << "voice-only Accept from one of >=2 invitees must not narrow the whole call";
}

// Narrowing keys on the call's origin, not the live row count. A group-thread call with a single invitee (2 rows) stays
// video-allowed; a direct call still narrows after the caller added a guest (3 rows) before the voice-only accept
// arrived — both sides then agree.
TEST_F(CallSessionInboundComposeTest, VoiceAnswerNarrowingFollowsTheCallOrigin) {
  const std::string group_call = "call:group-one-invitee";
  SeedOffererRingingCall(group_call, /*video_allowed=*/true);
  auto group_session = sessions_->LoadSession(group_call);
  ASSERT_TRUE(group_session && group_session->has_value());
  (*group_session)->origin_group_id = "group:out";
  ASSERT_TRUE(sessions_->UpsertSession(**group_session));

  const std::string direct_call = "call:direct-with-guest";
  SeedOffererRingingCall(direct_call, /*video_allowed=*/true);
  CallParticipant guest;
  guest.call_id = direct_call;
  guest.identity = "account:guest";
  guest.state = CallParticipantState::Ringing;
  ASSERT_TRUE(sessions_->UpsertParticipant(guest));

  for (const std::string& call_id : {group_call, direct_call}) {
    CallAcceptDetail accept;
    accept.call_id = call_id;
    accept.identity = "account:peer";
    accept.video_allowed = false;
    auto detail = CallControlCodec::EncodeAccept(accept);
    ASSERT_TRUE(detail);
    auto msg = CallControlCodec::BuildSystemMessage("thread:out", CallControlType::CallAccept, "Accepted", *detail,
                                                    "account:peer");
    ASSERT_TRUE(msg);
    ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));
  }
  auto group_allowed = reads_->VideoAllowedForCall(group_call);
  ASSERT_TRUE(group_allowed && group_allowed->has_value());
  EXPECT_TRUE(**group_allowed) << "a group-thread call is never narrowed call-wide";
  auto direct_allowed = reads_->VideoAllowedForCall(direct_call);
  ASSERT_TRUE(direct_allowed && direct_allowed->has_value());
  EXPECT_FALSE(**direct_allowed) << "a direct call narrows even with a guest already invited";
}

TEST_F(CallSessionInboundComposeTest, AKeylessInviteCannotConnect) {
  // LS009 change 2: the key rides the invite. An invite without one (an older app whose key store failed) has none
  // coming: answering it fails the connect at once, which ends the call (LS009 change 1), and a key sent later as
  // CallMediaKey starts nothing.
  const std::string call_id = "call:media-key";
  auto msg = MakeInviteMessage(call_id);
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));

  OnCallsOwner([&] { return csm_->Apply(CallLifecycleEvent::InviteSeen, call_id); });
  OnCallsOwner([&] { return csm_->Apply(CallLifecycleEvent::AcceptClicked, call_id); });
  const auto ended = [&]() {
    const LiveCall* call = device_->Live().Find(call_id);
    return call && call->State() == LiveCallState::Ended;
  };
  DrainUntil(ended);
  ASSERT_TRUE(ended());
  const LiveCall* call = device_->Live().Find(call_id);
  EXPECT_EQ(call->EndReason(), LiveCallEndReason::MediaUnavailable);
  ASSERT_TRUE(call->Failure()) << "its end record";
  EXPECT_EQ(device_->Live().LastFailed(), call);
  EXPECT_FALSE(media_->IsActive());

  CallMediaKeyDetail key_detail;
  key_detail.call_id = call_id;
  key_detail.media_epoch = 1;
  key_detail.media_key_id = "mk:1";
  key_detail.media_key_b64 = Base64Encode(TestMediaKey());
  auto key_json = CallControlCodec::EncodeMediaKey(key_detail);
  ASSERT_TRUE(key_json);
  auto key_msg = CallControlCodec::BuildSystemMessage("thread:inbox", CallControlType::CallMediaKey, "Media key",
                                                      *key_json, "account:peer");
  ASSERT_TRUE(key_msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*key_msg, "account:peer"); }));
  DrainUntil([&]() { return media_->IsActive(); }, 500);
  EXPECT_FALSE(media_->IsActive()) << "a late key starts nothing";
  auto session = sessions_->LoadSession(call_id);
  ASSERT_TRUE(session && session->has_value());
  EXPECT_EQ((*session)->state, CallSessionState::Ended) << "the call's row ended with it";
}

TEST_F(CallSessionInboundComposeTest, InboundPeerLeaveEndsActiveOneToOne) {
  const std::string call_id = "call:peer-leave";
  CallSession session;
  session.call_id = call_id;
  session.origin_thread_id = "thread:1";
  session.media_mode = CallMediaMode::Voice;
  session.state = CallSessionState::Active;
  session.created_at = util::NowUnixMs();
  session.media_epoch = 1;
  session.media_key_id = "mk:1";
  ASSERT_TRUE(sessions_->UpsertSession(session));

  CallParticipant local;
  local.call_id = call_id;
  local.identity = local_identity_;
  local.state = CallParticipantState::Joined;
  local.joined_at = session.created_at;
  ASSERT_TRUE(sessions_->UpsertParticipant(local));
  CallParticipant peer;
  peer.call_id = call_id;
  peer.identity = "account:peer";
  peer.state = CallParticipantState::Joined;
  peer.joined_at = session.created_at;
  ASSERT_TRUE(sessions_->UpsertParticipant(peer));

  device_->LiveCallsForTest().AdmitPlaced(call_id, {"account:peer"}); // as StartCall does
  OnCallsOwner([&] { device_->LiveCallsForTest().NoteOutboundStarted(call_id); });
  OnCallsOwner([&] { device_->LiveCallsForTest().NoteMediaConnected(call_id); });
  ASSERT_EQ(device_->Live().Phase(), CallPhase::InCall);
  ASSERT_EQ(ShownCallId(), call_id);

  CallLeaveDetail leave;
  leave.call_id = call_id;
  leave.identity = "account:peer";
  auto detail = CallControlCodec::EncodeLeave(leave);
  ASSERT_TRUE(detail);
  auto msg =
      CallControlCodec::BuildSystemMessage("thread:1", CallControlType::CallLeave, "Left", *detail, "account:peer");
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));

  auto loaded = sessions_->LoadSession(call_id);
  ASSERT_TRUE(loaded && loaded->has_value());
  EXPECT_EQ((*loaded)->state, CallSessionState::Ended);
  EXPECT_EQ(device_->Live().Phase(), CallPhase::Idle)
      << "peer Leave → EndCallLocal must Apply RemoteEnded (no local LeaveClicked)";
  EXPECT_TRUE(ShownCallId().empty());
  EXPECT_FALSE((device_->Live().Phase() != CallPhase::Idle));
}

TEST_F(CallSessionInboundComposeTest, AcceptSecondInviteEndsPriorActiveCall) {
  // B-CONFLICT product glue: Accept B while Joined on A ends A via LeaveCallIfActiveExcept.
  const std::string call_a = "call:conflict-a";
  const std::string call_b = "call:conflict-b";

  auto msg_a = MakeInviteMessage(call_a);
  ASSERT_TRUE(msg_a);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg_a, "account:peer"); }));
  ASSERT_TRUE(keys_->PutEpochKey(call_a, 1, TestMediaKey()));
  OnCallsOwner([&] { return csm_->Apply(CallLifecycleEvent::InviteSeen, call_a); });
  OnCallsOwner([&] { return csm_->Apply(CallLifecycleEvent::AcceptClicked, call_a); });
  DrainUntil([&]() {
    auto active = reads_->ActiveLocalCall();
    // Wait for AcceptInvite UI completion — reduces SQLITE_BUSY vs concurrent invite B upsert.
    return active && active->has_value() && (*active)->call_id == call_a &&
           device_->Live().Phase() != CallPhase::Accepting;
  });
  ASSERT_TRUE(reads_->ActiveLocalCall()->has_value());

  auto msg_b = MakeInviteMessage(call_b);
  ASSERT_TRUE(msg_b);
  {
    auto applied_b = OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg_b, "account:peer"); });
    ASSERT_TRUE(applied_b) << (applied_b ? "" : applied_b.error().message);
  }
  ASSERT_TRUE(keys_->PutEpochKey(call_b, 1, TestMediaKey()));
  OnCallsOwner([&] { return csm_->Apply(CallLifecycleEvent::InviteSeen, call_b); });
  OnCallsOwner([&] { return csm_->Apply(CallLifecycleEvent::AcceptClicked, call_b); });
  DrainUntil([&]() {
    auto active = reads_->ActiveLocalCall();
    return active && active->has_value() && (*active)->call_id == call_b;
  });

  auto a = sessions_->LoadSession(call_a);
  ASSERT_TRUE(a && a->has_value());
  EXPECT_EQ((*a)->state, CallSessionState::Ended);
  auto b = sessions_->LoadSession(call_b);
  ASSERT_TRUE(b && b->has_value());
  EXPECT_NE((*b)->state, CallSessionState::Ended);
  auto active = reads_->ActiveLocalCall();
  ASSERT_TRUE(active && active->has_value());
  EXPECT_EQ((*active)->call_id, call_b);
  // Ending A must not RemoteEnded-clobber Accepting/Joined B.
  EXPECT_NE(device_->Live().Phase(), CallPhase::Idle);
  EXPECT_EQ(ShownCallId(), call_b);

  OnCallsOwner([&] { return csm_->Apply(CallLifecycleEvent::LeaveClicked, call_b); });
  DrainUntil([&]() {
    auto session = sessions_->LoadSession(call_b);
    return session && session->has_value() && (*session)->state == CallSessionState::Ended;
  });
}

TEST_F(CallSessionInboundComposeTest, AbandonOrphanedCallsAfterRestartClearsJoinedAndPending) {
  const std::string call_id = "call:orphan";
  CallSession session;
  session.call_id = call_id;
  session.origin_thread_id = "thread:1";
  session.media_mode = CallMediaMode::Voice;
  session.state = CallSessionState::Active;
  session.created_at = util::NowUnixMs();
  session.media_epoch = 1;
  ASSERT_TRUE(sessions_->UpsertSession(session));
  CallParticipant local;
  local.call_id = call_id;
  local.identity = local_identity_;
  local.state = CallParticipantState::Joined;
  local.joined_at = session.created_at;
  ASSERT_TRUE(sessions_->UpsertParticipant(local));

  PendingCallInvite pending;
  pending.call_id = "call:pending-orphan";
  pending.inviter_identity = "account:peer";
  pending.invitee_identity = local_identity_;
  pending.media_mode = CallMediaMode::Voice;
  pending.origin_thread_id = "thread:2";
  pending.expires_at = util::NowUnixMs() + kDefaultCallInviteTtlMs;
  pending.created_at = util::NowUnixMs();
  pending.status = "pending";
  ASSERT_TRUE(sessions_->UpsertPendingInvite(pending));

  OnCallsOwner([&] { return csm_->AbandonOrphanedCallsAfterRestart(); });

  auto loaded = sessions_->LoadSession(call_id);
  ASSERT_TRUE(loaded && loaded->has_value());
  EXPECT_EQ((*loaded)->state, CallSessionState::Ended);
  auto top = reads_->TopPendingInvite();
  ASSERT_TRUE(top);
  EXPECT_FALSE(top->has_value());
}

TEST_F(CallSessionInboundComposeTest, SweepExpiredInvitesMarksMissed) {
  PendingCallInvite pending;
  pending.call_id = "call:expired-sweep";
  pending.inviter_identity = "account:peer";
  pending.invitee_identity = local_identity_;
  pending.media_mode = CallMediaMode::Voice;
  pending.origin_thread_id = "thread:2";
  pending.expires_at = util::NowUnixMs() - 1;
  pending.created_at = util::NowUnixMs() - 60'000;
  pending.status = "pending";
  ASSERT_TRUE(sessions_->UpsertPendingInvite(pending));

  CallSession session;
  session.call_id = pending.call_id;
  session.origin_thread_id = "thread:2";
  session.media_mode = CallMediaMode::Voice;
  session.state = CallSessionState::Ringing;
  session.created_at = pending.created_at;
  ASSERT_TRUE(sessions_->UpsertSession(session));

  device_->LiveCallsForTest().AdmitInvited(pending.call_id, {"account:peer"}); // as the inbound invite does
  OnCallsOwner([&] { return csm_->Apply(CallLifecycleEvent::InviteSeen, pending.call_id); });
  ASSERT_EQ(device_->Live().Phase(), CallPhase::Ringing);
  ASSERT_TRUE((device_->Live().Phase() != CallPhase::Idle));

  OnCallsOwner([&] { return csm_->SweepExpiredInvites(); });

  auto top = reads_->TopPendingInvite();
  ASSERT_TRUE(top);
  EXPECT_FALSE(top->has_value());
  auto self = sessions_->FindParticipant(pending.call_id, local_identity_);
  ASSERT_TRUE(self && self->has_value());
  EXPECT_EQ((*self)->state, CallParticipantState::Missed);
  auto loaded = sessions_->LoadSession(pending.call_id);
  ASSERT_TRUE(loaded && loaded->has_value());
  EXPECT_EQ((*loaded)->state, CallSessionState::Ended);
  EXPECT_EQ(device_->Live().Phase(), CallPhase::Idle)
      << "CALLS expire → Idle (no DeclineClicked); got " << CallPhaseName(device_->Live().Phase());
  EXPECT_FALSE((device_->Live().Phase() != CallPhase::Idle));
}

TEST_F(CallSessionInboundComposeTest, InboundSfuAttachIgnoredWhileDirectConnecting) {
  const std::string call_id = "call:sfu-ignored";
  auto msg = MakeInviteMessage(call_id);
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));
  ASSERT_TRUE(keys_->PutEpochKey(call_id, 1, TestMediaKey()));
  OnCallsOwner([&] { return csm_->Apply(CallLifecycleEvent::InviteSeen, call_id); });
  OnCallsOwner([&] { return csm_->Apply(CallLifecycleEvent::AcceptClicked, call_id); });
  DrainUntil([&]() { return device_->Live().MediaAttempted(call_id) || media_->IsActive(); });
  ASSERT_TRUE(device_->Live().AllowsDirectPath());

  CallSfuAttachDetail attach;
  attach.call_id = call_id;
  attach.hop_peer_id = "12D3KooWHop";
  attach.hop_multiaddr = "/ip4/10.0.0.9/tcp/4001/p2p/12D3KooWHop";
  attach.quote_id = "q:1";
  attach.publisher_stream_id = 1;
  auto detail = CallControlCodec::EncodeSfuAttach(attach);
  ASSERT_TRUE(detail);
  auto attach_msg = CallControlCodec::BuildSystemMessage("thread:inbox", CallControlType::CallSfuAttach, "SFU", *detail,
                                                         "account:peer");
  ASSERT_TRUE(attach_msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*attach_msg, "account:peer"); }));

  // V037/V038: DirectConnecting Status must not flip to hop attach.
  EXPECT_TRUE(device_->Live().AllowsDirectPath());
  EXPECT_FALSE(device_->Live().AllowsHopPath());
  EXPECT_FALSE(device_->IsSfuAttached());
}

TEST_F(CallSessionInboundComposeTest, InboundHopRefuseEndsBoundCall) {
  const std::string call_id = "call:hop-refuse";
  auto msg = MakeInviteMessage(call_id);
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));
  ASSERT_TRUE(keys_->PutEpochKey(call_id, 1, TestMediaKey()));
  OnCallsOwner([&] { return csm_->Apply(CallLifecycleEvent::InviteSeen, call_id); });
  OnCallsOwner([&] { return csm_->Apply(CallLifecycleEvent::AcceptClicked, call_id); });
  DrainUntil([&]() { return device_->Seat().IsBound(call_id) || media_->IsActive(); });
  ASSERT_TRUE(device_->Seat().IsBound(call_id) || media_->IsActive());

  CallHopRefuseDetail refuse;
  refuse.call_id = call_id;
  refuse.identity = local_identity_;
  refuse.reason = "no_shared_hop";
  refuse.message = "No shared hop";
  auto detail = CallControlCodec::EncodeHopRefuse(refuse);
  ASSERT_TRUE(detail);
  auto refuse_msg = CallControlCodec::BuildSystemMessage("thread:inbox", CallControlType::CallHopRefuse, "Refuse",
                                                         *detail, "account:peer");
  ASSERT_TRUE(refuse_msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*refuse_msg, "account:peer"); }));

  DrainUntil([&]() {
    auto session = sessions_->LoadSession(call_id);
    return session && session->has_value() && (*session)->state == CallSessionState::Ended;
  });
  auto loaded = sessions_->LoadSession(call_id);
  ASSERT_TRUE(loaded && loaded->has_value());
  EXPECT_EQ((*loaded)->state, CallSessionState::Ended);
  auto err = device_->TakeLastMediaError();
  ASSERT_TRUE(err.has_value());
  EXPECT_EQ(err->kind, CallMediaErrorKind::Other);
  EXPECT_EQ(err->message, "No shared hop");
  // The owner's sentence (V029, localized by the sender) is the user's words: the notice shows it as is. Unmarked, the
  // notice layer took it for developer text and showed the generic error — the refused guest read "Something went
  // wrong".
  EXPECT_EQ(err->user, "No shared hop");
}

// A control type this build does not know (removed, or from a newer peer) is ignored cleanly: no error, no call.
TEST_F(CallSessionInboundComposeTest, AnUnknownControlTypeIsIgnored) {
  auto known = CallControlCodec::BuildSystemMessage("thread:1", CallControlType::CallInvite, "x",
                                                    R"({"call_id":"call:x"})", "account:peer");
  ASSERT_TRUE(known);
  for (const char* type : {"call_sdp", "call_ice", "call_join", "call_from_the_future"}) {
    ThreadMessage unknown = *known;
    Object payload;
    payload.set("control_type", type);
    payload.set("detail", R"({"call_id":"call:x"})");
    unknown.payload_json = DumpJson(payload);
    EXPECT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(unknown, "account:peer"); })) << type;
  }

  auto pending = reads_->TopPendingInvite();
  ASSERT_TRUE(pending);
  EXPECT_FALSE(pending->has_value());
}

TEST_F(CallSessionInboundComposeTest, DeclineClickedClearsPendingViaLifecycle) {
  const std::string call_id = "call:decline-life";
  auto msg = MakeInviteMessage(call_id);
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));
  OnCallsOwner([&] { return csm_->Apply(CallLifecycleEvent::InviteSeen, call_id); });
  EXPECT_EQ(device_->Live().Phase(), CallPhase::Ringing);

  OnCallsOwner([&] { return csm_->Apply(CallLifecycleEvent::DeclineClicked, call_id); });
  DrainUntil([&]() {
    auto pending = reads_->TopPendingInvite();
    return pending && !pending->has_value() && device_->Live().Phase() == CallPhase::Idle;
  });
  EXPECT_TRUE(AppRuntime::DrainWorkersThenUI(std::chrono::milliseconds(2000)));
  EXPECT_EQ(device_->Live().Phase(), CallPhase::Idle);
  auto pending = reads_->TopPendingInvite();
  ASSERT_TRUE(pending);
  EXPECT_FALSE(pending->has_value());
}

TEST_F(CallSessionInboundComposeTest, InboundDeclineClearsOffererOutboundCalling) {
  // CALLS: peer Decline → offerer Idle (no local LeaveClicked / TTL wait).
  const std::string call_id = "call:inbound-decline";
  SeedOffererRingingCall(call_id);
  OnCallsOwner([&] { device_->LiveCallsForTest().NoteOutboundStarted(call_id); });
  ASSERT_EQ(device_->Live().Phase(), CallPhase::OutboundCalling);
  ASSERT_TRUE(reads_->ActiveLocalCall()->has_value());

  CallDeclineDetail decline;
  decline.call_id = call_id;
  decline.identity = "account:peer";
  auto detail = CallControlCodec::EncodeDecline(decline);
  ASSERT_TRUE(detail);
  auto msg = CallControlCodec::BuildSystemMessage("thread:out", CallControlType::CallDecline, "Declined", *detail,
                                                  "account:peer");
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));

  auto loaded = sessions_->LoadSession(call_id);
  ASSERT_TRUE(loaded && loaded->has_value());
  EXPECT_EQ((*loaded)->state, CallSessionState::Ended);
  EXPECT_EQ(device_->Live().Phase(), CallPhase::Idle) << "inbound CallDecline must EndCallLocal → RemoteEnded";
  EXPECT_TRUE(ShownCallId().empty());
  auto active = reads_->ActiveLocalCall();
  ASSERT_TRUE(active);
  EXPECT_FALSE(active->has_value());
}

TEST_F(CallSessionInboundComposeTest, InboundDeclineKeepsCallWhenOtherInviteeStillRinging) {
  // Group-shaped: one Decline must not end while another remote still rings.
  const std::string call_id = "call:decline-keep";
  SeedOffererRingingCall(call_id);
  CallParticipant other;
  other.call_id = call_id;
  other.identity = "account:other";
  other.state = CallParticipantState::Ringing;
  ASSERT_TRUE(sessions_->UpsertParticipant(other));

  OnCallsOwner([&] { device_->LiveCallsForTest().NoteOutboundStarted(call_id); });
  ASSERT_EQ(device_->Live().Phase(), CallPhase::OutboundCalling);

  CallDeclineDetail decline;
  decline.call_id = call_id;
  decline.identity = "account:peer";
  auto detail = CallControlCodec::EncodeDecline(decline);
  ASSERT_TRUE(detail);
  auto msg = CallControlCodec::BuildSystemMessage("thread:out", CallControlType::CallDecline, "Declined", *detail,
                                                  "account:peer");
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));

  auto loaded = sessions_->LoadSession(call_id);
  ASSERT_TRUE(loaded && loaded->has_value());
  EXPECT_NE((*loaded)->state, CallSessionState::Ended)
      << "first Decline must keep session while account:other still Ringing";
  EXPECT_EQ(device_->Live().Phase(), CallPhase::OutboundCalling)
      << "got phase=" << CallPhaseName(device_->Live().Phase());
  EXPECT_EQ(ShownCallId(), call_id);

  CallDeclineDetail decline_other;
  decline_other.call_id = call_id;
  decline_other.identity = "account:other";
  auto detail_other = CallControlCodec::EncodeDecline(decline_other);
  ASSERT_TRUE(detail_other);
  auto msg_other = CallControlCodec::BuildSystemMessage("thread:out", CallControlType::CallDecline, "Declined",
                                                        *detail_other, "account:other");
  ASSERT_TRUE(msg_other);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg_other, "account:other"); }));

  loaded = sessions_->LoadSession(call_id);
  ASSERT_TRUE(loaded && loaded->has_value());
  EXPECT_EQ((*loaded)->state, CallSessionState::Ended);
  EXPECT_EQ(device_->Live().Phase(), CallPhase::Idle);
}

TEST_F(CallSessionInboundComposeTest, InboundVideoRefreshHonoredOnlyWhenJoinedActive) {
  const std::string call_id = "call:vref";
  // Wrong call / not joined → no-op success.
  CallVideoRefreshDetail refresh;
  refresh.call_id = call_id;
  refresh.identity = local_identity_;
  auto detail = CallControlCodec::EncodeVideoRefresh(refresh);
  ASSERT_TRUE(detail);
  auto msg = CallControlCodec::BuildSystemMessage("thread:1", CallControlType::CallVideoRefresh, "IDR", *detail,
                                                  "account:peer");
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));

  auto invite = MakeInviteMessage(call_id);
  ASSERT_TRUE(invite);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*invite, "account:peer"); }));
  ASSERT_TRUE(keys_->PutEpochKey(call_id, 1, TestMediaKey()));
  OnCallsOwner([&] { return csm_->Apply(CallLifecycleEvent::InviteSeen, call_id); });
  OnCallsOwner([&] { return csm_->Apply(CallLifecycleEvent::AcceptClicked, call_id); });
  DrainUntil([&]() { return media_->IsActive() || device_->Live().MediaAttempted(call_id); });

  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));
}

TEST_F(CallSessionInboundComposeTest, InboundSfuAttachFailedDispatched) {
  const std::string call_id = "call:sfu-fail";
  SeedOffererRingingCall(call_id);
  OnCallsOwner([&] { device_->LiveCallsForTest().NoteOutboundStarted(call_id); });

  CallSfuAttachFailedDetail fail;
  fail.call_id = call_id;
  fail.identity = "account:peer";
  fail.failed_hop_peer_id = "12D3KooWHop";
  fail.error = "attach_failed";
  auto detail = CallControlCodec::EncodeSfuAttachFailed(fail);
  ASSERT_TRUE(detail);
  auto msg = CallControlCodec::BuildSystemMessage("thread:out", CallControlType::CallSfuAttachFailed, "fail", *detail,
                                                  "account:peer");
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));
}

TEST_F(CallSessionInboundComposeTest, StartCallOutboundCreatesSessionAndInvite) {
  Thread thread;
  // Windows: thread id is a directory name under threads/ — no ':' (illegal path char).
  thread.id = "thread-dm-out";
  thread.kind = ThreadKind::Direct;
  thread.title = "Peer";
  thread.updated_at = util::NowUnixMs();
  ASSERT_TRUE(store_->UpsertThread(thread));

  auto started = OnCallsOwner([&] { return csm_->StartCall(thread.id, false, {"account:peer"}); });
  ASSERT_TRUE(started) << started.error().message;
  EXPECT_FALSE(started->call_id.empty());
  EXPECT_EQ(started->state, CallSessionState::Ringing);
  EXPECT_EQ(started->origin_thread_id, thread.id);

  auto self = sessions_->FindParticipant(started->call_id, local_identity_);
  ASSERT_TRUE(self && self->has_value());
  EXPECT_EQ((*self)->state, CallParticipantState::Joined);
  EXPECT_GE(sent_control_messages_, 1);
  EXPECT_EQ(invite_urgent_, std::vector<bool>{true}) << "an ordinary invite wakes the peer";
  auto key = keys_->LoadEpochKey(started->call_id, 1);
  ASSERT_TRUE(key && key->has_value());
}

/** The `detail` of a sent call-control message's payload. */
std::string DetailOf(const std::string& payload_json) {
  auto payload = TryParseObject(payload_json);
  return payload ? payload->getString("detail").value_or("") : std::string();
}

// V070 1: the caller parks at the tap and names where on its 1:1 invite; the park is renewed while the call rings and
// stops at the ring's end (here the caller's own cancel).
TEST_F(CallSessionInboundComposeTest, TheCallerParksWhileItsCallRings) {
  Thread thread;
  thread.id = "thread-dm-ring-park";
  thread.kind = ThreadKind::Direct;
  thread.title = "Peer";
  thread.updated_at = util::NowUnixMs();
  ASSERT_TRUE(store_->UpsertThread(thread));
  std::atomic<int> parks{0};
  OnCallsOwner([&] {
    device_->NodePorts().parked_relays = ([]() { return std::vector<std::string>{"QmCallerRelay"}; });
    device_->NodePorts().ensure_circuit_ready = ([&parks]() { ++parks; });
    device_->Workflow().SetRingParkRenewForTest(std::chrono::milliseconds(30));
    return Roe<void>{};
  });
  auto started = OnCallsOwner([&] { return csm_->StartCall(thread.id, false, {"account:peer"}); });
  ASSERT_TRUE(started) << started.error().message;
  auto invite = CallControlCodec::DecodeInvite(DetailOf(last_sent_invite_payload_));
  ASSERT_TRUE(invite);
  EXPECT_EQ(invite->circuit_parked, std::vector<std::string>{"QmCallerRelay"});
  EXPECT_GE(parks.load(), 1) << "parked at the tap";
  DrainUntil([&]() { return parks.load() >= 3; });
  EXPECT_GE(parks.load(), 3) << "renewed while the call rings";

  (void)OnCallsOwner([&] { return csm_->LeaveCall(started->call_id, LiveCallEndReason::LocalLeave); });
  DrainUntil([]() { return false; }, 100); // a renewal due now finds the ring over
  const int after_end = parks.load();
  DrainUntil([]() { return false; }, 200);
  EXPECT_EQ(parks.load(), after_end) << "no park after the ring's end";
}

// V070 2: an invite from a parked caller says where — the callee's dial at its accept tries those relays first.
TEST_F(CallSessionInboundComposeTest, AnInviteFromAParkedCallerNamesItsRelays) {
  const std::string call_id = "call:caller-parked";
  std::string noted_call;
  std::vector<std::string> noted_relays;
  OnCallsOwner([&] {
    device_->NodePorts().on_peer_parked_relays = ([&](const std::string& cid, const std::vector<std::string>& relays) {
      noted_call = cid;
      noted_relays = relays;
    });
    return Roe<void>{};
  });
  auto msg = MakeInviteMessage(call_id, std::nullopt, std::nullopt, std::nullopt, {"QmCallerRelay"});
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));
  EXPECT_EQ(noted_call, call_id);
  EXPECT_EQ(noted_relays, std::vector<std::string>{"QmCallerRelay"});
}

// An invite carries the media key itself — its lane copy is sealed for one device of the callee's.
TEST_F(CallSessionInboundComposeTest, AnInviteCarriesTheKey) {
  Thread thread;
  thread.id = "thread-dm-key-forms";
  thread.kind = ThreadKind::Direct;
  thread.title = "Peer";
  thread.updated_at = util::NowUnixMs();
  ASSERT_TRUE(store_->UpsertThread(thread));
  auto started = OnCallsOwner([&] { return csm_->StartCall(thread.id, false, {"account:peer"}); });
  ASSERT_TRUE(started) << started.error().message;
  auto key = keys_->LoadEpochKey(started->call_id, 1);
  ASSERT_TRUE(key && key->has_value());

  auto invite = CallControlCodec::DecodeInvite(DetailOf(last_sent_invite_payload_));
  ASSERT_TRUE(invite) << invite.error().message;
  EXPECT_EQ(Base64Decode(invite->media_key_b64).value(), **key) << "the key itself";
}

// A device that reads its own lane copy takes the key it carries — no session of the calls' own, so a callee whose
// account session went another device's way still has the key.
TEST_F(CallSessionInboundComposeTest, AnInvitesKeyIsTakenFromItsLaneCopy) {
  const std::string call_id = "call:key-in-copy";
  auto msg = MakeInviteMessage(call_id);
  ASSERT_TRUE(msg);
  auto payload = TryParseObject(msg->payload_json);
  ASSERT_TRUE(payload);
  auto invite = CallControlCodec::DecodeInvite(payload->getString("detail").value_or(""));
  ASSERT_TRUE(invite);
  invite->media_key_b64 = Base64Encode(TestMediaKey());
  auto detail = CallControlCodec::EncodeInvite(*invite);
  ASSERT_TRUE(detail);
  auto with_key = CallControlCodec::BuildSystemMessage("", CallControlType::CallInvite, "Incoming voice call", *detail,
                                                       "account:peer");
  ASSERT_TRUE(with_key);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*with_key, "account:peer"); }));
  auto stored = keys_->LoadEpochKey(call_id, 1);
  ASSERT_TRUE(stored && stored->has_value()) << "taken from the invite";
  EXPECT_EQ(**stored, TestMediaKey());
}

// The joiner answers this invite on its own, so it must not ring (or push) the joiner's device.
TEST_F(CallSessionInboundComposeTest, InviteAnsweringAJoinRequestIsNotUrgent) {
  Thread thread;
  thread.id = "thread-dm-join";
  thread.kind = ThreadKind::Direct;
  thread.title = "Peer";
  thread.updated_at = util::NowUnixMs();
  ASSERT_TRUE(store_->UpsertThread(thread));
  auto started = OnCallsOwner([&] { return csm_->StartCall(thread.id, false, {"account:peer"}); });
  ASSERT_TRUE(started) << started.error().message;
  ASSERT_EQ(invite_urgent_.size(), 1u);

  CallJoinRequestDetail request;
  request.call_id = started->call_id;
  request.identity = "account:peer";
  auto detail = CallControlCodec::EncodeJoinRequest(request);
  ASSERT_TRUE(detail) << detail.error().message;
  auto msg = CallControlCodec::BuildSystemMessage("thread:inbox", CallControlType::CallJoinRequest, "Joining the call",
                                                  *detail, "account:peer");
  ASSERT_TRUE(msg) << msg.error().message;
  auto applied = OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); });
  ASSERT_TRUE(applied) << applied.error().message;
  ASSERT_EQ(invite_urgent_.size(), 2u) << "the join request was not answered with an invite";
  EXPECT_FALSE(invite_urgent_[1]);
}

// A new call whose invites cannot go out must leave the current call alone, and must not stay behind ringing.
TEST_F(CallSessionInboundComposeTest, StartCallThatCannotInviteKeepsTheCurrentCall) {
  for (const char* id : {"thread-dm-a", "thread-dm-b"}) {
    Thread thread;
    thread.id = id;
    thread.kind = ThreadKind::Direct;
    thread.title = "Peer";
    thread.updated_at = util::NowUnixMs();
    ASSERT_TRUE(store_->UpsertThread(thread));
  }
  auto a = OnCallsOwner([&] { return csm_->StartCall("thread-dm-a", false, {"account:peer"}); });
  ASSERT_TRUE(a) << a.error().message;

  fail_sends_ = true;
  auto b = OnCallsOwner([&] { return csm_->StartCall("thread-dm-b", false, {"account:other"}); });
  ASSERT_FALSE(b) << "the invite could not be sent";

  const LiveCall* active = device_->Live().Active();
  ASSERT_NE(active, nullptr);
  EXPECT_EQ(active->Id(), a->call_id) << "the current call is still the one this device is in";
  auto a_row = sessions_->LoadSession(a->call_id);
  ASSERT_TRUE(a_row && a_row->has_value());
  EXPECT_NE((*a_row)->state, CallSessionState::Ended);

  auto sessions = sessions_->ListActiveSessions();
  ASSERT_TRUE(sessions);
  for (const CallSession& row : *sessions) {
    EXPECT_EQ(row.call_id, a->call_id) << "the failed call was left behind: " << row.call_id;
  }
}

// V058 2: a group call rings whoever can be invited; one invitee out of reach does not stop the start.
TEST_F(CallSessionInboundComposeTest, AGroupCallRingsWhoeverCanBeInvited) {
  Thread thread;
  thread.id = "thread-group-out";
  thread.kind = ThreadKind::Group;
  thread.title = "Group";
  thread.group_id = "group-out";
  thread.updated_at = util::NowUnixMs();
  ASSERT_TRUE(store_->UpsertThread(thread));
  unreachable_peer_ = "account:away";
  // We and the three we ring are the group's members (V062: no guest among them).
  conversation_.standing = [](const std::string&, const std::string&) -> std::optional<SessionGroupStanding> {
    return SessionGroupStanding{.member = true, .may_bring_guest = true};
  };

  auto started = OnCallsOwner(
      [&] { return csm_->StartCall(thread.id, false, {"account:away", "account:peer1", "account:peer2"}); });
  ASSERT_TRUE(started) << started.error().message;
  EXPECT_EQ(started->state, CallSessionState::Ringing);
  EXPECT_GE(sent_control_messages_, 2) << "the two in reach were invited";
  ASSERT_NE(device_->Live().Active(), nullptr);
  EXPECT_EQ(device_->Live().Active()->Id(), started->call_id);
}

// The start fails only when nobody could be invited.
TEST_F(CallSessionInboundComposeTest, AGroupCallNobodyCanBeInvitedToDoesNotStart) {
  Thread thread;
  thread.id = "thread-group-none";
  thread.kind = ThreadKind::Group;
  thread.title = "Group";
  thread.group_id = "group-none";
  thread.updated_at = util::NowUnixMs();
  ASSERT_TRUE(store_->UpsertThread(thread));
  fail_sends_ = true;
  // We and the two we ring are the group's members: nobody can be invited because every send fails.
  conversation_.standing = [](const std::string&, const std::string&) -> std::optional<SessionGroupStanding> {
    return SessionGroupStanding{.member = true, .may_bring_guest = true};
  };

  auto started = OnCallsOwner([&] { return csm_->StartCall(thread.id, false, {"account:peer1", "account:peer2"}); });
  EXPECT_FALSE(started);
  EXPECT_EQ(device_->Live().Active(), nullptr);
}

TEST_F(CallSessionInboundComposeTest, SweepExpiredInvitesAutoLeavesOutboundUnanswered) {
  // CALLS: OutboundCalling + no media past TTL → Leave via Sweep (not GUI LeaveClicked).
  Thread thread;
  thread.id = "thread-dm-ttl";
  thread.kind = ThreadKind::Direct;
  thread.title = "Peer";
  thread.updated_at = util::NowUnixMs();
  ASSERT_TRUE(store_->UpsertThread(thread));

  auto started = OnCallsOwner([&] { return csm_->StartCall(thread.id, false, {"account:peer"}); });
  ASSERT_TRUE(started) << started.error().message;
  const std::string call_id = started->call_id;
  OnCallsOwner([&] { device_->LiveCallsForTest().NoteOutboundStarted(call_id); });
  ASSERT_EQ(device_->Live().Phase(), CallPhase::OutboundCalling);

  // Age the session past invite TTL without waiting 60s.
  auto session = sessions_->LoadSession(call_id);
  ASSERT_TRUE(session && session->has_value());
  (*session)->created_at = util::NowUnixMs() - kDefaultCallInviteTtlMs - 1;
  ASSERT_TRUE(sessions_->UpsertSession(**session));

  OnCallsOwner([&] { return csm_->SweepExpiredInvites(); });
  DrainUntil([&]() { return device_->Live().Phase() == CallPhase::Idle && !reads_->ActiveLocalCall()->has_value(); });
  EXPECT_EQ(device_->Live().Phase(), CallPhase::Idle);
  auto loaded = sessions_->LoadSession(call_id);
  ASSERT_TRUE(loaded && loaded->has_value());
  EXPECT_EQ((*loaded)->state, CallSessionState::Ended);
  EXPECT_FALSE((device_->Live().Phase() != CallPhase::Idle));
}

TEST_F(CallSessionInboundComposeTest, SweepExpiredInvitesSkipsOutboundBeforeTtl) {
  Thread thread;
  thread.id = "thread-dm-ttl-early";
  thread.kind = ThreadKind::Direct;
  thread.title = "Peer";
  thread.updated_at = util::NowUnixMs();
  ASSERT_TRUE(store_->UpsertThread(thread));

  auto started = OnCallsOwner([&] { return csm_->StartCall(thread.id, false, {"account:peer"}); });
  ASSERT_TRUE(started) << started.error().message;
  OnCallsOwner([&] { device_->LiveCallsForTest().NoteOutboundStarted(started->call_id); });
  ASSERT_EQ(device_->Live().Phase(), CallPhase::OutboundCalling);

  OnCallsOwner([&] { return csm_->SweepExpiredInvites(); });
  EXPECT_EQ(device_->Live().Phase(), CallPhase::OutboundCalling);
  EXPECT_TRUE(reads_->ActiveLocalCall()->has_value());
}

TEST_F(CallSessionInboundComposeTest, MuteAndVideoControlsOnActiveMedia) {
  const std::string call_id = "call:mute-video";
  auto msg = MakeInviteMessage(call_id);
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));
  ASSERT_TRUE(keys_->PutEpochKey(call_id, 1, TestMediaKey()));
  // Allow video for enable gate (invite default voice → flip session flag).
  auto session = sessions_->LoadSession(call_id);
  ASSERT_TRUE(session && session->has_value());
  (*session)->video_allowed = true;
  ASSERT_TRUE(sessions_->UpsertSession(**session));

  OnCallsOwner([&] { return csm_->Apply(CallLifecycleEvent::InviteSeen, call_id); });
  OnCallsOwner([&] { return csm_->Apply(CallLifecycleEvent::AcceptClicked, call_id); });
  DrainUntil([&]() { return media_->IsActive(); });
  ASSERT_TRUE(media_->IsActive());
  EXPECT_TRUE(device_->Live().MediaAttempted(call_id));

  auto peer = reads_->PeerIdentityForCall(call_id);
  ASSERT_TRUE(peer && peer->has_value());
  EXPECT_EQ(**peer, "account:peer");
  auto video_ok = reads_->VideoAllowedForCall(call_id);
  ASSERT_TRUE(video_ok && video_ok->has_value());
  EXPECT_TRUE(**video_ok);

  const int sent_before = sent_control_messages_;
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->SetLocalAudioMuted(true); }));
  EXPECT_TRUE(media_->IsMuted());
  auto self = sessions_->FindParticipant(call_id, local_identity_);
  ASSERT_TRUE(self && self->has_value());
  EXPECT_TRUE((*self)->media.audio_muted);
  EXPECT_GT(sent_control_messages_, sent_before) << "mute should fan-out CallRoster";

  ASSERT_TRUE(OnCallsOwner([&] { return csm_->SetLocalAudioMuted(false); }));
  EXPECT_FALSE(media_->IsMuted());

  // The OS took the call's audio (a phone call): the others are told it is on hold here, then that it is back.
  const int before_hold = sent_control_messages_;
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->SetLocalOnHold(true); }));
  EXPECT_TRUE(sessions_->FindParticipant(call_id, local_identity_).value()->media.on_hold);
  EXPECT_GT(sent_control_messages_, before_hold) << "hold should fan-out CallRoster";
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->SetLocalOnHold(false); }));
  EXPECT_FALSE(sessions_->FindParticipant(call_id, local_identity_).value()->media.on_hold);
  // The hold's mic change goes out with the hold in ONE roster, and both land in the roster's own row.
  const int before_both = sent_control_messages_;
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->SetLocalOnHold(true, true); }));
  EXPECT_EQ(sent_control_messages_ - before_both, 1) << "mute + hold = one roster, not two";
  EXPECT_TRUE(media_->IsMuted());
  EXPECT_TRUE(sessions_->FindParticipant(call_id, local_identity_).value()->media.on_hold);
  EXPECT_TRUE(sessions_->FindParticipant(call_id, local_identity_).value()->media.audio_muted);
  const int before_both_end = sent_control_messages_;
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->SetLocalOnHold(false, false); }));
  EXPECT_EQ(sent_control_messages_ - before_both_end, 1);
  EXPECT_FALSE(media_->IsMuted());
  EXPECT_FALSE(sessions_->FindParticipant(call_id, local_identity_).value()->media.on_hold);
  EXPECT_FALSE(sessions_->FindParticipant(call_id, local_identity_).value()->media.audio_muted);
  // No camera on: the background pauses nothing (and says nothing).
  const int before_pause = sent_control_messages_;
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->SetLocalVideoPaused(true, 0); }));
  EXPECT_FALSE(sessions_->FindParticipant(call_id, local_identity_).value()->media.video_paused);
  EXPECT_EQ(sent_control_messages_, before_pause);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->SetLocalVideoPaused(false, 0); }));

  // SetLocalVideoEnabled, open or close, ends any "paused" (the roster row and the manager's own mark): the others are
  // never left on "Camera paused" by a user's close, nor by an open that did not come through the pause's own undo.
  for (const bool enabled : {false, true}) {
    auto row = sessions_->FindParticipant(call_id, local_identity_);
    ASSERT_TRUE(row && row->has_value());
    (*row)->media.video_paused = true;
    ASSERT_TRUE(sessions_->UpsertParticipant(**row));
    auto set = OnCallsOwner([&] { return csm_->SetLocalVideoEnabled(enabled, 0); });
    if (!set) {
      EXPECT_TRUE(enabled) << "a close always succeeds; only a headless camera open may fail";
      continue;
    }
    EXPECT_FALSE(sessions_->FindParticipant(call_id, local_identity_).value()->media.video_paused)
        << "SetLocalVideoEnabled(" << enabled << ") clears video_paused";
    // The manager's mark is gone too: the undo of a pause that is no longer in force opens nothing.
    ASSERT_TRUE(OnCallsOwner([&] { return csm_->SetLocalVideoEnabled(false, 0); }));
    ASSERT_TRUE(OnCallsOwner([&] { return csm_->SetLocalVideoPaused(false, 0); }));
    EXPECT_FALSE(media_->IsCameraEnabled());
  }

  // Camera may fail headless — gate must still accept video_allowed before device open.
  auto enable = OnCallsOwner([&] { return csm_->SetLocalVideoEnabled(true, 0); });
  if (enable) {
    EXPECT_TRUE(media_->IsCameraEnabled());
    ASSERT_TRUE(OnCallsOwner([&] { return csm_->SetLocalVideoEnabled(false, 0); }));
  } else {
    EXPECT_FALSE(enable.error().message.empty());
  }

  // Voice-only session rejects enable.
  auto voice_only = sessions_->LoadSession(call_id);
  ASSERT_TRUE(voice_only && voice_only->has_value());
  (*voice_only)->video_allowed = false;
  ASSERT_TRUE(sessions_->UpsertSession(**voice_only));
  auto denied = OnCallsOwner([&] { return csm_->SetLocalVideoEnabled(true, 0); });
  EXPECT_FALSE(denied);
  EXPECT_NE(denied.error().message.find("Video is not allowed"), std::string::npos);

  ASSERT_TRUE(OnCallsOwner([&] { return csm_->RequestVideoRefresh(call_id, local_identity_); }));
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->RequestVideoRefresh(call_id, {}); }));

  OnCallsOwner([&] { return csm_->Apply(CallLifecycleEvent::LeaveClicked, call_id); });
  DrainUntil([&]() {
    auto row = sessions_->LoadSession(call_id);
    return row && row->has_value() && (*row)->state == CallSessionState::Ended;
  });
}

TEST_F(CallSessionInboundComposeTest, MuteWithoutActiveMediaFails) {
  auto muted = OnCallsOwner([&] { return csm_->SetLocalAudioMuted(true); });
  EXPECT_FALSE(muted);
  EXPECT_NE(muted.error().message.find("No active call media"), std::string::npos);
}

/** V062: a group's call on a device that checks guests against the group's roster. */
class CallGuestComposeTest : public CallSessionInboundComposeTest {
protected:
  void SetUp() override {
    with_group_standing_ = true;
    CallSessionInboundComposeTest::SetUp();
  }

  static SessionGroupStanding OwnerStanding() {
    return {.member = true, .may_bring_guest = true, .may_remove_guest = true, .may_invite_to_group = true};
  }
  static SessionGroupStanding MemberStanding(const bool may_bring_guest) {
    return {.member = true, .may_bring_guest = may_bring_guest};
  }

  /** Group call `call_id` of group:g, on the hop: us, the owner (account:peer), Bob and his guest Erin, all joined. */
  void SeedGroupCallWithGuest(const std::string& call_id) {
    CallSession session;
    session.call_id = call_id;
    session.origin_thread_id = "thread:g";
    session.origin_group_id = "group:g";
    session.state = CallSessionState::Active;
    session.created_at = util::NowUnixMs();
    session.media_epoch = 1;
    session.media_key_id = "mk:1";
    session.sfu_hint = "12D3KooWHop";
    ASSERT_TRUE(sessions_->UpsertSession(session));
    int64_t joined_at = session.created_at;
    for (const std::string& identity :
         {local_identity_, std::string("account:peer"), std::string("account:bob"), std::string("account:erin")}) {
      CallParticipant row;
      row.call_id = call_id;
      row.identity = identity;
      row.state = CallParticipantState::Joined;
      row.joined_at = joined_at++;
      row.brought_by = identity == "account:erin" ? "account:bob" : "";
      ASSERT_TRUE(sessions_->UpsertParticipant(row));
    }
    ASSERT_TRUE(keys_->PutEpochKey(call_id, 1, TestMediaKey()));
    standings_["account:peer"] = OwnerStanding();
    standings_["account:bob"] = MemberStanding(true);
    standings_[local_identity_] = MemberStanding(true);
  }

  /** This device came into `call_id` as `bringer`'s guest: its own row names who brought it, as the invite left it. */
  void CameAsGuestOf(const std::string& call_id, const std::string& bringer) {
    auto row = sessions_->FindParticipant(call_id, local_identity_);
    ASSERT_TRUE(row && row->has_value());
    CallParticipant self = **row;
    self.brought_by = bringer;
    ASSERT_TRUE(sessions_->UpsertParticipant(self));
  }

  Roe<void> ReceiveRemove(const std::string& call_id, const std::string& who, const std::string& from) {
    auto detail = CallControlCodec::EncodeRemove({call_id, who});
    if (!detail) {
      return detail.error();
    }
    auto msg = CallControlCodec::BuildSystemMessage("thread:inbox", CallControlType::CallRemove, "", *detail, from);
    if (!msg) {
      return msg.error();
    }
    return OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, from); });
  }

  CallParticipantState StateOf(const std::string& call_id, const std::string& identity) {
    auto row = sessions_->FindParticipant(call_id, identity);
    return row && row->has_value() ? (*row)->state : CallParticipantState::Invited;
  }
};

// V062 3: a plain member's call_remove is refused; the owner's takes the guest out (her leave: the key rotates).
TEST_F(CallGuestComposeTest, TheOwnerRemovesAGuestAPlainMemberCannot) {
  const std::string call_id = "call:guest-remove";
  SeedGroupCallWithGuest(call_id);

  ASSERT_TRUE(ReceiveRemove(call_id, "account:erin", "account:bob"));
  EXPECT_EQ(StateOf(call_id, "account:erin"), CallParticipantState::Joined) << "a plain member removes nobody";

  ASSERT_TRUE(ReceiveRemove(call_id, "account:erin", "account:peer"));
  EXPECT_EQ(StateOf(call_id, "account:erin"), CallParticipantState::Removed);
}

// V062 3: members are not removed from a call this way, not even by the owner.
TEST_F(CallGuestComposeTest, CallRemoveNamingAMemberIsRefused) {
  const std::string call_id = "call:guest-remove-member";
  SeedGroupCallWithGuest(call_id);

  ASSERT_TRUE(ReceiveRemove(call_id, "account:bob", "account:peer"));
  EXPECT_EQ(StateOf(call_id, "account:bob"), CallParticipantState::Joined);
  ASSERT_TRUE(ReceiveRemove(call_id, local_identity_, "account:peer"));
  EXPECT_EQ(StateOf(call_id, local_identity_), CallParticipantState::Joined) << "we are a member: we stay";
}

// V062 3: the guest's own device holds no roster, and its own row names who brought it: removed, it leaves the call.
TEST_F(CallGuestComposeTest, ARemovedGuestsDeviceLeaves) {
  const std::string call_id = "call:guest-leaves";
  SeedGroupCallWithGuest(call_id);
  holds_roster_ = false;
  CameAsGuestOf(call_id, "account:bob");

  ASSERT_TRUE(ReceiveRemove(call_id, local_identity_, "account:peer"));
  EXPECT_EQ(StateOf(call_id, local_identity_), CallParticipantState::Left);
}

// 51b358328 and V062 3: a member's device that does not hold the roster yet (its own row names nobody who brought it)
// is not removed: members are never removed from a call, and an unknown roster is no guest's.
TEST_F(CallGuestComposeTest, AMembersDeviceWithoutTheRosterYetIsNotRemoved) {
  const std::string call_id = "call:member-no-roster";
  SeedGroupCallWithGuest(call_id);
  holds_roster_ = false;

  ASSERT_TRUE(ReceiveRemove(call_id, local_identity_, "account:erin"));
  EXPECT_EQ(StateOf(call_id, local_identity_), CallParticipantState::Joined) << "a member: it stays";
}

// V062 2: a member's device that does not hold the roster yet adds people to the group's call as ordinary invites (it
// cannot tell a member from a stranger); a guest's device (its own row names who brought it) adds nobody.
TEST_F(CallGuestComposeTest, AMembersDeviceWithoutTheRosterYetAddsPeopleAGuestsDoesNot) {
  const std::string call_id = "call:add-no-roster";
  SeedGroupCallWithGuest(call_id);
  holds_roster_ = false;

  ASSERT_TRUE(OnCallsOwner([&] { return csm_->InviteParticipant(call_id, "account:hal"); }))
      << "a member's device without the roster yet";
  auto invite = CallControlCodec::DecodeInvite(TryParseObject(last_sent_payload_)->getString("detail").value_or(""));
  ASSERT_TRUE(invite);
  EXPECT_FALSE(invite->guest) << "an ordinary invite: nothing to check a guest by";

  CameAsGuestOf(call_id, "account:bob");
  auto refused = OnCallsOwner([&] { return csm_->InviteParticipant(call_id, "account:ivy"); });
  ASSERT_FALSE(refused) << "guests do not bring guests";
  EXPECT_EQ(refused.error().message, "Guests can't add people to this call");
}

// LS009 change 1, amended 2026-12-11: a group call's failed pair waits for the group's relay (two answering at once,
// the owner's relay take closes the pair it was connecting with one of them, whose count may still say two). The call
// stays open, on the relay for good, its path waiting for the owner's word.
TEST_F(CallGuestComposeTest, AGroupCallsFailedPairWaitsForTheRelay) {
  const std::string call_id = "call:group-leg-failed";
  SeedGroupCallWithGuest(call_id);
  LiveCalls& live = device_->LiveCallsForTest();
  OnCallsOwner([&] {
    live.AdmitPlaced(call_id, {"account:peer", "account:bob", "account:erin"});
    live.MarkJoined(call_id);
    live.RequestDirectArming(call_id);
  });
  OnCallsOwner([&] {
    CallMedia* media = device_->CallMediaOf().Media(call_id);
    ASSERT_TRUE(media && media->Direct());
    SessionEvent report{session_event::FromDirectPath{
        call_id, media->DirectSerial(),
        direct_report::MediaFailed{call_id, LiveCallFailure{CallMediaErrorKind::ConnectTimeout}}}};
    device_->Handle(report);
  });
  AppRuntime::RunAllOwnerTasks();
  const LiveCall* call = live.Find(call_id);
  ASSERT_NE(call, nullptr);
  EXPECT_TRUE(call->IsOpen()) << "the call goes on for this member, waiting for the relay";
  EXPECT_EQ(live.Path(call_id), CallMediaPath::Hop) << "on the relay for good";
  EXPECT_EQ(live.Status(call_id), CallMediaStatus::Connecting);
  EXPECT_EQ(live.LastFailed(), nullptr) << "no end record: nothing ended";
}

// LS009 change 2: the call's key rides every invite, the invitee's only way to it. A device that no longer holds the
// call's key sends no invite (its invitee could not connect).
TEST_F(CallGuestComposeTest, EveryInviteCarriesTheCallsKeyAndNoneGoesWithout) {
  const std::string call_id = "call:invite-key";
  SeedGroupCallWithGuest(call_id);

  ASSERT_TRUE(OnCallsOwner([&] { return csm_->InviteParticipant(call_id, "account:hal"); }));
  auto invite = CallControlCodec::DecodeInvite(TryParseObject(last_sent_payload_)->getString("detail").value_or(""));
  ASSERT_TRUE(invite);
  EXPECT_EQ(invite->media_epoch, 1u);
  EXPECT_EQ(invite->media_key_id, "mk:1");
  EXPECT_EQ(invite->media_key_b64, Base64Encode(TestMediaKey()));

  auto session = sessions_->LoadSession(call_id);
  ASSERT_TRUE(session && session->has_value());
  CallSession rotated = **session;
  rotated.media_epoch = 2; // a key this device never stored
  rotated.media_key_id = "mk:2";
  ASSERT_TRUE(sessions_->UpsertSession(rotated));
  last_sent_payload_.clear();
  auto refused = OnCallsOwner([&] { return csm_->InviteParticipant(call_id, "account:ivy"); });
  ASSERT_FALSE(refused);
  EXPECT_NE(refused.error().message.find("No media key"), std::string::npos) << refused.error().message;
  EXPECT_TRUE(last_sent_payload_.empty()) << "no invite without the key";
}

// MC002 5 (amends V062 2): a roster naming a guest from a bringer the group's preset does not let bring one is kept,
// labelled with who brought them; nobody is dropped on membership.
TEST_F(CallGuestComposeTest, ARosterGuestFromABringerNotAllowedIsKeptWithItsBringer) {
  const std::string call_id = "call:guest-roster";
  SeedGroupCallWithGuest(call_id);
  standings_["account:bob"] = MemberStanding(false); // a Managed group: Bob may not bring guests

  CallRosterDetail roster;
  roster.call_id = call_id;
  CallRosterEntry frank;
  frank.identity = "account:frank";
  frank.brought_by = "account:bob";
  CallRosterEntry gina;
  gina.identity = "account:gina";
  gina.brought_by = "account:peer";
  roster.participants = {frank, gina};
  auto detail = CallControlCodec::EncodeRoster(roster);
  ASSERT_TRUE(detail);
  auto msg =
      CallControlCodec::BuildSystemMessage("thread:inbox", CallControlType::CallRoster, "", *detail, "account:peer");
  ASSERT_TRUE(msg);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));

  auto frank_row = sessions_->FindParticipant(call_id, "account:frank");
  ASSERT_TRUE(frank_row && frank_row->has_value()) << "brought by a member who may not: kept";
  EXPECT_EQ((*frank_row)->brought_by, "account:bob");
  auto kept = sessions_->FindParticipant(call_id, "account:gina");
  ASSERT_TRUE(kept && kept->has_value());
  EXPECT_EQ((*kept)->brought_by, "account:peer");
}

// V062 2: inviting someone outside the group: a guest invite from a member allowed to; refused from one who is not.
TEST_F(CallGuestComposeTest, AMidCallInviteOfAStrangerIsAGuestInvite) {
  const std::string call_id = "call:guest-invite";
  SeedGroupCallWithGuest(call_id);

  ASSERT_TRUE(OnCallsOwner([&] { return csm_->InviteParticipant(call_id, "account:hal"); }));
  auto payload = TryParseObject(last_sent_payload_);
  ASSERT_TRUE(payload);
  auto invite = CallControlCodec::DecodeInvite(payload->getString("detail").value_or(""));
  ASSERT_TRUE(invite) << last_sent_payload_;
  EXPECT_TRUE(invite->guest);
  EXPECT_EQ(invite->brought_by, local_identity_);
  auto row = sessions_->FindParticipant(call_id, "account:hal");
  ASSERT_TRUE(row && row->has_value());
  EXPECT_EQ((*row)->brought_by, local_identity_);

  standings_[local_identity_] = MemberStanding(false); // a Managed group's plain member
  EXPECT_FALSE(OnCallsOwner([&] { return csm_->InviteParticipant(call_id, "account:ivy"); }));
  standings_["account:jo"] = MemberStanding(false);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->InviteParticipant(call_id, "account:jo"); })) << "a member: plain";
  auto plain = CallControlCodec::DecodeInvite(TryParseObject(last_sent_payload_)->getString("detail").value_or(""));
  ASSERT_TRUE(plain);
  EXPECT_FALSE(plain->guest);
}

// V062 3: removing from this device: only the owner and admins, only a guest.
TEST_F(CallGuestComposeTest, RemovingFromHereNeedsOwnerOrAdminAndAGuest) {
  const std::string call_id = "call:guest-remove-local";
  SeedGroupCallWithGuest(call_id);

  EXPECT_FALSE(OnCallsOwner([&] { return csm_->RemoveFromCall(call_id, "account:erin"); })) << "a plain member";
  standings_[local_identity_] = OwnerStanding();
  EXPECT_FALSE(OnCallsOwner([&] { return csm_->RemoveFromCall(call_id, "account:bob"); })) << "a member";
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->RemoveFromCall(call_id, "account:erin"); }));
  EXPECT_EQ(StateOf(call_id, "account:erin"), CallParticipantState::Removed);
}

/**
 * A guest who never joined still holds the call's key: every invite carries it. Removing them moves the key on among
 * who is joined, and the new key does not go to them; their row says Removed (MayHoldCallKey refuses them the key).
 */
class CallGuestNeverJoinedTest : public CallGuestComposeTest {
protected:
  /**
   * Group call of group:g: us and ~bob joined, ~owner (the group's owner) joined, ~erin ~bob's guest in `state`; the
   * seed's others left. This device coordinates the key.
   */
  void SeedWithGuestIn(const std::string& call_id, const CallParticipantState state) {
    SeedGroupCallWithGuest(call_id);
    ASSERT_LT(local_identity_, std::string("account:~bob")) << "this device coordinates the key in this test";
    for (const auto& [identity, row_state, bringer] :
         {std::tuple{std::string("account:~bob"), CallParticipantState::Joined, std::string()},
          std::tuple{std::string("account:~owner"), CallParticipantState::Joined, std::string()},
          std::tuple{std::string("account:~erin"), state, std::string("account:~bob")}}) {
      CallParticipant row;
      row.call_id = call_id;
      row.identity = identity;
      row.state = row_state;
      row.brought_by = bringer;
      ASSERT_TRUE(sessions_->UpsertParticipant(row));
    }
    for (const char* gone : {"account:peer", "account:bob", "account:erin"}) {
      auto row = sessions_->FindParticipant(call_id, gone);
      ASSERT_TRUE(row && row->has_value());
      CallParticipant left = **row;
      left.state = CallParticipantState::Left;
      ASSERT_TRUE(sessions_->UpsertParticipant(left));
    }
    standings_["account:~bob"] = MemberStanding(true);
    standings_["account:~owner"] = OwnerStanding();
    media_keys_sent_to_.clear();
  }

  void ExpectTheKeyMovedOnWithoutErin(const std::string& call_id) {
    EXPECT_EQ(MediaEpoch(call_id), 2u) << "the key did not move on";
    for (const char* joined : {"account:~bob", "account:~owner"}) {
      EXPECT_EQ(std::count(media_keys_sent_to_.begin(), media_keys_sent_to_.end(), joined), 1) << joined;
    }
    EXPECT_EQ(std::count(media_keys_sent_to_.begin(), media_keys_sent_to_.end(), "account:~erin"), 0)
        << "the removed guest was sent the new key";
    EXPECT_EQ(StateOf(call_id, "account:~erin"), CallParticipantState::Removed);
  }
};

TEST_F(CallGuestNeverJoinedTest, TheOwnerRemovesAGuestWhoDeclined) {
  const std::string call_id = "call:remove-decliner";
  SeedWithGuestIn(call_id, CallParticipantState::Declined);
  standings_[local_identity_] = OwnerStanding();
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->RemoveFromCall(call_id, "account:~erin"); }));
  ExpectTheKeyMovedOnWithoutErin(call_id);
}

TEST_F(CallGuestNeverJoinedTest, TheOwnerRemovesAGuestWhoMissedTheCall) {
  const std::string call_id = "call:remove-missed";
  SeedWithGuestIn(call_id, CallParticipantState::Missed);
  standings_[local_identity_] = OwnerStanding();
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->RemoveFromCall(call_id, "account:~erin"); }));
  ExpectTheKeyMovedOnWithoutErin(call_id);
}

TEST_F(CallGuestNeverJoinedTest, AGuestWhoDeclinedRemovedByTheOwnersDevice) {
  const std::string call_id = "call:inbound-remove-decliner";
  SeedWithGuestIn(call_id, CallParticipantState::Declined);
  ASSERT_TRUE(ReceiveRemove(call_id, "account:~erin", "account:~owner"));
  ExpectTheKeyMovedOnWithoutErin(call_id);
}

/**
 * The key gate (MayHoldCallKey): every way the call's key leaves this device passes it. Who was taken out (a removed
 * guest), or is out of the group now, is handed no key whatever they send; who is in the group, or a guest still in it,
 * is. Only an invite afresh takes a removed guest back.
 */
class CallKeyGateTest : public CallGuestNeverJoinedTest {
protected:
  void SetUp() override {
    CallGuestNeverJoinedTest::SetUp();
    // The group's members as this device holds them: whoever stands in it as a member.
    conversation_.group_members = [this](const std::string&) -> std::optional<std::set<std::string>> {
      std::set<std::string> members;
      for (const auto& [account, standing] : standings_) {
        if (standing.member) {
          members.insert(account);
        }
      }
      return members;
    };
  }

  /** ~erin (~bob's guest) declined, then the owner (this device) took her out. */
  void SeedRemovedGuest(const std::string& call_id) {
    SeedWithGuestIn(call_id, CallParticipantState::Declined);
    standings_[local_identity_] = OwnerStanding();
    ASSERT_TRUE(OnCallsOwner([&] { return csm_->RemoveFromCall(call_id, "account:~erin"); }));
    ASSERT_EQ(StateOf(call_id, "account:~erin"), CallParticipantState::Removed);
    media_keys_sent_to_.clear();
    invites_sent_to_.clear();
  }

  /** ~cara, a member, declined the call. */
  void SeedMemberWhoDeclined(const std::string& call_id) {
    SeedWithGuestIn(call_id, CallParticipantState::Declined);
    CallParticipant cara;
    cara.call_id = call_id;
    cara.identity = "account:~cara";
    cara.state = CallParticipantState::Declined;
    ASSERT_TRUE(sessions_->UpsertParticipant(cara));
    standings_["account:~cara"] = MemberStanding(true);
    media_keys_sent_to_.clear();
    invites_sent_to_.clear();
  }

  Roe<void> Receive(const CallControlType type, const std::string& detail, const std::string& from) {
    auto msg = CallControlCodec::BuildSystemMessage("thread:inbox", type, "", detail, from);
    if (!msg) {
      return msg.error();
    }
    return OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, from); });
  }
  Roe<void> ReceiveAccept(const std::string& call_id, const std::string& from) {
    CallAcceptDetail accept;
    accept.call_id = call_id;
    accept.identity = from;
    return Receive(CallControlType::CallAccept, CallControlCodec::EncodeAccept(accept).value(), from);
  }
  Roe<void> ReceiveJoinRequest(const std::string& call_id, const std::string& from) {
    return Receive(CallControlType::CallJoinRequest,
                   CallControlCodec::EncodeJoinRequest({call_id, from, /*any=*/true}).value(), from);
  }

  size_t KeysTo(const std::string& who) const {
    return static_cast<size_t>(std::count(media_keys_sent_to_.begin(), media_keys_sent_to_.end(), who));
  }
  size_t InvitesTo(const std::string& who) const {
    return static_cast<size_t>(std::count(invites_sent_to_.begin(), invites_sent_to_.end(), who));
  }
  size_t RemovesTo(const std::string& who) const {
    return static_cast<size_t>(std::count(removes_sent_to_.begin(), removes_sent_to_.end(), who));
  }
  size_t RostersTo(const std::string& who) const {
    return static_cast<size_t>(std::count(rosters_sent_to_.begin(), rosters_sent_to_.end(), who));
  }
  void ResendsAt(const int64_t mono_ms) {
    OnCallsOwner([&] { device_->Workflow().ResendsForTest(mono_ms); });
  }
};

// A removal has no ack: the remover sends call_remove again at the key's resend times (2, 6 and 15 s), then no more.
TEST_F(CallKeyGateTest, ARemovalIsResentOnTheKeysSchedule) {
  const std::string call_id = "call:gate-remove-resent";
  SeedWithGuestIn(call_id, CallParticipantState::Declined);
  standings_[local_identity_] = OwnerStanding();
  removes_sent_to_.clear();
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->RemoveFromCall(call_id, "account:~erin"); }));
  const int64_t removed_by = util::MonotonicNowMs(); // the removal's time is at most this
  EXPECT_EQ(RemovesTo("account:~bob"), 1u);
  EXPECT_EQ(RemovesTo("account:~owner"), 1u);
  EXPECT_EQ(RemovesTo("account:~erin"), 0u) << "who declined is not in the call: not told";

  ResendsAt(removed_by + 1'000);
  EXPECT_EQ(RemovesTo("account:~bob"), 1u) << "too early";
  size_t sends = 1;
  for (const int64_t at : {2'000, 6'000, 15'000}) {
    ResendsAt(removed_by + at);
    ++sends;
    EXPECT_EQ(RemovesTo("account:~bob"), sends) << "at " << at << " ms";
    EXPECT_EQ(RemovesTo("account:~owner"), sends) << "at " << at << " ms";
  }
  ResendsAt(removed_by + 60'000);
  EXPECT_EQ(RemovesTo("account:~bob"), sends) << "three resends, then no more";
}

// A resent key goes with the roster as it stands then: who was removed is in it as left.
TEST_F(CallKeyGateTest, AResentKeyGoesWithTheRoster) {
  const std::string call_id = "call:gate-key-roster";
  SeedRemovedGuest(call_id);
  rosters_sent_to_.clear();
  ResendsAt(util::MonotonicNowMs() + 2'000);
  EXPECT_EQ(KeysTo("account:~bob"), 1u);
  EXPECT_EQ(RostersTo("account:~bob"), 1u) << "the roster with the resent key";
  EXPECT_EQ(KeysTo("account:~erin"), 0u);
  auto payload = TryParseObject(last_sent_roster_payload_);
  ASSERT_TRUE(payload);
  auto roster = CallControlCodec::DecodeRoster(payload->getString("detail").value_or(""));
  ASSERT_TRUE(roster);
  EXPECT_EQ(roster->media_epoch, MediaEpoch(call_id));
  bool listed = false;
  for (const CallRosterEntry& entry : roster->participants) {
    if (entry.identity == "account:~erin") {
      listed = true;
      EXPECT_EQ(entry.state, CallParticipantState::Left) << "a removal goes on the wire as left";
    }
  }
  EXPECT_TRUE(listed);
}

// A member that missed the call_remove (it still holds the guest as ringing) takes the coordinator's resent roster:
// the guest is left here, and their accept is dropped.
TEST_F(CallKeyGateTest, AMemberThatMissedTheRemovalDropsTheGuestsAcceptAfterAResentRoster) {
  const std::string call_id = "call:gate-missed-remove";
  SeedWithGuestIn(call_id, CallParticipantState::Ringing);
  const std::string coordinator = "account:!coord"; // the least id: the key's coordinator
  ASSERT_LT(coordinator, local_identity_);
  CallParticipant coord;
  coord.call_id = call_id;
  coord.identity = coordinator;
  coord.state = CallParticipantState::Joined;
  ASSERT_TRUE(sessions_->UpsertParticipant(coord));
  standings_[coordinator] = MemberStanding(true);

  CallRosterDetail roster; // the coordinator's, resent with the epoch-2 key after it removed ~erin
  roster.call_id = call_id;
  roster.media_epoch = 2;
  for (const std::string& joined :
       {coordinator, local_identity_, std::string("account:~bob"), std::string("account:~owner")}) {
    CallRosterEntry entry;
    entry.identity = joined;
    entry.state = CallParticipantState::Joined;
    roster.participants.push_back(entry);
  }
  CallRosterEntry erin;
  erin.identity = "account:~erin";
  erin.state = CallParticipantState::Removed; // the coordinator's row: on the wire, left
  erin.brought_by = "account:~bob";
  roster.participants.push_back(erin);
  ASSERT_TRUE(Receive(CallControlType::CallRoster, CallControlCodec::EncodeRoster(roster).value(), coordinator));
  ASSERT_EQ(StateOf(call_id, "account:~erin"), CallParticipantState::Left);

  ASSERT_TRUE(ReceiveAccept(call_id, "account:~erin"));
  EXPECT_EQ(StateOf(call_id, "account:~erin"), CallParticipantState::Left) << "not let in";
  EXPECT_EQ(KeysTo("account:~erin"), 0u);
}

// Every sender of the call's key, each asked for a removed guest: the CallMediaKey sends (the answer to an accept, a
// rotation's fan-out, its resends: CallMediaKeyExchange::Send / SendCurrent) and the invite's key (ForInvite: our
// invite answering a join request).
TEST_F(CallKeyGateTest, EverySenderOfTheKeyRefusesARemovedGuest) {
  const std::string call_id = "call:gate-every-sender";
  SeedRemovedGuest(call_id);
  const std::string erin = "account:~erin";
  CallMediaKeyExchange& keys = device_->KeyExchange();

  EXPECT_FALSE(OnCallsOwner([&] { return keys.SendCurrent(call_id, erin); })) << "the answer to an accept";
  auto current = OnCallsOwner([&] { return keys.Current(call_id); });
  ASSERT_TRUE(current);
  EXPECT_FALSE(OnCallsOwner([&] { return keys.Send(call_id, erin, *current); })) << "a rotation's fan-out, a resend";
  EXPECT_FALSE(OnCallsOwner([&] { return keys.ForInvite(call_id, erin, KeyHandout::InJoinAnswer); }))
      << "the invite answering a join request";
  ASSERT_TRUE(OnCallsOwner([&] { return keys.ForInvite(call_id, "account:~bob", KeyHandout::InJoinAnswer); }))
      << "a member still is";

  ASSERT_TRUE(OnCallsOwner([&] { return device_->Workflow().MaybeRotateMediaKey(call_id, std::string{}); }));
  EXPECT_EQ(MediaEpoch(call_id), 3u) << "removal moved it to 2, this again to 3";
  EXPECT_EQ(KeysTo("account:~bob"), 1u);
  EXPECT_EQ(KeysTo("account:~owner"), 1u);
  EXPECT_EQ(KeysTo(erin), 0u) << "the rotation's fan-out";
}

// What the removed guest sends brings no key and no way back: their accept, their ask to join, their decline; nor
// does a roster that lists them as in the call.
TEST_F(CallKeyGateTest, ARemovedGuestsAcceptAndAskBringNoKey) {
  const std::string call_id = "call:gate-removed-guest";
  SeedRemovedGuest(call_id);
  const std::string erin = "account:~erin";

  ASSERT_TRUE(ReceiveAccept(call_id, erin));
  EXPECT_EQ(StateOf(call_id, erin), CallParticipantState::Removed) << "not let in";
  ASSERT_TRUE(ReceiveJoinRequest(call_id, erin));
  CallDeclineDetail decline;
  decline.call_id = call_id;
  decline.identity = erin;
  ASSERT_TRUE(Receive(CallControlType::CallDecline, CallControlCodec::EncodeDecline(decline).value(), erin));
  CallRosterDetail roster;
  roster.call_id = call_id;
  roster.media_epoch = MediaEpoch(call_id);
  CallRosterEntry in;
  in.identity = erin;
  in.state = CallParticipantState::Joined;
  in.brought_by = "account:~bob";
  in.joined_at = util::NowUnixMs() + 1'000; // newer than any stay of theirs
  roster.participants = {in};
  ASSERT_TRUE(Receive(CallControlType::CallRoster, CallControlCodec::EncodeRoster(roster).value(), "account:~owner"));

  EXPECT_EQ(StateOf(call_id, erin), CallParticipantState::Removed);
  EXPECT_EQ(KeysTo(erin), 0u);
  EXPECT_EQ(InvitesTo(erin), 0u);
}

// An invite afresh from someone allowed to bring guests takes a removed guest back (removal is not for good).
TEST_F(CallKeyGateTest, AFreshInviteTakesARemovedGuestBack) {
  const std::string call_id = "call:gate-invite-again";
  SeedRemovedGuest(call_id);
  const std::string erin = "account:~erin";

  ASSERT_TRUE(OnCallsOwner([&] { return csm_->InviteParticipant(call_id, erin); }));
  EXPECT_EQ(InvitesTo(erin), 1u);
  EXPECT_EQ(StateOf(call_id, erin), CallParticipantState::Ringing);
  ASSERT_TRUE(ReceiveAccept(call_id, erin));
  EXPECT_EQ(StateOf(call_id, erin), CallParticipantState::Joined);
  EXPECT_EQ(KeysTo(erin), 1u) << "the answer to their accept";
}

// Someone taken off the group is handed no key: neither their accept nor their ask to join lets them in.
TEST_F(CallKeyGateTest, AMemberOutOfTheGroupGetsNoKey) {
  const std::string call_id = "call:gate-out-of-group";
  SeedMemberWhoDeclined(call_id);
  const std::string cara = "account:~cara";
  standings_[cara] = SessionGroupStanding{}; // taken off the group

  ASSERT_TRUE(ReceiveJoinRequest(call_id, cara));
  EXPECT_EQ(InvitesTo(cara), 0u);
  ASSERT_TRUE(ReceiveAccept(call_id, cara));
  EXPECT_NE(StateOf(call_id, cara), CallParticipantState::Joined);
  EXPECT_EQ(KeysTo(cara), 0u);
  EXPECT_FALSE(OnCallsOwner([&] { return device_->KeyExchange().SendCurrent(call_id, cara); }));
}

// Who declined and is still in the group may join later, as designed.
TEST_F(CallKeyGateTest, AMemberWhoDeclinedStillJoins) {
  const std::string call_id = "call:gate-decliner-joins";
  SeedMemberWhoDeclined(call_id);
  const std::string cara = "account:~cara";

  ASSERT_TRUE(ReceiveJoinRequest(call_id, cara));
  EXPECT_EQ(InvitesTo(cara), 1u) << "the answer to their ask, with the key";
  ASSERT_TRUE(ReceiveAccept(call_id, cara));
  EXPECT_EQ(StateOf(call_id, cara), CallParticipantState::Joined);
  EXPECT_EQ(KeysTo(cara), 1u);
}

/**
 * MC007: a guest's removal travels with the call's key — the removed set (a counter per identity, odd removed) in every
 * key, invite and roster, merged by the larger count, applied to a labelled guest only.
 */
class CallRemovedSetComposeTest : public CallKeyGateTest {
protected:
  static std::string Detail(const std::string& payload_json) {
    auto payload = TryParseObject(payload_json);
    return payload ? payload->getString("detail").value_or("") : std::string();
  }
  /** `who`'s count in a removed set (0: not in it). */
  static uint32_t CountIn(const CallRemovals& removals, const std::string& who) {
    for (const CallRemovalCount& count : removals) {
      if (count.identity == who) {
        return count.n;
      }
    }
    return 0;
  }
  /** A roster from `from` at the call's epoch carrying `removals` and no rows (a set's carrier, nothing else). */
  Roe<void> ReceiveSet(const std::string& call_id, const CallRemovals& removals, const std::string& from) {
    CallRosterDetail roster;
    roster.call_id = call_id;
    roster.media_epoch = MediaEpoch(call_id);
    roster.removals = removals;
    return Receive(CallControlType::CallRoster, CallControlCodec::EncodeRoster(roster).value(), from);
  }
  int64_t StoredCount(const std::string& call_id, const std::string& who) {
    auto row = sessions_->FindParticipant(call_id, who);
    return row && row->has_value() ? (*row)->removal_n : -1;
  }
};

// The remover numbers its removal, and the set goes with every key it sends after (the resends too), every roster and
// every invite.
TEST_F(CallRemovedSetComposeTest, TheRemovalGoesWithEveryKeyRosterAndInvite) {
  const std::string call_id = "call:set-carried";
  SeedRemovedGuest(call_id);
  const std::string erin = "account:~erin";
  EXPECT_EQ(CallControlCodec::DecodeRemove(Detail(last_sent_remove_payload_)).value().n, std::optional<uint32_t>(1));
  EXPECT_EQ(StoredCount(call_id, erin), 1) << "the row keeps the count";

  ResendsAt(util::MonotonicNowMs() + 2'000);
  ASSERT_EQ(KeysTo("account:~bob"), 1u);
  EXPECT_EQ(CountIn(CallControlCodec::DecodeMediaKey(Detail(last_sent_key_payload_)).value().removals, erin), 1u);
  EXPECT_EQ(CountIn(CallControlCodec::DecodeRoster(Detail(last_sent_roster_payload_)).value().removals, erin), 1u);
  EXPECT_EQ(CallControlCodec::DecodeRemove(Detail(last_sent_remove_payload_)).value().n, std::optional<uint32_t>(1))
      << "a resend counts once";

  CallParticipant cara;
  cara.call_id = call_id;
  cara.identity = "account:~cara";
  cara.state = CallParticipantState::Left;
  ASSERT_TRUE(sessions_->UpsertParticipant(cara));
  standings_["account:~cara"] = MemberStanding(true);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->InviteParticipant(call_id, "account:~cara"); }));
  EXPECT_EQ(CountIn(CallControlCodec::DecodeInvite(Detail(last_sent_invite_payload_)).value().removals, erin), 1u);
}

/** Whose word moves a call's key on this device (the call's key gate, inbound). */
class CallKeySenderTest : public CallRemovedSetComposeTest {
protected:
  static constexpr uint8_t kSentByte = 0x5a;

  /** Lower than this device, which is lower than every other member: the key's coordinator when it is in. */
  static constexpr const char* kCoord = "account:!coord";

  Roe<void> ReceiveKey(const std::string& call_id, const uint32_t epoch, const std::string& from,
                       const CallRemovals& removals = {}, const uint8_t key_byte = kSentByte) {
    CallMediaKeyDetail key;
    key.call_id = call_id;
    key.media_epoch = epoch;
    key.media_key_id = "mk:sent";
    key.media_key_b64 = Base64Encode(ByteVector(kCallMediaKeyBytes, key_byte));
    key.removals = removals;
    return Receive(CallControlType::CallMediaKey, CallControlCodec::EncodeMediaKey(key).value(), from);
  }

  /** `from`'s roster at `epoch`: everyone this device has joined, and `from`, but `left`. */
  void ReceiveRosterAt(const std::string& call_id, const uint32_t epoch, const std::string& from,
                       const std::string& left = {}) {
    CallRosterDetail roster;
    roster.call_id = call_id;
    roster.media_epoch = epoch;
    std::set<std::string> in{from};
    auto rows = sessions_->ListParticipants(call_id);
    ASSERT_TRUE(rows);
    for (const CallParticipant& row : *rows) {
      if (row.state == CallParticipantState::Joined || row.state == CallParticipantState::Removed) {
        in.insert(row.identity);
      }
    }
    for (const std::string& who : in) {
      CallRosterEntry entry;
      entry.identity = who;
      entry.state = who == left ? CallParticipantState::Left : CallParticipantState::Joined;
      roster.participants.push_back(entry);
    }
    ASSERT_TRUE(Receive(CallControlType::CallRoster, CallControlCodec::EncodeRoster(roster).value(), from));
  }

  /** `from`'s key and roster, as a rotation sends the two. */
  void ReceivePair(const std::string& call_id, const uint32_t epoch, const std::string& from,
                   const uint8_t key_byte = kSentByte, const std::string& left = {}) {
    ReceiveRosterAt(call_id, epoch, from, left);
    ASSERT_TRUE(ReceiveKey(call_id, epoch, from, {}, key_byte));
  }

  void SeedWithCoordinator(const std::string& call_id) {
    SeedWithGuestIn(call_id, CallParticipantState::Joined);
    SetRow(call_id, kCoord, CallParticipantState::Joined);
    standings_[kCoord] = MemberStanding(true);
  }

  /** A live group call with ~bob and ~cara, and kCoord when `coordinator` (else this device is it). */
  void SeedInLiveGroupCall(const std::string& call_id, const bool coordinator = false) {
    standings_[local_identity_] = OwnerStanding();
    std::vector<std::string> peers = {"account:~bob", "account:~cara"};
    if (coordinator) {
      peers.insert(peers.begin(), kCoord);
    }
    for (const std::string& peer : peers) {
      standings_[peer] = MemberStanding(true);
    }
    SeedConnectedCall(call_id, /*group=*/true, peers);
  }

  /** The sweep, second by second up to `mono_ms`: a longer gap would read as the app asleep. */
  void StepTo(const int64_t mono_ms) {
    for (int64_t at = std::max(stepped_to_ + 1'000, mono_ms - 60'000); at < mono_ms; at += 1'000) {
      ResendsAt(at);
    }
    ResendsAt(mono_ms);
    stepped_to_ = mono_ms;
  }
  int64_t stepped_to_ = 0;

  Roe<void> ReceiveInviteWithKey(const std::string& call_id, const uint32_t epoch, const uint8_t key_byte,
                                 const std::string& from, const std::vector<std::string>& also_joined = {}) {
    CallInviteDetail invite;
    invite.call_id = call_id;
    invite.origin_group_id = "group:g";
    invite.inviter_identity = from;
    invite.invitee_identity = local_identity_;
    invite.media_epoch = epoch;
    invite.media_key_id = "mk:invite";
    invite.media_key_b64 = Base64Encode(ByteVector(kCallMediaKeyBytes, key_byte));
    invite.expires_at = util::NowUnixMs() + kDefaultCallInviteTtlMs;
    for (const std::string& who : also_joined) {
      CallRosterEntry entry;
      entry.identity = who;
      invite.participants.push_back(entry);
    }
    return Receive(CallControlType::CallInvite, CallControlCodec::EncodeInvite(invite).value(), from);
  }

  void SetRow(const std::string& call_id, const std::string& who, const CallParticipantState state) {
    CallParticipant row;
    row.call_id = call_id;
    row.identity = who;
    row.state = state;
    ASSERT_TRUE(sessions_->UpsertParticipant(row));
  }

  std::optional<ByteVector> StoredKey(const std::string& call_id, const uint32_t epoch) {
    auto key = keys_->LoadEpochKey(call_id, epoch);
    return key ? *key : std::nullopt;
  }

  std::string InitiatorOf(const std::string& call_id) {
    auto session = sessions_->LoadSession(call_id);
    return session && session->has_value() ? (*session)->initiator_identity : std::string{};
  }
};

// A key is taken only from someone who is in the call now: no row but a joined one counts, whoever placed the call.
TEST_F(CallKeySenderTest, AKeyIsTakenOnlyFromSomeoneJoined) {
  const std::string call_id = "call:key-sender";
  SeedWithGuestIn(call_id, CallParticipantState::Joined);
  standings_[kCoord] = MemberStanding(true);
  const uint32_t before = MediaEpoch(call_id);
  ReceivePair(call_id, before + 1, kCoord);
  EXPECT_EQ(MediaEpoch(call_id), before) << "no row";
  for (const auto state : {CallParticipantState::Left, CallParticipantState::Declined, CallParticipantState::Missed,
                           CallParticipantState::Removed}) {
    SetRow(call_id, kCoord, state);
    ReceivePair(call_id, before + 1, kCoord);
    EXPECT_EQ(MediaEpoch(call_id), before) << CallParticipantStateToString(state);
    EXPECT_FALSE(StoredKey(call_id, before + 1)) << "not stored either: " << CallParticipantStateToString(state);
  }
  for (const auto state : {CallParticipantState::Invited, CallParticipantState::Ringing}) {
    SetRow(call_id, kCoord, state);
    ASSERT_TRUE(ReceiveKey(call_id, before + 1, kCoord));
    EXPECT_EQ(MediaEpoch(call_id), before) << CallParticipantStateToString(state);
  }
  SetRow(call_id, kCoord, CallParticipantState::Joined);
  ReceivePair(call_id, before + 1, kCoord);
  EXPECT_EQ(MediaEpoch(call_id), before + 1) << "joined, and the key's coordinator";
  EXPECT_EQ(StoredKey(call_id, before + 1), ByteVector(kCallMediaKeyBytes, kSentByte));
}

// Who placed the call is judged by their row like everyone else.
TEST_F(CallKeySenderTest, TheInitiatorsKeyIsTakenWhileTheyAreJoined) {
  const std::string call_id = "call:key-initiator";
  SeedWithGuestIn(call_id, CallParticipantState::Joined);
  standings_[kCoord] = MemberStanding(true);
  auto session = sessions_->LoadSession(call_id);
  ASSERT_TRUE(session && session->has_value());
  (*session)->initiator_identity = kCoord;
  ASSERT_TRUE(sessions_->UpsertSession(**session));
  SetRow(call_id, kCoord, CallParticipantState::Joined);
  const uint32_t before = MediaEpoch(call_id);
  ReceivePair(call_id, before + 1, kCoord);
  EXPECT_EQ(MediaEpoch(call_id), before + 1);
  SetRow(call_id, kCoord, CallParticipantState::Left);
  ReceivePair(call_id, before + 7, kCoord, 0x5b);
  EXPECT_EQ(MediaEpoch(call_id), before + 1);
  EXPECT_FALSE(StoredKey(call_id, before + 7));
}

// The key and its sender's roster are one: neither does anything of the key's alone, in either order.
TEST_F(CallKeySenderTest, AKeyIsTakenWithItsRosterInEitherOrder) {
  const std::string call_id = "call:key-pair";
  SeedWithCoordinator(call_id);
  const uint32_t before = MediaEpoch(call_id);
  ASSERT_TRUE(ReceiveKey(call_id, before + 1, kCoord));
  EXPECT_EQ(MediaEpoch(call_id), before) << "no roster yet";
  EXPECT_FALSE(StoredKey(call_id, before + 1));
  ReceiveRosterAt(call_id, before + 1, kCoord);
  EXPECT_EQ(MediaEpoch(call_id), before + 1);
  ReceiveRosterAt(call_id, before + 2, kCoord);
  EXPECT_EQ(MediaEpoch(call_id), before + 1) << "a roster moves no epoch";
  ASSERT_TRUE(ReceiveKey(call_id, before + 2, kCoord, {}, 0x5b));
  EXPECT_EQ(MediaEpoch(call_id), before + 2);
}

// Only the lowest identity's key is the call's: this device is that here, so a member's changes nothing.
TEST_F(CallKeySenderTest, AMembersKeyIsNotTakenFromAboveTheCoordinator) {
  const std::string call_id = "call:key-member";
  SeedWithGuestIn(call_id, CallParticipantState::Joined);
  const uint32_t before = MediaEpoch(call_id);
  ReceivePair(call_id, before + 1, "account:~bob");
  EXPECT_EQ(MediaEpoch(call_id), before);
  EXPECT_FALSE(StoredKey(call_id, before + 1));
}

// A key made for someone taken out here is not taken, and its sender hears who was.
TEST_F(CallKeySenderTest, AKeyMadeForSomeoneTakenOutIsRefusedWithOurRoster) {
  const std::string call_id = "call:key-stale";
  SeedWithCoordinator(call_id);
  SetRow(call_id, "account:~erin", CallParticipantState::Removed);
  const uint32_t before = MediaEpoch(call_id);
  rosters_sent_to_.clear();
  ReceivePair(call_id, before + 1, kCoord); // its roster has everyone joined, her too
  EXPECT_EQ(MediaEpoch(call_id), before);
  EXPECT_EQ(RostersTo(kCoord), 1u);
  EXPECT_EQ(StateOf(call_id, "account:~erin"), CallParticipantState::Removed);
}

// The key's coordinator says its key and roster again for as long as the call lasts.
TEST_F(CallKeySenderTest, TheCoordinatorSendsItsKeyAgainAtASteadyPace) {
  const std::string call_id = "call:key-pace";
  SeedInLiveGroupCall(call_id);
  const int64_t start = util::MonotonicNowMs();
  ResendsAt(start);
  media_keys_sent_to_.clear();
  rosters_sent_to_.clear();
  ResendsAt(start + 29'000);
  EXPECT_EQ(KeysTo("account:~bob"), 0u);
  ResendsAt(start + 30'000);
  EXPECT_EQ(KeysTo("account:~bob"), 1u);
  EXPECT_EQ(RostersTo("account:~bob"), 1u);
  ResendsAt(start + 60'000);
  EXPECT_EQ(KeysTo("account:~bob"), 2u);
}

// A member who comes in on another's invite has the key from its coordinator too.
TEST_F(CallKeySenderTest, TheCoordinatorSendsItsKeyToWhoeverJoins) {
  const std::string call_id = "call:key-joiner";
  SeedInLiveGroupCall(call_id);
  SetRow(call_id, "account:~dan", CallParticipantState::Ringing);
  standings_["account:~dan"] = MemberStanding(true);
  media_keys_sent_to_.clear();
  ReceiveRosterAt(call_id, MediaEpoch(call_id), "account:~dan"); // his own: he is in
  ASSERT_EQ(StateOf(call_id, "account:~dan"), CallParticipantState::Joined);
  EXPECT_EQ(KeysTo("account:~dan"), 1u);
}

// A leave makes a key due. When the coordinator sends none, the next in line that is heard makes it, the ones before it
// taken as gone.
TEST_F(CallKeySenderTest, TheNextInLineMakesAKeyThatWasDue) {
  const std::string call_id = "call:key-due";
  SeedInLiveGroupCall(call_id, /*coordinator=*/true);
  const uint32_t before = MediaEpoch(call_id);
  ASSERT_TRUE(PeerLeaves(call_id, "account:~cara"));
  const int64_t left_by = util::MonotonicNowMs();
  EXPECT_EQ(MediaEpoch(call_id), before) << "the coordinator's to make";
  StepTo(left_by + 44'000);
  EXPECT_EQ(StateOf(call_id, kCoord), CallParticipantState::Joined);
  StepTo(left_by + 45'000);
  EXPECT_EQ(StateOf(call_id, kCoord), CallParticipantState::Left);
  EXPECT_EQ(MediaEpoch(call_id), before + 1);
  EXPECT_GE(KeysTo("account:~bob"), 1u);
  EXPECT_EQ(KeysTo(kCoord), 0u);
  EXPECT_EQ(KeysTo("account:~cara"), 0u);
}

// The coordinator's key without the one who left settles it, and so does one that was here before their leave was.
TEST_F(CallKeySenderTest, AKeyMadeWithoutTheLeaverIsNotDueAgain) {
  const std::string call_id = "call:key-settled";
  SeedInLiveGroupCall(call_id, /*coordinator=*/true);
  const uint32_t before = MediaEpoch(call_id);
  ReceivePair(call_id, before + 1, kCoord, kSentByte, /*left=*/"account:~cara");
  ASSERT_EQ(MediaEpoch(call_id), before + 1);
  (void)PeerLeaves(call_id, "account:~cara"); // her leave, late
  StepTo(util::MonotonicNowMs() + 60'000);
  EXPECT_EQ(StateOf(call_id, kCoord), CallParticipantState::Joined);
  EXPECT_EQ(MediaEpoch(call_id), before + 1);
}

// A key made with someone who left here is taken, its sender being the coordinator; one without them is due all the same.
TEST_F(CallKeySenderTest, AKeyMadeWithALeaverIsTakenAndOneWithoutThemStaysDue) {
  const std::string call_id = "call:key-with-leaver";
  SeedInLiveGroupCall(call_id, /*coordinator=*/true);
  const uint32_t before = MediaEpoch(call_id);
  ReceivePair(call_id, before + 1, kCoord, 0x5b, /*left=*/"account:~cara");
  ASSERT_EQ(StateOf(call_id, "account:~cara"), CallParticipantState::Left);
  SetRow(call_id, "account:~cara", CallParticipantState::Joined);
  ReceiveRosterAt(call_id, before + 2, kCoord); // the coordinator's next one, as of before she left
  SetRow(call_id, "account:~cara", CallParticipantState::Left);
  ASSERT_TRUE(ReceiveKey(call_id, before + 2, kCoord, {}, 0x5c));
  EXPECT_EQ(MediaEpoch(call_id), before + 2) << "the coordinator's word";
  const int64_t taken_by = util::MonotonicNowMs();
  StepTo(taken_by + 44'000);
  EXPECT_EQ(StateOf(call_id, kCoord), CallParticipantState::Joined);
  StepTo(taken_by + 45'000);
  EXPECT_EQ(MediaEpoch(call_id), before + 3) << "made here, without her";
  EXPECT_EQ(StateOf(call_id, kCoord), CallParticipantState::Left);
}

// A device that is not next in line, and has no key that was due, leaves and asks back in.
TEST_F(CallKeySenderTest, ADeviceThatIsNotNextLeavesAndAsksBackIn) {
  const std::string call_id = "call:key-give-up";
  SeedInLiveGroupCall(call_id, /*coordinator=*/true);
  const std::string next = "account:!next"; // after the coordinator, before this device, and heard
  ASSERT_LT(std::string(kCoord), next);
  ASSERT_LT(next, local_identity_);
  standings_[next] = MemberStanding(true);
  SetRow(call_id, next, CallParticipantState::Joined);
  ASSERT_TRUE(PeerLeaves(call_id, "account:~cara"));
  const int64_t left_by = util::MonotonicNowMs();
  StepTo(left_by + 60'000);
  StepTo(left_by + 89'000);
  EXPECT_EQ(StateOf(call_id, local_identity_), CallParticipantState::Joined);
  EXPECT_EQ(StateOf(call_id, kCoord), CallParticipantState::Joined) << "not ours to take as gone";
  StepTo(left_by + 90'000);
  EXPECT_EQ(StateOf(call_id, local_identity_), CallParticipantState::Left);
  auto sent = TryParseObject(last_sent_payload_);
  ASSERT_TRUE(sent);
  EXPECT_EQ(sent->getString("control_type").value_or(""), "call_join_request");
}

// Someone gone only by the word of a member who is then taken out is in the call again.
TEST_F(CallKeySenderTest, ThoseMarkedGoneByAMemberTakenOutReturn) {
  const std::string call_id = "call:key-undo";
  SeedWithCoordinator(call_id);
  const std::string marker = "account:!aa"; // lower than the coordinator: its roster has the word
  ASSERT_LT(marker, std::string(kCoord));
  CallParticipant row;
  row.call_id = call_id;
  row.identity = marker;
  row.state = CallParticipantState::Joined;
  row.brought_by = "account:~bob";
  ASSERT_TRUE(sessions_->UpsertParticipant(row));
  ReceiveRosterAt(call_id, MediaEpoch(call_id), marker, /*left=*/kCoord);
  ASSERT_EQ(StateOf(call_id, kCoord), CallParticipantState::Left);
  ASSERT_TRUE(ReceiveSet(call_id, {{marker, 1}}, "account:~owner"));
  ASSERT_EQ(StateOf(call_id, marker), CallParticipantState::Removed);
  EXPECT_EQ(StateOf(call_id, kCoord), CallParticipantState::Joined);
}

// A key not taken brings nothing else with it: the removals it carries are not taken either.
TEST_F(CallKeySenderTest, AKeyNotTakenBringsNoRemovals) {
  const std::string call_id = "call:key-removals";
  SeedWithGuestIn(call_id, CallParticipantState::Joined);
  SetRow(call_id, "account:~cara", CallParticipantState::Ringing);
  standings_["account:~cara"] = MemberStanding(true);
  ASSERT_TRUE(ReceiveKey(call_id, MediaEpoch(call_id) + 1, "account:~cara", {{"account:~erin", 1}}));
  EXPECT_EQ(StateOf(call_id, "account:~erin"), CallParticipantState::Joined);
}

// While a call rings here, another invite to it is taken only from someone in it as this device knows it: the ring keeps
// its caller, its epoch and its key.
TEST_F(CallKeySenderTest, ARingingCallTakesAnotherInviteOnlyFromSomeoneJoined) {
  const std::string call_id = "call:key-ringing";
  standings_["account:peer"] = OwnerStanding();
  standings_["account:~bob"] = MemberStanding(true);
  standings_["account:~cara"] = MemberStanding(true);
  standings_[local_identity_] = MemberStanding(true);
  ASSERT_TRUE(ReceiveInviteWithKey(call_id, 2, 0x11, "account:peer", {"account:~bob"}));
  ASSERT_EQ(MediaEpoch(call_id), 2u);

  ASSERT_TRUE(ReceiveInviteWithKey(call_id, 9, 0x22, "account:~cara"));
  EXPECT_EQ(MediaEpoch(call_id), 2u);
  EXPECT_EQ(InitiatorOf(call_id), "account:peer");
  EXPECT_EQ(StoredKey(call_id, 2), ByteVector(kCallMediaKeyBytes, 0x11));
  EXPECT_FALSE(StoredKey(call_id, 9));

  ASSERT_TRUE(ReceiveInviteWithKey(call_id, 3, 0x33, "account:~bob")) << "the key moved on; a member invites again";
  EXPECT_EQ(MediaEpoch(call_id), 3u);
  EXPECT_EQ(StoredKey(call_id, 3), ByteVector(kCallMediaKeyBytes, 0x33));
}

// A roster from someone not joined here yet says that they are in, and nothing of the others or of the epoch.
TEST_F(CallKeySenderTest, ARosterFromSomeoneNotJoinedCountsForThemAlone) {
  const std::string call_id = "call:key-roster";
  SeedWithGuestIn(call_id, CallParticipantState::Joined);
  const std::string who = "account:~cara";
  standings_[who] = MemberStanding(true);
  const uint32_t before = MediaEpoch(call_id);
  CallRosterDetail roster;
  roster.call_id = call_id;
  roster.media_epoch = before + 5;
  for (const auto& [identity, state] : {std::pair{who, CallParticipantState::Joined},
                                        std::pair{std::string("account:~bob"), CallParticipantState::Left},
                                        std::pair{std::string("account:~dan"), CallParticipantState::Joined}}) {
    CallRosterEntry entry;
    entry.identity = identity;
    entry.state = state;
    entry.joined_at = util::NowUnixMs() + 60'000;
    roster.participants.push_back(entry);
  }
  const std::string detail = CallControlCodec::EncodeRoster(roster).value();

  SetRow(call_id, who, CallParticipantState::Left);
  ASSERT_TRUE(Receive(CallControlType::CallRoster, detail, who));
  EXPECT_EQ(StateOf(call_id, who), CallParticipantState::Left) << "who left comes back by an invite, not by a roster";
  EXPECT_EQ(MediaEpoch(call_id), before);

  SetRow(call_id, who, CallParticipantState::Ringing);
  ASSERT_TRUE(Receive(CallControlType::CallRoster, detail, who));
  EXPECT_EQ(StateOf(call_id, who), CallParticipantState::Joined) << "their own join";
  EXPECT_EQ(MediaEpoch(call_id), before) << "not the epoch";
  EXPECT_EQ(StateOf(call_id, "account:~bob"), CallParticipantState::Joined) << "not the others";
  auto dan = sessions_->FindParticipant(call_id, "account:~dan");
  EXPECT_FALSE(dan && dan->has_value());
}

// Who placed the call is judged by their row for every control, as anyone is.
TEST_F(CallKeySenderTest, TheInitiatorsControlsFollowTheirRow) {
  const std::string call_id = "call:initiator-row";
  SeedWithGuestIn(call_id, CallParticipantState::Joined);
  const std::string initiator = "account:~owner"; // the group's owner: could remove a guest while in the call
  auto session = sessions_->LoadSession(call_id);
  ASSERT_TRUE(session && session->has_value());
  (*session)->initiator_identity = initiator;
  ASSERT_TRUE(sessions_->UpsertSession(**session));
  SetRow(call_id, initiator, CallParticipantState::Left);
  ASSERT_TRUE(ReceiveRemove(call_id, "account:~erin", initiator));
  EXPECT_EQ(StateOf(call_id, "account:~erin"), CallParticipantState::Joined);
  CallRosterDetail roster;
  roster.call_id = call_id;
  roster.media_epoch = MediaEpoch(call_id) + 5;
  CallRosterEntry self;
  self.identity = initiator;
  self.state = CallParticipantState::Joined;
  self.joined_at = util::NowUnixMs() + 60'000;
  roster.participants = {self};
  ASSERT_TRUE(Receive(CallControlType::CallRoster, CallControlCodec::EncodeRoster(roster).value(), initiator));
  EXPECT_EQ(StateOf(call_id, initiator), CallParticipantState::Left);
  EXPECT_NE(MediaEpoch(call_id), roster.media_epoch);
  ASSERT_TRUE(ReceiveAccept(call_id, initiator));
  EXPECT_EQ(StateOf(call_id, initiator), CallParticipantState::Left);
  EXPECT_EQ(KeysTo(initiator), 0u);
}

// A leave is its sender's own word: one that names someone else moves nobody.
TEST_F(CallKeySenderTest, ALeaveIsOnlyAboutItsSender) {
  const std::string call_id = "call:leave-for-another";
  SeedWithGuestIn(call_id, CallParticipantState::Joined);
  const std::string erin = "account:~erin";
  ASSERT_TRUE(
      Receive(CallControlType::CallLeave, CallControlCodec::EncodeLeave({call_id, erin}).value(), "account:~bob"));
  EXPECT_EQ(StateOf(call_id, erin), CallParticipantState::Joined);
  EXPECT_EQ(StateOf(call_id, "account:~bob"), CallParticipantState::Joined);
  ASSERT_TRUE(Receive(CallControlType::CallLeave, CallControlCodec::EncodeLeave({call_id, erin}).value(), erin));
  EXPECT_EQ(StateOf(call_id, erin), CallParticipantState::Left) << "their own";
}

// An invite to a call this device is in changes nothing of it. Once we left, a member still in it may ring us back into
// it (the invite's caller and key are the new ring's); someone taken out of it may not.
TEST_F(CallKeySenderTest, AnInviteToACallWeAreInChangesNothing) {
  const std::string call_id = "call:key-in-call";
  standings_["account:~bob"] = OwnerStanding();
  standings_[local_identity_] = MemberStanding(true);
  SeedConnectedCall(call_id, /*group=*/true, {"account:~bob"});
  const uint32_t epoch = MediaEpoch(call_id);
  const auto key = StoredKey(call_id, epoch);
  const std::string initiator = InitiatorOf(call_id);
  const auto unchanged = [&](const char* when) {
    EXPECT_EQ(MediaEpoch(call_id), epoch) << when;
    EXPECT_EQ(StoredKey(call_id, epoch), key) << when;
    EXPECT_EQ(InitiatorOf(call_id), initiator) << when;
    EXPECT_FALSE(StoredKey(call_id, epoch + 1)) << when;
  };
  ASSERT_TRUE(ReceiveInviteWithKey(call_id, epoch + 1, 0x22, "account:~bob"));
  ASSERT_TRUE(ReceiveInviteWithKey(call_id, epoch, 0x22, "account:~bob"));
  unchanged("in the call");
  SetRow(call_id, local_identity_, CallParticipantState::Ringing); // the row alone does not decide it
  ASSERT_TRUE(ReceiveInviteWithKey(call_id, epoch + 1, 0x22, "account:~bob"));
  unchanged("in the call, its own row behind");
  SetRow(call_id, local_identity_, CallParticipantState::Joined);
  ASSERT_TRUE(OnCallsOwner([&] { return device_->Workflow().LeaveCall(call_id, LiveCallEndReason::LocalLeave); }));
  standings_["account:~cara"] = MemberStanding(true);
  SetRow(call_id, "account:~cara", CallParticipantState::Removed);
  ASSERT_TRUE(ReceiveInviteWithKey(call_id, epoch + 3, 0x22, "account:~cara"));
  unchanged("left; invited by someone taken out");
  ASSERT_TRUE(ReceiveInviteWithKey(call_id, epoch + 1, 0x33, "account:~bob"));
  EXPECT_EQ(MediaEpoch(call_id), epoch + 1) << "rung back in";
  EXPECT_EQ(InitiatorOf(call_id), "account:~bob");
}

// After a restart only the key store knows what this device held: a key it holds at its epoch, older than the one held
// now, is not taken again.
TEST_F(CallKeySenderTest, AKeyStoredInAnEarlierStayIsNotTakenAgain) {
  const std::string call_id = "call:key-stored";
  standings_["account:~bob"] = OwnerStanding();
  standings_[kCoord] = MemberStanding(true);
  standings_[local_identity_] = MemberStanding(true);
  ASSERT_TRUE(keys_->PutEpochKey(call_id, 3, ByteVector(kCallMediaKeyBytes, 0x33)));
  ASSERT_TRUE(ReceiveInviteWithKey(call_id, 5, 0x55, "account:~bob", {kCoord}));
  ASSERT_EQ(MediaEpoch(call_id), 5u);
  ReceivePair(call_id, 3, kCoord, 0x33);
  EXPECT_EQ(MediaEpoch(call_id), 5u) << "held before";
  ReceivePair(call_id, 4, kCoord, 0x44);
  EXPECT_EQ(MediaEpoch(call_id), 4u) << "never held: the coordinator's word, at any epoch";
}

// A device that is out of the call reads no key for it.
TEST_F(CallKeySenderTest, AKeyForACallThisDeviceLeftIsNotRead) {
  const std::string call_id = "call:key-after-leave";
  SeedInLiveGroupCall(call_id, /*coordinator=*/true);
  const uint32_t epoch = MediaEpoch(call_id);
  ASSERT_TRUE(OnCallsOwner([&] { return device_->Workflow().LeaveCall(call_id, LiveCallEndReason::LocalLeave); }));
  ReceivePair(call_id, epoch + 1, kCoord);
  EXPECT_EQ(MediaEpoch(call_id), epoch);
  EXPECT_FALSE(StoredKey(call_id, epoch + 1));
  ReceivePair("call:key-unknown", 1, kCoord);
  EXPECT_FALSE(StoredKey("call:key-unknown", 1));
}

// A roster taken with its key brings back someone whose leave made a key due: nothing is due for them any more, so the
// coordinator is not taken as gone for it.
TEST_F(CallKeySenderTest, SomeoneBackWithTheKeysRosterIsOwedNoKey) {
  const std::string call_id = "call:key-back";
  SeedInLiveGroupCall(call_id, /*coordinator=*/true);
  const std::string cara = "account:~cara";
  ASSERT_TRUE(Receive(CallControlType::CallLeave, CallControlCodec::EncodeLeave({call_id, cara}).value(), cara));
  CallParticipant left;
  left.call_id = call_id;
  left.identity = cara;
  left.state = CallParticipantState::Left;
  left.joined_at = util::NowUnixMs() - 60'000;
  ASSERT_TRUE(sessions_->UpsertParticipant(left));
  // The coordinator's accept was missed here: its roster counts for itself alone, until it is taken with its key.
  SetRow(call_id, kCoord, CallParticipantState::Ringing);
  const int64_t now = util::MonotonicNowMs();
  CallRosterDetail roster;
  roster.call_id = call_id;
  roster.media_epoch = MediaEpoch(call_id) + 1;
  for (const std::string& who : {std::string(kCoord), local_identity_, std::string("account:~bob"), cara}) {
    CallRosterEntry entry;
    entry.identity = who;
    entry.state = CallParticipantState::Joined;
    entry.joined_at = util::NowUnixMs() + 60'000;
    roster.participants.push_back(entry);
  }
  ASSERT_TRUE(Receive(CallControlType::CallRoster, CallControlCodec::EncodeRoster(roster).value(), kCoord));
  ASSERT_TRUE(ReceiveKey(call_id, roster.media_epoch, kCoord));
  ASSERT_EQ(MediaEpoch(call_id), roster.media_epoch);
  ASSERT_EQ(StateOf(call_id, cara), CallParticipantState::Joined);
  StepTo(now + CallKeyAuthority::kGiveUpMs + 5'000);
  EXPECT_EQ(StateOf(call_id, kCoord), CallParticipantState::Joined);
  EXPECT_EQ(StateOf(call_id, local_identity_), CallParticipantState::Joined);
}

// A device that missed every call_remove (it holds the guest as ringing) learns the removal from the key, from any
// member (the remover need not be in the call any more): the guest is Removed here, and a roster's newer join stamp
// takes them back nowhere.
TEST_F(CallRemovedSetComposeTest, AKeyFromAnyMemberCarriesTheRemoval) {
  const std::string call_id = "call:set-from-key";
  SeedWithGuestIn(call_id, CallParticipantState::Joined);
  const std::string erin = "account:~erin";
  CallMediaKeyDetail key;
  key.call_id = call_id;
  key.media_epoch = 2;
  key.media_key_id = "mk:2";
  key.media_key_b64 = Base64Encode(TestMediaKey());
  key.removals = {{erin, 1}};
  ASSERT_TRUE(Receive(CallControlType::CallMediaKey, CallControlCodec::EncodeMediaKey(key).value(), "account:~bob"))
      << "~bob, a plain member, is no remover: he carries the set";
  EXPECT_EQ(StateOf(call_id, erin), CallParticipantState::Removed);
  EXPECT_EQ(StoredCount(call_id, erin), 1);

  CallRosterDetail roster;
  roster.call_id = call_id;
  roster.media_epoch = MediaEpoch(call_id);
  CallRosterEntry in;
  in.identity = erin;
  in.state = CallParticipantState::Joined;
  in.brought_by = "account:~bob";
  in.joined_at = util::NowUnixMs() + 60'000;
  roster.participants = {in};
  ASSERT_TRUE(Receive(CallControlType::CallRoster, CallControlCodec::EncodeRoster(roster).value(), "account:~owner"));
  EXPECT_EQ(StateOf(call_id, erin), CallParticipantState::Removed) << "absence in that roster lifts nothing";
  EXPECT_FALSE(device_->Workflow().MayHoldCallKey(call_id, erin, KeyHandout::ToTheirRow));
}

// A late joiner learns the set with its invite: a guest named in it is Removed on its device from the start.
TEST_F(CallRemovedSetComposeTest, ALateJoinerLearnsTheSetFromItsInvite) {
  const std::string call_id = "call:set-late-joiner";
  standings_["account:peer"] = OwnerStanding();
  standings_["account:~bob"] = MemberStanding(true);
  standings_[local_identity_] = MemberStanding(true);
  CallInviteDetail invite;
  invite.call_id = call_id;
  invite.origin_group_id = "group:g";
  invite.inviter_identity = "account:peer";
  invite.invitee_identity = local_identity_;
  invite.media_epoch = 2;
  invite.media_key_id = "mk:2";
  invite.expires_at = util::NowUnixMs() + kDefaultCallInviteTtlMs;
  CallRosterEntry bob;
  bob.identity = "account:~bob";
  CallRosterEntry erin;
  erin.identity = "account:~erin";
  erin.state = CallParticipantState::Left;
  erin.brought_by = "account:~bob";
  invite.participants = {bob, erin};
  invite.removals = {{"account:~erin", 1}};
  ASSERT_TRUE(Receive(CallControlType::CallInvite, CallControlCodec::EncodeInvite(invite).value(), "account:peer"));
  EXPECT_EQ(StateOf(call_id, "account:~erin"), CallParticipantState::Removed);
  EXPECT_EQ(StateOf(call_id, "account:~bob"), CallParticipantState::Joined);
}

// An invite afresh lifts the removal (the next even count), and the lift travels like the removal; a stale copy of the
// removal after it changes nothing, and neither does an older app's call_remove without a number for one already out.
TEST_F(CallRemovedSetComposeTest, ALiftBeatsAStaleRemovalAndResendsCountOnce) {
  const std::string call_id = "call:set-lift";
  SeedWithGuestIn(call_id, CallParticipantState::Joined);
  const std::string erin = "account:~erin";
  ASSERT_TRUE(ReceiveSet(call_id, {{erin, 1}}, "account:~owner"));
  ASSERT_EQ(StateOf(call_id, erin), CallParticipantState::Removed);
  ASSERT_TRUE(ReceiveRemove(call_id, erin, "account:~owner")); // an older app's: no number
  EXPECT_EQ(StoredCount(call_id, erin), 1) << "already out: counted once";

  ASSERT_TRUE(ReceiveSet(call_id, {{erin, 2}}, "account:~bob")); // the lift, from the member who invited her afresh
  EXPECT_EQ(StateOf(call_id, erin), CallParticipantState::Left) << "lifted: she may join again";
  EXPECT_TRUE(device_->Workflow().MayHoldCallKey(call_id, erin, KeyHandout::ToTheirRow));
  ASSERT_TRUE(ReceiveSet(call_id, {{erin, 1}}, "account:~owner")); // a stale copy of the removal
  EXPECT_EQ(StateOf(call_id, erin), CallParticipantState::Left);
  EXPECT_EQ(StoredCount(call_id, erin), 2);

  CallRemoveDetail old_copy{call_id, erin, 1u}; // a late resend of the first removal, numbered
  ASSERT_TRUE(Receive(CallControlType::CallRemove, CallControlCodec::EncodeRemove(old_copy).value(), "account:~owner"));
  EXPECT_EQ(StateOf(call_id, erin), CallParticipantState::Left) << "older than the lift";
}

// Our own invite afresh of a removed guest lifts the removal and carries the lift; an invite of someone not removed
// changes no count.
TEST_F(CallRemovedSetComposeTest, OurInviteAfreshCarriesTheLift) {
  const std::string call_id = "call:set-our-lift";
  SeedRemovedGuest(call_id);
  const std::string erin = "account:~erin";
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->InviteParticipant(call_id, erin); }));
  EXPECT_EQ(CountIn(CallControlCodec::DecodeInvite(Detail(last_sent_invite_payload_)).value().removals, erin), 2u);
  EXPECT_EQ(StoredCount(call_id, erin), 2);
  (void)OnCallsOwner([&] { return csm_->InviteParticipant(call_id, erin); }); // ringing already: whatever it says
  EXPECT_EQ(StoredCount(call_id, erin), 2) << "not removed: no lift";
}

// At the set's bound (odd) the guest stays removed: our invite afresh cannot carry a lift, so it is not sent.
TEST_F(CallRemovedSetComposeTest, AtTheBoundNoInviteAfreshGoes) {
  const std::string call_id = "call:set-bound-invite";
  SeedRemovedGuest(call_id);
  const std::string erin = "account:~erin";
  ASSERT_TRUE(ReceiveSet(call_id, {{erin, CallRemovedSet::kMaxCount}}, "account:~bob"));
  EXPECT_EQ(StoredCount(call_id, erin), CallRemovedSet::kMaxCount);
  EXPECT_FALSE(OnCallsOwner([&] { return csm_->InviteParticipant(call_id, erin); }));
  EXPECT_EQ(InvitesTo(erin), 0u);
  EXPECT_EQ(StateOf(call_id, erin), CallParticipantState::Removed);
  EXPECT_EQ(StoredCount(call_id, erin), CallRemovedSet::kMaxCount);
}

// From the last even count a removal still lands on the bound, and a lift past it is ignored: removed it stays.
TEST_F(CallRemovedSetComposeTest, AtTheBoundARemovalLandsAndALiftPastItIsIgnored) {
  const std::string call_id = "call:set-bound-remove";
  SeedWithGuestIn(call_id, CallParticipantState::Joined);
  standings_[local_identity_] = OwnerStanding();
  const std::string erin = "account:~erin";
  ASSERT_TRUE(ReceiveSet(call_id, {{erin, CallRemovedSet::kMaxCount - 1}}, "account:~bob"));
  ASSERT_NE(StateOf(call_id, erin), CallParticipantState::Removed);
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->RemoveFromCall(call_id, erin); }));
  EXPECT_EQ(StateOf(call_id, erin), CallParticipantState::Removed);
  EXPECT_EQ(StoredCount(call_id, erin), CallRemovedSet::kMaxCount);
  ASSERT_TRUE(ReceiveSet(call_id, {{erin, CallRemovedSet::kMaxCount + 1}}, "account:~bob"));
  EXPECT_EQ(StateOf(call_id, erin), CallParticipantState::Removed);
  EXPECT_FALSE(device_->Workflow().MayHoldCallKey(call_id, erin, KeyHandout::ToTheirRow));
}

// A set filled with held entries for members (each with a row) cannot block a guest's removal: they give way first.
TEST_F(CallRemovedSetComposeTest, ASetFullOfHeldMembersStillTakesAGuestsRemoval) {
  const std::string call_id = "call:set-full-of-members";
  SeedWithGuestIn(call_id, CallParticipantState::Joined);
  standings_[local_identity_] = OwnerStanding();
  CallRemovals stuffed;
  for (size_t i = 0; i < CallRemovedSet::kMaxIdentities; ++i) {
    const std::string member = "account:~member" + std::to_string(i);
    standings_[member] = MemberStanding(false);
    CallParticipant row;
    row.call_id = call_id;
    row.identity = member;
    row.state = CallParticipantState::Joined;
    ASSERT_TRUE(sessions_->UpsertParticipant(row));
    stuffed.push_back({member, 1});
  }
  ASSERT_TRUE(ReceiveSet(call_id, stuffed, "account:~bob"));
  EXPECT_EQ(StateOf(call_id, "account:~member0"), CallParticipantState::Joined) << "held, never applied";

  const std::string erin = "account:~erin";
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->RemoveFromCall(call_id, erin); }));
  EXPECT_EQ(StateOf(call_id, erin), CallParticipantState::Removed);
  EXPECT_EQ(StoredCount(call_id, erin), 1);
  EXPECT_FALSE(device_->Workflow().MayHoldCallKey(call_id, erin, KeyHandout::ToTheirRow));
}

// The set comes only from the group: a sender this device's copy does not list as a member is ignored.
TEST_F(CallRemovedSetComposeTest, ANonMembersSetIsIgnored) {
  const std::string call_id = "call:set-stranger";
  SeedWithGuestIn(call_id, CallParticipantState::Joined);
  CallParticipant dan;
  dan.call_id = call_id;
  dan.identity = "account:~dan";
  dan.state = CallParticipantState::Joined;
  dan.brought_by = "account:~bob";
  ASSERT_TRUE(sessions_->UpsertParticipant(dan));
  ASSERT_TRUE(ReceiveSet(call_id, {{"account:~erin", 1}}, "account:~dan")); // another guest
  EXPECT_EQ(StateOf(call_id, "account:~erin"), CallParticipantState::Joined);
  EXPECT_EQ(StoredCount(call_id, "account:~erin"), 0);
}

// A set never reaches a member: one named is held, not applied, and applies only once they show as a guest.
TEST_F(CallRemovedSetComposeTest, AMembersNameIsHeldNotApplied) {
  const std::string call_id = "call:set-member";
  SeedWithGuestIn(call_id, CallParticipantState::Joined);
  ASSERT_TRUE(ReceiveSet(call_id, {{"account:~bob", 1}}, "account:~owner"));
  EXPECT_EQ(StateOf(call_id, "account:~bob"), CallParticipantState::Joined) << "members are never removed";
  EXPECT_EQ(StoredCount(call_id, "account:~bob"), 1) << "held";
}

// A restart: the set comes back from the rows' counts, a Removed row with none as 1, and goes with the next key.
TEST_F(CallRemovedSetComposeTest, TheSetIsRebuiltFromTheRows) {
  const std::string call_id = "call:set-rebuilt";
  SeedWithGuestIn(call_id, CallParticipantState::Joined);
  for (const auto& [who, state, n] : {std::tuple{std::string("account:~erin"), CallParticipantState::Removed, 0},
                                      std::tuple{std::string("account:~zed"), CallParticipantState::Left, 4}}) {
    CallParticipant row;
    row.call_id = call_id;
    row.identity = who;
    row.state = state;
    row.brought_by = "account:~bob";
    row.removal_n = n;
    ASSERT_TRUE(sessions_->UpsertParticipant(row));
  }
  ASSERT_TRUE(OnCallsOwner([&] { return device_->KeyExchange().SendCurrent(call_id, "account:~bob"); }));
  const CallRemovals sent = CallControlCodec::DecodeMediaKey(Detail(last_sent_key_payload_)).value().removals;
  EXPECT_EQ(CountIn(sent, "account:~erin"), 1u) << "a store without the count: a first removal";
  EXPECT_EQ(CountIn(sent, "account:~zed"), 4u);
}

// The direct pair's doorway takes a hello under the call's current epoch, or the one before for the key ring's grace
// after moving on (a handed clock), never an older one or one not taken here; who was taken out holds only those.
TEST_F(CallRemovedSetComposeTest, TheDoorwayTakesTheCurrentEpochOrTheOneBeforeInItsGrace) {
  const std::string call_id = "call:doorway-epoch";
  SeedRemovedGuest(call_id); // the removal moved the key to epoch 2
  CallSessionWorkflow& workflow = device_->Workflow();
  ASSERT_EQ(MediaEpoch(call_id), 2u);
  const int64_t moved_by = util::MonotonicNowMs(); // the move's time is at most this
  EXPECT_TRUE(workflow.TakesHelloEpoch(call_id, 2, moved_by));
  EXPECT_TRUE(workflow.TakesHelloEpoch(call_id, 1, moved_by)) << "the one before, inside the grace";
  EXPECT_FALSE(workflow.TakesHelloEpoch(call_id, 1, moved_by + live::LiveKeyRing::kPreviousEpochGraceMs))
      << "the one before, past the grace";
  EXPECT_TRUE(workflow.TakesHelloEpoch(call_id, 2, moved_by + 60'000)) << "the current one, any time";
  EXPECT_FALSE(workflow.TakesHelloEpoch(call_id, 3, moved_by)) << "one not taken here";
  for (int moves = 0; moves < 2; ++moves) {
    ASSERT_TRUE(OnCallsOwner([&] { return workflow.MaybeRotateMediaKey(call_id, std::string{}); }));
  }
  ASSERT_EQ(MediaEpoch(call_id), 4u);
  EXPECT_FALSE(workflow.TakesHelloEpoch(call_id, 2, util::MonotonicNowMs())) << "older than the one before";
  EXPECT_FALSE(workflow.TakesHelloEpoch("call:none", 1, util::MonotonicNowMs()));
  EXPECT_FALSE(workflow.MayHoldCallKey(call_id, "account:~erin", KeyHandout::ToTheirRow))
      << "the doorway's peer check: the removed guest's hello is refused at once";
}

TEST_F(CallGuestNeverJoinedTest, APlainMemberStillRemovesNoGuestWhoDeclined) {
  const std::string call_id = "call:member-remove-decliner";
  SeedWithGuestIn(call_id, CallParticipantState::Declined);
  EXPECT_FALSE(OnCallsOwner([&] { return csm_->RemoveFromCall(call_id, "account:~erin"); }));
  ASSERT_TRUE(ReceiveRemove(call_id, "account:~erin", "account:~bob"));
  EXPECT_EQ(MediaEpoch(call_id), 1u) << "nothing moves on a remove nobody may make";
  EXPECT_TRUE(media_keys_sent_to_.empty());
}

// A read of the call's people that fails never ends a call that may go on, and never keeps one that is certainly over.
// A 1:1 call needs no count: its one peer leaving or declining, or this device leaving, is the end. A group's call does
// what it can now and decides "is anyone left" once readable — or from the live call after a few failed reads.
TEST_F(CallSessionInboundComposeTest, AOneToOnePeerLeavingEndsTheCallWhenTheRosterCannotBeRead) {
  const std::string call_id = "call:leave-unread";
  ASSERT_NO_FATAL_FAILURE(SeedConnectedCall(call_id, /*group=*/false));
  const size_t summaries_before = summaries_.size();
  sessions_->fail_participant_lists = true; // the sender check reads; the roster read fails
  ASSERT_TRUE(PeerLeaves(call_id, "account:peer"));
  EXPECT_EQ(device_->Live().Phase(), CallPhase::Idle) << "a 1:1 call stayed open after its peer left";
  EXPECT_EQ(SessionState(call_id), CallSessionState::Ended);
  EXPECT_FALSE(media_->IsActive());
  EXPECT_GT(summaries_.size(), summaries_before) << "the call's line in the chat";
}

TEST_F(CallSessionInboundComposeTest, AOneToOneDeclineEndsTheCallWhenTheRosterCannotBeRead) {
  const std::string call_id = "call:decline-unread";
  SeedOffererRingingCall(call_id);
  OnCallsOwner([&] { device_->LiveCallsForTest().NoteOutboundStarted(call_id); });
  ASSERT_EQ(device_->Live().Phase(), CallPhase::OutboundCalling);
  CallDeclineDetail decline;
  decline.call_id = call_id;
  decline.identity = "account:peer";
  auto detail = CallControlCodec::EncodeDecline(decline);
  ASSERT_TRUE(detail);
  auto msg = CallControlCodec::BuildSystemMessage("thread:out", CallControlType::CallDecline, "Declined", *detail,
                                                  "account:peer");
  ASSERT_TRUE(msg);
  sessions_->fail_participant_lists = true;
  ASSERT_TRUE(OnCallsOwner([&] { return csm_->ApplyInboundControl(*msg, "account:peer"); }));
  EXPECT_EQ(device_->Live().Phase(), CallPhase::Idle) << "the only one asked said no";
  EXPECT_EQ(SessionState(call_id), CallSessionState::Ended);
}

TEST_F(CallSessionInboundComposeTest, OurOwnOneToOneLeaveEndsTheCallWhenTheRosterCannotBeRead) {
  const std::string call_id = "call:own-leave-unread";
  ASSERT_NO_FATAL_FAILURE(SeedConnectedCall(call_id, /*group=*/false));
  const size_t summaries_before = summaries_.size();
  sessions_->fail_participants = true;
  (void)OnCallsOwner([&] { return csm_->LeaveCall(call_id, LiveCallEndReason::LocalLeave); });
  EXPECT_EQ(device_->Live().Phase(), CallPhase::Idle);
  EXPECT_FALSE(media_->IsActive());
  EXPECT_EQ(SessionState(call_id), CallSessionState::Ended) << "a 1:1 call ends when this device leaves";
  EXPECT_GT(summaries_.size(), summaries_before) << "the final line in the chat";
}

TEST_F(CallSessionInboundComposeTest, OurOwnGroupLeaveCompletesButEndsItForNoOneWhenTheRosterCannotBeRead) {
  const std::string call_id = "call:own-group-leave-unread";
  ASSERT_NO_FATAL_FAILURE(SeedConnectedCall(call_id, /*group=*/true, {"account:peer", "account:peer2"}));
  sessions_->fail_participants = true;
  const int ended_before = sent_ended_;
  (void)OnCallsOwner([&] { return csm_->LeaveCall(call_id, LiveCallEndReason::LocalLeave); });
  EXPECT_EQ(device_->Live().Phase(), CallPhase::Idle) << "this device is out whatever the read said";
  EXPECT_FALSE(media_->IsActive());
  EXPECT_EQ(sent_ended_, ended_before) << "no call_ended on a failed read";
  EXPECT_EQ(SessionState(call_id), CallSessionState::Active) << "a group's call goes on for the others";
  auto line = store_->GetMessage("thread:1", GroupCallSummaryMessageId(call_id));
  EXPECT_TRUE(line && line->has_value()) << "this device's line, as on any group leave";
  sessions_->fail_participants = false;
  auto me = sessions_->FindParticipant(call_id, local_identity_);
  ASSERT_TRUE(me && me->has_value());
  EXPECT_EQ((*me)->state, CallParticipantState::Left);
}

TEST_F(CallSessionInboundComposeTest, AGroupPeerLeavingWithAnUnreadableRosterIsDecidedOnceReadable) {
  const std::string call_id = "call:group-leave-unread";
  // Ids that sort after this device's: it is the key's coordinator (the lowest id among those left).
  ASSERT_NO_FATAL_FAILURE(SeedConnectedCall(call_id, /*group=*/true, {"account:~leaver", "account:~stays"}));
  OnCallsOwner([&] { device_->Workflow().SetUnreadRosterRetryForTest(0); });
  sessions_->fail_participant_lists = true;
  ASSERT_TRUE(PeerLeaves(call_id, "account:~leaver"));
  EXPECT_EQ(LivePeers(call_id), std::vector<std::string>{"account:~stays"}) << "out of the live call at once";
  EXPECT_EQ(device_->Live().Phase(), CallPhase::InCall) << "a group's call goes on";
  EXPECT_EQ(SessionState(call_id), CallSessionState::Active);

  sessions_->fail_participant_lists = false; // readable again: the next sweep decides
  ASSERT_LT(local_identity_, std::string("account:~stays")) << "this device coordinates the key in this test";
  Sweep();
  EXPECT_EQ(MediaEpoch(call_id), 2u) << "the one who left keeps no working key";
  EXPECT_EQ(device_->Live().Phase(), CallPhase::InCall) << "~stays is still in it";
  EXPECT_EQ(device_->AloneUntilMs(call_id), 0) << "not alone";
}

TEST_F(CallSessionInboundComposeTest, AGroupEveryoneLeftWithARosterReadableAgainWaitsAloneThenLeaves) {
  const std::string call_id = "call:group-all-left";
  ASSERT_NO_FATAL_FAILURE(SeedConnectedCall(call_id, /*group=*/true));
  OnCallsOwner([&] { device_->Workflow().SetUnreadRosterRetryForTest(0); });
  sessions_->fail_participant_lists = true;
  ASSERT_TRUE(PeerLeaves(call_id, "account:peer"));
  EXPECT_EQ(device_->Live().Phase(), CallPhase::InCall);
  sessions_->fail_participant_lists = false;
  Sweep();
  EXPECT_GT(device_->AloneUntilMs(call_id), 0) << "nobody else: the alone wait (V053) starts";
  OnCallsOwner([&] {
    device_->Workflow().SetAloneSinceForTest(call_id, util::MonotonicNowMs() - CallSessionLogic::kAloneInGroupCallMs);
  });
  Sweep();
  EXPECT_EQ(device_->Live().Phase(), CallPhase::Idle) << "alone for the whole wait: left";
}

TEST_F(CallSessionInboundComposeTest, AGroupEveryoneLeftWithARosterThatNeverReadsEndsFromTheLiveCall) {
  const std::string call_id = "call:group-never-reads";
  ASSERT_NO_FATAL_FAILURE(SeedConnectedCall(call_id, /*group=*/true));
  OnCallsOwner([&] { device_->Workflow().SetUnreadRosterRetryForTest(0); });
  sessions_->fail_participant_lists = true;
  ASSERT_TRUE(PeerLeaves(call_id, "account:peer"));
  for (int i = 0; i < 6; ++i) { // past the bounded reads: decided from the live call (no peers left in it)
    Sweep();
  }
  EXPECT_GT(device_->AloneUntilMs(call_id), 0) << "the live call has nobody else: the alone wait starts";
  OnCallsOwner([&] {
    device_->Workflow().SetAloneSinceForTest(call_id, util::MonotonicNowMs() - CallSessionLogic::kAloneInGroupCallMs);
  });
  for (int i = 0; i < 6 && device_->Live().Phase() != CallPhase::Idle; ++i) {
    Sweep();
  }
  EXPECT_EQ(device_->Live().Phase(), CallPhase::Idle) << "never readable: left once the live call had nobody";
  EXPECT_FALSE(media_->IsActive());
}

TEST_F(CallSessionInboundComposeTest, AloneInAGroupCallWithAnUnreadableRosterIsAskedAgainNotLeft) {
  const std::string call_id = "call:alone-unread";
  ASSERT_NO_FATAL_FAILURE(SeedConnectedCall(call_id, /*group=*/true));
  const int64_t long_ago = util::MonotonicNowMs() - CallSessionLogic::kAloneInGroupCallMs - 1'000;
  OnCallsOwner([&] { device_->Workflow().SetAloneSinceForTest(call_id, long_ago); });
  sessions_->fail_participants = true;
  Sweep();
  EXPECT_EQ(device_->Live().Phase(), CallPhase::InCall) << "left on one failed read (the live call still has the peer)";
  EXPECT_GT(device_->AloneUntilMs(call_id), 0) << "still waited on: asked again";
}

// V067: a participant the group path takes as gone (nothing from them for the gone window) is a leave — the key
// rotates without them (V003) and the call goes on; the last one taken as gone leaves this device waiting alone (V053).
TEST_F(CallSessionInboundComposeTest, AParticipantLostIsTakenAsGoneAndTheLastOneLeavesUsWaitingAlone) {
  const std::string call_id = "call:group-lost";
  // Ids that sort after this device's: it is the key's coordinator (the lowest id among those left).
  ASSERT_NO_FATAL_FAILURE(SeedConnectedCall(call_id, /*group=*/true, {"account:~lost", "account:~stays"}));
  ASSERT_LT(local_identity_, std::string("account:~stays"));
  OnCallsOwner([&] { device_->Workflow().NoteParticipantLost(call_id, "account:~lost"); });
  EXPECT_EQ(LivePeers(call_id), std::vector<std::string>{"account:~stays"}) << "out of the live call";
  EXPECT_EQ(MediaEpoch(call_id), 2u) << "the one taken as gone keeps no working key";
  EXPECT_EQ(device_->Live().Phase(), CallPhase::InCall) << "a group's call goes on";
  EXPECT_EQ(device_->AloneUntilMs(call_id), 0) << "not alone";
  auto lost = sessions_->FindParticipant(call_id, "account:~lost");
  ASSERT_TRUE(lost && lost->has_value());
  EXPECT_EQ((*lost)->state, CallParticipantState::Left) << "the roster says so";

  OnCallsOwner([&] { device_->Workflow().NoteParticipantLost(call_id, "account:~lost"); });
  EXPECT_EQ(MediaEpoch(call_id), 2u) << "already out: a late report changes nothing";

  OnCallsOwner([&] { device_->Workflow().NoteParticipantLost(call_id, "account:~stays"); });
  EXPECT_GT(device_->AloneUntilMs(call_id), 0) << "the last other gone: the alone wait starts";
  EXPECT_EQ(device_->Live().Phase(), CallPhase::InCall) << "waiting for others, not ended";
}

// MC004: a device that is not the key's coordinator (of those who would remain) keeps someone it lost: its own path
// lost them, so it changes nothing — no Left, no rotation; the coordinator's roster says it if they are gone. When the
// coordinator is the one lost, the next in line (here this device) decides.
TEST_F(CallSessionInboundComposeTest, OnlyTheKeysCoordinatorTakesALostParticipantAsGone) {
  const std::string call_id = "call:group-cant-hear";
  // "account:!first" sorts before this device's id: it, not this device, coordinates the key among those who stay.
  ASSERT_NO_FATAL_FAILURE(SeedConnectedCall(call_id, /*group=*/true, {"account:!first", "account:~lost"}));
  ASSERT_LT(std::string("account:!first"), local_identity_);
  ASSERT_LT(local_identity_, std::string("account:~lost"));

  OnCallsOwner([&] { device_->Workflow().NoteParticipantLost(call_id, "account:~lost"); });
  auto lost = sessions_->FindParticipant(call_id, "account:~lost");
  ASSERT_TRUE(lost && lost->has_value());
  EXPECT_EQ((*lost)->state, CallParticipantState::Joined) << "kept: can't hear them here";
  EXPECT_EQ(MediaEpoch(call_id), 1u) << "no rotation of ours";
  EXPECT_EQ(LivePeers(call_id).size(), 2u) << "still in the live call";

  OnCallsOwner([&] { device_->Workflow().NoteParticipantLost(call_id, "account:!first"); });
  auto first = sessions_->FindParticipant(call_id, "account:!first");
  ASSERT_TRUE(first && first->has_value());
  EXPECT_EQ((*first)->state, CallParticipantState::Left) << "the coordinator lost: the next in line decides";
  EXPECT_EQ(MediaEpoch(call_id), 2u) << "and rotates without them";
  EXPECT_EQ(LivePeers(call_id), std::vector<std::string>{"account:~lost"});
}

TEST_F(CallSessionInboundComposeTest, ThisDeviceIsNeverTakenAsLostByItself) {
  const std::string call_id = "call:group-lost-self";
  ASSERT_NO_FATAL_FAILURE(SeedConnectedCall(call_id, /*group=*/true, {"account:peer", "account:peer2"}));
  OnCallsOwner([&] { device_->Workflow().NoteParticipantLost(call_id, local_identity_); });
  EXPECT_EQ(device_->Live().Phase(), CallPhase::InCall);
  EXPECT_EQ(MediaEpoch(call_id), 1u);
}

} // namespace
} // namespace pp::calls
