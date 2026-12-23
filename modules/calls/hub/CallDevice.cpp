#include "calls/hub/CallDevice.h"
#include "calls/hub/CallPlannedHopOf.h"

#include "calls/CallLiveSignalWire.h"
#include "calls/CallMediaFrameContext.h"

#include "core/types/Localized.h"
#include "calls/CallSessionQueries.h"
#include "calls/hub/CallControlClient.h"
#include "calls/hub/CallListenAddrsLogic.h"
#include "calls/CallAnswererKickLogic.h"
#include "live/LivePlannerSelectLogic.h"

#include "core/crypto/CryptoUtil.h"
#include "live/LiveAdaptation.h"
#include "calls/CallSessionLogic.h"
#include "delivery/DirectChatTargetFromContact.h"
#include "live/hub/LiveRelayCaps.h"
#include "delivery/types/SendRelayOptions.h"
#include "core/people/ContactIdentity.h"
#include "core/people/ContactTypes.h"
#include "core/people/MeshHopPolicy.h"
#include "common/runtime/AppRuntime.h"
#include "common/Utilities.h"
#include "live/transport/MonotonicClock.h"
#include "live/transport/MonotonicNowClock.h"

#include <algorithm>
#include <type_traits>
#include <variant>

#include "common/ValueJson.h"
#include "common/LogText.h"
#include "calls/types/Names.h"

namespace pp::calls {

namespace {

void PrefetchReachForIdentity(const std::function<void(const std::string&)>& fn, const std::string& identity) {
  if (!identity.empty() && fn) {
    fn(identity);
  }
}

void NoteCapsForIdentity(CallDevice& sessions, const IContactBook& contacts, const std::string& identity,
                         const CallPeerCaps& caps, const std::vector<std::string>& listen_multiaddrs) {
  if (!caps.present && listen_multiaddrs.empty()) {
    return;
  }
  std::vector<std::string> peer_ids = PeerIdsFromListenMultiaddrs(listen_multiaddrs);
  if (peer_ids.empty() && !identity.empty()) {
    if (auto found = contacts.FindByIdentity(identity, mesh::ContactIdKind::Account); found && found->has_value()) {
      const std::string peer_id = PeerIdFromContact(**found);
      if (!peer_id.empty()) {
        peer_ids.push_back(peer_id);
      }
    }
  }
  for (const std::string& peer_id : peer_ids) {
    if (caps.present) {
      sessions.NotePeerMediaRelayCap(peer_id, caps.media_relay);
    }
    if (IsAccountIdentityValue(identity)) {
      sessions.NoteMeshPeerIdForRelay(identity, peer_id);
    }
  }
}

} // namespace

CallDevice::CallDevice(const IThreadCatalog& threads, IThreadTranscript& transcript, IContactBook& contacts,
                       const ILocalAccount& account, ICallSessionStore& sessions, const CallReads& reads,
                       ICallMediaKeyStore& media_keys, CallDeliveryPorts delivery,
                       ILiveSessionConversation* conversation, LiveHost& host)
    : contacts_(contacts),
      sessions_(sessions),
      reads_(reads),
      media_keys_(media_keys),
      delivery_(std::move(delivery)),
      conversation_(conversation),
      host_(host),
      media_(host.SessionEngine()),
      device_(host.Device()),
      seat_(device_.Seat()),
      hop_service_(PlannedHopOfSessions(sessions), contacts, &device_),
      control_(transcript, account, sessions, delivery_),
      key_exchange_(sessions, media_keys,
                    CallMediaKeyExchange::Transport{
                        .send_media_key =
                            [this](const std::string& call_id, const std::string& peer, uint32_t epoch,
                                   const std::string& key_id, const ByteVector& key, const CallRemovals& removals) {
                              return control_.SendMediaKey(call_id, peer, epoch, key_id, key, removals);
                            }}),
      billing_(account),
      reach_signals_(control_),
      workflow_(threads, sessions, reads, hop_service_, key_exchange_, billing_, live_calls_, call_media_),
      peer_accounts_(contacts) {
  redirectLogger("CallDevice");
  live_policy_.SetRanking(&hop_service_.Ranking());
  BindSeat();
  call_media_.BindHopPathFactory([this](const std::string& call_id, const uint64_t serial, LiveSession& session,
                                        std::shared_ptr<std::atomic<bool>> carries) {
    return MakeHopPath(call_id, serial, session, std::move(carries));
  });
  live_calls_.SetOnChanged([this]() { NotifyCallStateChanged(); });
  BindWorkflowHostPorts();
  BindReachSignalPorts();
  // The doorway answers for calls' sessions (live-products LP001: it routes a hello by its session's namespace).
  if (auto registered = host_.Register(kCallIdPrefix, MakeDoorwayPorts()); !registered) {
    log().warning << "the doorway does not answer for calls: " << registered.error().message;
  }
}

CallDevice::~CallDevice() {
  // The doorway is the device's (LiveDevice) but answers with this device's ports: it goes first, then them.
  device_.DropDoorway();
  host_.Unregister(kCallIdPrefix);
}

CallHopPath::HostPorts CallDevice::MakeTopologyHostPorts() {
  CallHopPath::HostPorts ports;
  ports.local_account_identity = [this]() { return LocalIdentity(); };
  ports.call_media = [this](const std::string& call_id) { return call_media_.Media(call_id); };
  ports.fan_out_joined = [this](const std::string& call_id, CallControlType type, const std::string& detail,
                                const std::string& display, const std::string& skip) {
    return TopologyFanOutToJoined(call_id, type, detail, display, skip);
  };
  ports.send_direct = [this](const std::string& peer, CallControlType type, const std::string& detail,
                             const std::string& display) { return SendDirect(peer, type, detail, display); };
  ports.reach_peer = [this](const std::string& identity, std::function<void(bool)> done) {
    ReachPeer(identity, std::move(done));
  };
  return ports;
}

void CallDevice::ReachPeer(const std::string& identity, std::function<void(bool)> done) {
  if (!direct_deps_.IsUsable()) {
    done(false); // no mesh to probe through: nothing is concluded from it
    return;
  }
  if (!probe_reach_) {
    probe_reach_ = std::make_unique<mesh::PeerReachCoordinator>(direct_deps_.Reach());
  }
  std::string key = identity;
  if (auto mapped = MeshPeerIdForAccount(identity); mapped && mapped->has_value() && !(*mapped)->empty()) {
    key = **mapped;
  }
  mesh::PeerReachRequest request;
  request.keys.push_back(key);
  request.mode = mesh::PeerReachMode::Reach;
  // The circuit beside the dial from the start: a live member answers within the probe's budget even when only the
  // relay reaches it (kOwnerProbeBudgetMs).
  request.race_circuit = true;
  (void)probe_reach_->Ensure(std::move(request), [done = std::move(done)](mesh::PeerReachCoordinator::ReachRoe r) {
    done(static_cast<bool>(r));
  });
}

void CallDevice::OnHopReport(const HopReport& report) {
  std::visit(
      [this](const auto& r) {
        using R = std::decay_t<decltype(r)>;
        if constexpr (std::is_same_v<R, hop_report::Progress>) {
          live_calls_.NoteSessionPath(r.call_id, r.path);
        } else if constexpr (std::is_same_v<R, hop_report::Changed>) {
          NotifyRingChanged();
        } else if constexpr (std::is_same_v<R, hop_report::MediaError>) {
          SetLastMediaError({CallMediaErrorKind::Other, r.message, {}, r.user});
        } else if constexpr (std::is_same_v<R, hop_report::Activity>) {
          live_calls_.NoteActivity(r.call_id, r.text);
        } else if constexpr (std::is_same_v<R, hop_report::MediaAttempted>) {
          TopologyNoteMediaAttempted(r.call_id);
        } else if constexpr (std::is_same_v<R, hop_report::InboxSyncWanted>) {
          RequestInboxSync();
        } else if constexpr (std::is_same_v<R, hop_report::LeaveWanted>) {
          (void)TopologyLeaveCall(r.call_id);
        } else if constexpr (std::is_same_v<R, hop_report::ParticipantLost>) {
          workflow_.NoteParticipantLost(r.call_id, r.identity);
        } else if constexpr (std::is_same_v<R, hop_report::PublisherHeard>) {
          workflow_.NotePublisherHeard(r.call_id, r.identity);
        } else if constexpr (std::is_same_v<R, hop_report::RejoinWanted>) {
          if (auto asked = workflow_.RejoinCall(r.call_id); !asked) {
            log().warning << "cut off from call_id=" << pp::logging::LogId(r.call_id)
                          << " and cannot ask back in: " << asked.error().message;
          }
        } else {
          static_assert(!sizeof(R), "take every HopReport");
        }
      },
      report);
}

void CallDevice::BindWorkflowHostPorts() {
  CallSessionWorkflow::HostPorts ports;
  ports.wire = MakeWorkflowWirePorts();
  ports.duplex.schedule_start_direct = [this](const std::string& call_id, const std::string& peer, bool offerer) {
    ScheduleStartDirectMedia(call_id, peer, offerer);
  };
  ports.reach = MakeWorkflowReachPorts();
  workflow_.SetHostPorts(std::move(ports));
}

CallSessionWorkflow::WirePorts CallDevice::MakeWorkflowWirePorts() {
  CallSessionWorkflow::WirePorts ports;
  ports.local_account_identity = [this]() { return control_.LocalAccountIdentity(); };
  ports.send_direct = [this](const std::string& peer, CallControlType type, const std::string& detail,
                             const std::string& display,
                             bool urgent) { return control_.SendDirect(peer, type, detail, display, urgent); };
  ports.send_to_each = [this](const std::vector<std::string>& peers, CallControlType type, const std::string& detail,
                              const std::string& display) { control_.SendToEach(peers, type, detail, display); };
  ports.fan_out_joined = [this](const std::string& call_id, CallControlType type, const std::string& detail,
                                const std::string& display, const std::string& skip) {
    return control_.FanOutToJoined(call_id, type, detail, display, skip);
  };
  ports.fan_out_joined_and_ringing = [this](const std::string& call_id, CallControlType type, const std::string& detail,
                                            const std::string& display, const std::string& skip) {
    return control_.FanOutToJoinedAndRinging(call_id, type, detail, display, skip);
  };
  ports.send_summary = [this](const std::string& thread_id, const CallSummaryDetail& summary, bool local_only,
                              SummaryWrite write) {
    return control_.SendSummary(thread_id, summary, local_only, write);
  };
  // The conversation resolves where the call lands: the group's thread, else the DM with the inviter.
  ports.resolve_call_thread = [this](const std::string& inviter,
                                     const std::optional<std::string>& group_id) -> std::optional<std::string> {
    if (!conversation_) {
      return std::nullopt;
    }
    auto thread = conversation_->ThreadFor(inviter, group_id);
    if (!thread) {
      log().warning << "no thread for the call from " << pp::logging::LogId(inviter) << ": " << thread.error().message;
      return std::nullopt;
    }
    return *thread;
  };
  ports.build_roster_detail = [this](const std::string& call_id) { return BuildRosterDetail(call_id); };
  if (conversation_) {
    ports.group_members = [conversation = conversation_](const std::string& group_id) {
      return conversation->GroupMembers(group_id);
    };
    // V062: the conversation's standing, in the calls' words.
    ports.group_standing = [conversation = conversation_](const std::string& group_id, const std::string& account) {
      return CallStandingOf(conversation->StandingIn(group_id, account));
    };
    // MC002 1/3: the group's copy an invite carries, and the caller's compared (the conversation catches up).
    ports.group_copy_state = [conversation = conversation_](const std::string& group_id) {
      return conversation->CopyStateOf(group_id);
    };
    ports.note_group_copy = [conversation = conversation_](const std::string& group_id, const GroupCopyState& theirs,
                                                           const std::string& peer) {
      return conversation->NoteCopyState(group_id, theirs, peer);
    };
  }
  ports.grant_call_peers = delivery_.grant_call_peers;
  return ports;
}

void CallDevice::OnWorkflowReport(const WorkflowReport& report) {
  std::visit(
      [this](const auto& r) {
        using R = std::decay_t<decltype(r)>;
        if constexpr (std::is_same_v<R, workflow_report::Changed>) {
          NotifyRingChanged();
        } else if constexpr (std::is_same_v<R, workflow_report::Notice>) {
          last_error_ = r.message;
          last_error_key_ = r.key;
          NotifyCallStateChanged();
        } else if constexpr (std::is_same_v<R, workflow_report::InboxSyncFromWake>) {
          if (delivery_.sync_inbox_from_wake) {
            delivery_.sync_inbox_from_wake(true);
          }
        } else if constexpr (std::is_same_v<R, workflow_report::MissedGroupCall>) {
          if (delivery_.note_missed_group_call) {
            delivery_.note_missed_group_call(r.thread_id, r.video);
          }
        } else {
          static_assert(!sizeof(R), "take every WorkflowReport");
        }
      },
      report);
}

CallSessionWorkflow::ReachPorts CallDevice::MakeWorkflowReachPorts() {
  CallSessionWorkflow::ReachPorts ports;
  ports.register_peer_listen = [this](const std::string& identity, const std::vector<std::string>& mas) {
    if (mesh_.register_peer_listen_multiaddrs) {
      mesh_.register_peer_listen_multiaddrs(identity, mas);
    }
  };
  ports.note_caps_for_identity = [this](const std::string& identity, const CallPeerCaps& caps,
                                        const std::vector<std::string>& listen) {
    NoteCapsForIdentity(*this, contacts_, identity, caps, listen);
  };
  ports.note_call_peer_caps = [this](const std::string& call_id, const std::string& identity,
                                     const CallPeerCaps& caps) {
    if (mesh_.on_peer_caps) {
      mesh_.on_peer_caps(call_id, identity, caps);
    }
  };
  ports.parked_relays = [this]() -> std::vector<std::string> {
    return mesh_.parked_relays ? mesh_.parked_relays() : std::vector<std::string>{};
  };
  ports.note_call_peer_parked_relays = [this](const std::string& call_id, const std::vector<std::string>& relays) {
    if (mesh_.on_peer_parked_relays) {
      mesh_.on_peer_parked_relays(call_id, relays);
    }
  };
  ports.prefetch_reach = [this](const std::string& identity) {
    PrefetchReachForIdentity(mesh_.prefetch_peer_reach, identity);
  };
  ports.ensure_circuit_ready = [this]() {
    if (mesh_.ensure_circuit_ready) {
      mesh_.ensure_circuit_ready();
    }
  };
  ports.park_circuit = [this](int timeout_ms, std::function<void(bool)> done) {
    if (mesh_.park_circuit) {
      mesh_.park_circuit(timeout_ms, std::move(done));
    } else {
      done(false);
    }
  };
  ports.note_mesh_peer_id_for_relay = [this](const std::string& relay, const std::string& peer_id) {
    NoteMeshPeerIdForRelay(relay, peer_id);
  };
  ports.local_listen_multiaddrs = [this]() -> std::vector<std::string> {
    return mesh_.local_listen_multiaddrs ? mesh_.local_listen_multiaddrs() : std::vector<std::string>{};
  };
  ports.may_learn_our_address = [this](const std::string& peer) {
    return AllowsDirect(mesh_.address_disclosure, peer);
  };
  ports.local_peer_caps = [this]() -> CallPeerCaps {
    return mesh_.local_peer_caps ? mesh_.local_peer_caps() : CallPeerCaps{};
  };
  ports.local_mesh_peer_id = [this]() -> std::string {
    return mesh_.local_mesh_peer_id ? mesh_.local_mesh_peer_id() : std::string{};
  };
  return ports;
}

void CallDevice::BindReachSignalPorts() {
  CallReachSignals::CallPorts ports;
  ports.active_call_id = [this]() -> std::optional<std::string> {
    auto active = reads_.ActiveLocalCall();
    if (!active || !active->has_value()) {
      return std::nullopt;
    }
    return (*active)->call_id;
  };
  ports.pair_participant = [this](const std::string& call_id) { return PairParticipant(call_id); };
  ports.local_identity = [this]() -> std::string {
    auto local = LocalIdentity();
    return local ? *local : std::string{};
  };
  ports.local_caps = [this]() -> std::optional<CallPeerCaps> {
    return mesh_.local_peer_caps ? std::optional<CallPeerCaps>{mesh_.local_peer_caps()} : std::nullopt;
  };
  ports.local_listen_addrs = [this]() {
    return mesh_.local_listen_multiaddrs ? mesh_.local_listen_multiaddrs() : std::vector<std::string>{};
  };
  ports.local_peer_id = [this]() { return mesh_.local_mesh_peer_id ? mesh_.local_mesh_peer_id() : std::string{}; };
  ports.may_learn_our_address = [this](const std::string& peer) {
    return AllowsDirect(mesh_.address_disclosure, peer);
  };
  ports.register_listen = [this](const std::string& key, const std::vector<std::string>& addrs) {
    if (mesh_.register_peer_listen_multiaddrs) {
      mesh_.register_peer_listen_multiaddrs(key, addrs);
    }
  };
  ports.on_peer_caps = [this](const std::string& call_id, const std::string& identity, const CallPeerCaps& caps) {
    if (mesh_.on_peer_caps) {
      mesh_.on_peer_caps(call_id, identity, caps);
    }
  };
  reach_signals_.SetCallPorts(std::move(ports));
}

// --- UI intents (V037) ---------------------------------------------------------------------------

void CallDevice::NotifyCallStateChanged() {
  if (on_call_state_changed_) {
    on_call_state_changed_();
  }
}

std::string CallDevice::AcceptingCallId() const {
  return live_calls_.AcceptingCallId();
}

void CallDevice::KickAnswererAfterAccept(const std::string& call_id) {
  if (!live_calls_.AllowsDirectPath(call_id)) {
    log().info << "AcceptSucceeded skip KickAnswerer StartDuplex call_id=" << pp::logging::LogId(call_id)
               << " status=" << CallMediaStatusName(live_calls_.Status(call_id));
    return;
  }
  log().info << "AcceptSucceeded KickAnswererDirectMedia StartDuplex arm call_id=" << pp::logging::LogId(call_id);
  KickAnswererDirectMediaIfArmed(call_id);
  // Once more, as the next event: the first kick can land before the 1:1 start is armed.
  outbox_.Emit(session_event::AnswererKickRetry{call_id});
}

void CallDevice::OnDirectMediaFailed(const std::string& call_id, const LiveCallFailure& failure) {
  const LiveCall* call = live_calls_.Find(call_id);
  if (!call || !call->IsOpen()) {
    return;
  }
  if (IsGroupCall(call_id)) {
    // A group call's failed pair waits for the group's relay (LS009 change 1, amended 2026-12-11): two answering at
    // once, the owner's relay take closes the pair it was connecting with one of them (change 7), whose own count may
    // still say two. The owner's relay takes the call; nothing within the attach wait (45 s): it leaves.
    if (CallMedia* media = call_media_.Find(call_id)) {
      log().info << "group call's pair failed: waiting for the group's relay call_id=" << pp::logging::LogId(call_id);
      live_calls_.NoteDirectHandedToHop(call_id);
      media->WaitForGroupRelay();
      return;
    }
  }
  // A failed pair ends a 1:1 call for this member (LS009 change 1).
  live_calls_.NoteMediaFailure(call_id, failure);
  // As the next event: the leave stops the media and the path, never inside the path's report.
  outbox_.Emit(session_event::EndOnMediaFailure{call_id});
}

bool CallDevice::IsGroupCall(const std::string& call_id) const {
  auto session = sessions_.LoadSession(call_id);
  if (!session || !session->has_value()) {
    return false;
  }
  auto offered = sessions_.ListParticipants(call_id);
  return CallSessionLogic::IsGroupCall(**session, offered ? offered->size() : 0);
}

void CallDevice::EndOnMediaFailure(const std::string& call_id) {
  const LiveCall* call = live_calls_.Find(call_id);
  if (!call || !call->IsOpen()) {
    return; // ended meanwhile (the peer's leave, ours)
  }
  log().info << "1:1 call ends: its media failed call_id=" << pp::logging::LogId(call_id);
  if (auto left = LeaveCall(call_id, LiveCallEndReason::MediaUnavailable); !left) {
    log().warning << "ending a failed call failed call_id=" << pp::logging::LogId(call_id)
                  << " err=" << left.error().message;
  }
}

void CallDevice::RetryAnswererKick(const std::string& call_id) {
  const LiveCall* active = live_calls_.Active();
  if (!active || active->Id() != call_id || !live_calls_.AllowsDirectPath(call_id)) {
    return;
  }
  if (media_.IsActive() && media_.ActiveSessionId() == call_id) {
    return;
  }
  log().info << "AcceptSucceeded retry KickAnswererDirectMedia StartDuplex call_id=" << pp::logging::LogId(call_id);
  KickAnswererDirectMediaIfArmed(call_id);
}

void CallDevice::SetOutbox(OwnerOutbox<SessionEvent> outbox) {
  outbox_ = std::move(outbox);
  workflow_.SetOutbox(outbox_.For<WorkflowEvent>([](WorkflowEvent event) { return SessionEvent{std::move(event)}; }));
  workflow_.SetReports(outbox_.For<WorkflowReport>(
      [](WorkflowReport report) { return SessionEvent{session_event::FromWorkflow{std::move(report)}}; }));
  hop_service_.SetOutbox(outbox_.For<LiveHopPlanningEvent>(
      [](LiveHopPlanningEvent event) { return SessionEvent{session_event::ForHopService{std::move(event)}}; }));
}

void CallDevice::Handle(SessionEvent& event) {
  std::visit(
      [this](auto& e) {
        using E = std::decay_t<decltype(e)>;
        if constexpr (std::is_same_v<E, session_event::AnswererKickRetry>) {
          RetryAnswererKick(e.call_id);
        } else if constexpr (std::is_same_v<E, session_event::EndOnMediaFailure>) {
          EndOnMediaFailure(e.call_id);
        } else if constexpr (std::is_same_v<E, WorkflowEvent>) {
          workflow_.Handle(e);
        } else if constexpr (std::is_same_v<E, session_event::ForHopPath>) {
          if (CallMedia* call = call_media_.Find(e.call_id)) {
            call->HandleHopEvent(e.serial, e.event);
          }
        } else if constexpr (std::is_same_v<E, session_event::ForDirectPath>) {
          if (CallMedia* call = call_media_.Find(e.call_id)) {
            call->HandleDirectEvent(e.serial, e.event);
          }
        } else if constexpr (std::is_same_v<E, session_event::ForSession>) {
          if (CallMedia* call = call_media_.Find(e.call_id)) {
            call->HandleLiveEvent(e.event);
          }
        } else if constexpr (std::is_same_v<E, session_event::FromDirectPath>) {
          if (CallMedia* call = call_media_.Find(e.call_id); call && call->IsDirectPath(e.serial)) {
            OnDirectReport(e.report);
          }
        } else if constexpr (std::is_same_v<E, session_event::ForHopService>) {
          hop_service_.Handle(e.event);
        } else if constexpr (std::is_same_v<E, session_event::ForDoorway>) {
          if (LiveDoorway* doorway = device_.Doorway(); doorway && e.generation == doorway_generation_) {
            doorway->Handle(e.event);
          }
        } else if constexpr (std::is_same_v<E, session_event::FromHopPath>) {
          OnHopReport(e.report);
        } else if constexpr (std::is_same_v<E, session_event::FromWorkflow>) {
          OnWorkflowReport(e.report);
        } else {
          static_assert(!sizeof(E), "route every SessionEvent");
        }
      },
      event);
}

void CallDevice::OnDirectReport(const DirectReport& report) {
  std::visit(
      [this](const auto& r) {
        using R = std::decay_t<decltype(r)>;
        if constexpr (std::is_same_v<R, direct_report::Progress>) {
          live_calls_.NoteSessionPath(r.call_id, r.path);
        } else if constexpr (std::is_same_v<R, direct_report::Connected>) {
          live_calls_.NoteMediaConnected(r.call_id);
        } else if constexpr (std::is_same_v<R, direct_report::HandedToHop>) {
          live_calls_.NoteDirectHandedToHop(r.call_id);
        } else if constexpr (std::is_same_v<R, direct_report::MediaFailed>) {
          OnDirectMediaFailed(r.call_id, r.failure);
        } else if constexpr (std::is_same_v<R, direct_report::PeerEnded>) {
          workflow_.NotePeerEndedCall(r.call_id, r.peer_identity);
        } else if constexpr (std::is_same_v<R, direct_report::MediaAttempted>) {
          live_calls_.NoteMediaAttempted(r.call_id);
        } else if constexpr (std::is_same_v<R, direct_report::Changed>) {
          NotifyRingChanged();
        } else if constexpr (std::is_same_v<R, direct_report::MediaError>) {
          SetLastMediaError({r.kind, r.message, {}, r.user});
        } else if constexpr (std::is_same_v<R, direct_report::InboxSyncWanted>) {
          RequestInboxSync();
        } else if constexpr (std::is_same_v<R, direct_report::Arrived>) {
          ApplyArrival(r.call_id, r.identity, r.peer_id);
        } else if constexpr (std::is_same_v<R, direct_report::AcceptOnLeg>) {
          ApplyAcceptOnLeg(r);
        } else {
          static_assert(!sizeof(R), "take every DirectReport");
        }
      },
      report);
}

void CallDevice::SetInitiationBillingStore(IInitiationBillingBook* store) {
  billing_.SetStore(store);
}

void CallDevice::SetMediaRelayDeps(MediaRelayDeps deps) {
  call_media_.ForEachHopPath([](CallHopPath& hop) { hop.UnwatchRelay(); }); // the old relay is still alive
  hop_service_.SetMediaRelayDeps(std::move(deps));
  call_media_.ForEachHopPath([](CallHopPath& hop) { hop.OnRelayDepsChanged(); });
}

// Port setters swap a snapshot; the workflow / topology host ports (bound once in the ctor) read the current snapshot
// per call — never rebuilt under a running caller.

CallHopArmingPorts CallDevice::MakeHopArmingPorts() {
  CallHopArmingPorts ports;
  ports.hop_ops_allowed = [this]() { return live_calls_.AllowsHopPath(); };
  ports.soft_migrate_may_arm = [this]() { return live_calls_.SoftMigrateMayArm(); };
  ports.arming_debug_name = [this]() { return CallMediaStatusName(live_calls_.Status()); };
  return ports;
}

CallDirectArmingPorts CallDevice::DirectArmingPorts() {
  CallDirectArmingPorts ports;
  ports.direct_ops_allowed = [this]() { return live_calls_.AllowsDirectPath(); };
  ports.arming_debug_name = [this]() { return CallMediaStatusName(live_calls_.Status()); };
  return ports;
}

void CallDevice::BindSeat() {
  call_media_.BindMediaResources(&media_, &seat_, &live_policy_);
  call_media_.BindLiveEvents([this](const std::string& call_id) {
    return outbox_.For<LiveEvent>(
        [call_id](LiveEvent event) { return SessionEvent{session_event::ForSession{call_id, std::move(event)}}; });
  });
  call_media_.BindDataEvents([this](const CallDataEvent& data) {
    if (on_call_data_) {
      on_call_data_(data);
    }
  });
  seat_.SetTeardownHooks(
      [this](const std::string& call_id) {
        if (CallMedia* call = call_media_.Find(call_id)) {
          call->OnMediaStopped();
        }
      },
      [this](const std::string& call_id, uint64_t epoch_at_post, bool force) {
        StopMediaForSeat(call_id, epoch_at_post, force);
      });
}

void CallDevice::StopMediaForSeat(const std::string& call_id, const uint64_t epoch_at_post, const bool force) {
  if (!force && seat_.Epoch() != epoch_at_post) {
    log().info << "MediaSeat stop skip stale call_id=" << pp::logging::LogId(call_id)
               << " posted_epoch=" << epoch_at_post << " seat_epoch=" << seat_.Epoch();
    return;
  }
  if (CallMedia* call = call_media_.Find(call_id)) {
    call->StopMedia();
    return;
  }
  if (media_.IsActive() || media_.IsPacketMode()) { // a leftover with no live call here
    media_.Stop();
  }
}

void CallDevice::AttachDirectPath(CallDirectPathDeps deps) {
  if (!deps.IsUsable()) {
    DropDirectPath();
    return;
  }
  if (direct_deps_.transport != deps.transport) {
    DropDirectPath(); // the paths and the doorway rode the old transport
    BuildDoorway(*deps.transport);
  } else {
    call_media_.ForEachDirectPath([&deps](CallDirectPath& path) { path.AttachReach(deps); });
  }
  live_policy_.SetPathPolicySource(deps.path_policy); // the 1:1 paths built or kept ask it (k6)
  probe_reach_.reset();                               // it rode the old deps
  direct_deps_ = std::move(deps);
  call_media_.BindDirectPathFactory([this](const std::string& call_id, const uint64_t serial, LiveSession& session,
                                           std::shared_ptr<std::atomic<bool>> carries) {
    return MakeDirectPath(call_id, serial, session, std::move(carries));
  });
}

std::unique_ptr<CallDirectPath> CallDevice::MakeDirectPath(const std::string& call_id, const uint64_t serial,
                                                           LiveSession& session,
                                                           std::shared_ptr<std::atomic<bool>> hop_carries_media) {
  if (!direct_deps_.IsUsable()) {
    return nullptr;
  }
  // The path's clocks are this process's: the one util::MonotonicNowMs reads, and steady_clock for its short waits.
  auto path = std::make_unique<CallDirectPath>(call_id, AsDirectPathQueries(), sessions_, media_keys_, session,
                                               *direct_deps_.transport, direct_deps_.Reach(),
                                               MonotonicNowClock::Process(), MonotonicClock::Process());
  path->SetOutbox(outbox_.For<DirectPathEvent>([call_id, serial](DirectPathEvent event) {
    return SessionEvent{session_event::ForDirectPath{call_id, serial, std::move(event)}};
  }));
  path->SetReports(outbox_.For<DirectReport>([call_id, serial](DirectReport report) {
    return SessionEvent{session_event::FromDirectPath{call_id, serial, std::move(report)}};
  }));
  path->AttachReach(direct_deps_);
  path->SetLivePolicy(&live_policy_);
  path->SetDirectArmingPorts(DirectArmingPorts());
  path->SetSeatPorts(DirectSeatPorts());
  path->SetHopCarriesMediaFlag(std::move(hop_carries_media));
  return path;
}

std::unique_ptr<CallHopPath> CallDevice::MakeHopPath(const std::string& call_id, const uint64_t serial,
                                                     LiveSession& session,
                                                     std::shared_ptr<std::atomic<bool>> hop_carries_media) {
  auto path = std::make_unique<CallHopPath>(call_id, sessions_, workflow_, contacts_, session, hop_service_,
                                            MonotonicNowClock::Process());
  path->SetCarriesMediaFlag(std::move(hop_carries_media));
  path->SetOutbox(outbox_.For<HopPathEvent>([call_id, serial](HopPathEvent event) {
    return SessionEvent{session_event::ForHopPath{call_id, serial, std::move(event)}};
  }));
  path->SetReports(outbox_.For<HopReport>(
      [](HopReport report) { return SessionEvent{session_event::FromHopPath{std::move(report)}}; }));
  path->SetMediaKeyStore(&media_keys_);
  path->SetHostPorts(MakeTopologyHostPorts());
  path->SetHopArmingPorts(MakeHopArmingPorts());
  path->SetSeatPorts(MakeTopologySeatPorts());
  path->OnRelayDepsChanged(); // watch the relay client the device has now
  return path;
}

CallMedia::View CallDevice::ActivePathsView() const {
  const LiveCall* active = live_calls_.Active();
  const CallMedia* call = active ? call_media_.Peek(active->Id()) : nullptr;
  return call ? call->PathsView() : CallMedia::View{};
}

void CallDevice::SetDirectPathFactoryForTest(CallDirectPathFactory make) {
  call_media_.DropDirectPaths();
  if (make) {
    call_media_.BindDirectPathFactory(std::move(make));
  } else if (direct_deps_.IsUsable()) {
    call_media_.BindDirectPathFactory([this](const std::string& call_id, const uint64_t serial, LiveSession& session,
                                             std::shared_ptr<std::atomic<bool>> carries) {
      return MakeDirectPath(call_id, serial, session, std::move(carries));
    });
  } else {
    call_media_.BindDirectPathFactory({});
  }
}

void CallDevice::DetachDirectPathReach() {
  call_media_.ForEachDirectPath([](CallDirectPath& path) { path.DetachReach(); });
}

void CallDevice::PrepareDirectPathForStop(const int wait_ms) {
  call_media_.BindDirectPathFactory({}); // no new path while the mesh stops
  call_media_.ForEachDirectPath([wait_ms](CallDirectPath& path) { path.PrepareForTeardown(wait_ms); });
  if (LiveDoorway* doorway = device_.Doorway()) {
    doorway->Shutdown(); // the handler dropped: late streams reach nothing
  }
}

void CallDevice::BuildDoorway(ILiveTransport& transport) {
  const uint64_t generation = ++doorway_generation_;
  (void)host_.BuildDoorway(transport, outbox_.For<DoorwayEvent>([generation](DoorwayEvent event) {
    return SessionEvent{session_event::ForDoorway{generation, std::move(event)}};
  }));
}

LiveInboundPorts CallDevice::MakeDoorwayPorts() {
  LiveInboundPorts ports;
  ports.session_open = [this](const std::string& call_id) {
    auto session = sessions_.LoadSession(call_id);
    return session && session->has_value() && (*session)->state != CallSessionState::Ended;
  };
  ports.takes_pair = [this](const std::string& call_id) {
    // The relay has the call (seated, or a take on its way): a pair hello is refused as one for an ended call (LS009
    // change 7), not accepted and then ignored.
    CallMedia* media = call_media_.Find(call_id);
    return !media || !media->RelayHasIt();
  };
  ports.frame_context = [](const std::string& call_id) { return CallMediaPairContext(call_id); };
  // Privacy: a relay-only pair's answer takes the peer's set relay-only, whatever reach the offerer dialed with.
  ports.relay_only = [this](const std::string& call_id) { return live_policy_.PathPolicy(call_id).relay_only; };
  // Who was taken out holds an older key: a hello under it is refused after the rotation's grace, and one from a peer
  // the key gate refuses is refused at once (MC007). A PeerId not mapped to an account is left to the epoch.
  ports.may_take = [this](const std::string& call_id, const std::string& peer_key) {
    std::string identity = peer_key;
    if (identity.rfind("account:", 0) != 0) {
      auto mapped = RelayIdentityForMeshPeerId(call_id, peer_key);
      if (!mapped || !mapped->has_value() || (*mapped)->empty()) {
        return true;
      }
      identity = **mapped;
    }
    return workflow_.MayHoldCallKey(call_id, identity, KeyHandout::ToTheirRow);
  };
  ports.load_key = [this](const std::string& call_id, const uint32_t epoch) -> std::optional<ByteVector> {
    if (!workflow_.TakesHelloEpoch(call_id, epoch, util::MonotonicNowMs())) {
      log().info << "Inbound hello under an epoch not taken now call_id=" << pp::logging::LogId(call_id)
                 << " epoch=" << epoch;
      return std::nullopt;
    }
    if (auto key = media_keys_.LoadEpochKey(call_id, epoch); key && key->has_value()) {
      return **key;
    }
    return std::nullopt;
  };
  ports.on_accepted = [this](const LiveInboundHello& hello) {
    // The call's own media takes it (its 1:1 path built now when it has none yet).
    CallMedia* call = call_media_.Media(hello.session_id);
    return call ? call->AcceptInbound(hello) : LivePairCallbacks{};
  };
  return ports;
}

void CallDevice::DropDirectPath() {
  call_media_.BindDirectPathFactory({});
  device_.DropDoorway();
  call_media_.DropDirectPaths();
  probe_reach_.reset();
  direct_deps_ = {};
}

void CallDevice::OnLocalNetworkMoved() {
  const LiveCall* active = live_calls_.Active();
  if (CallMedia* call = active ? call_media_.Find(active->Id()) : nullptr) {
    call->OnLocalNetworkMoved();
  }
}

void CallDevice::OnPathPolicyChanged(const std::string& call_id) {
  if (CallMedia* call = call_media_.Find(call_id)) {
    call->OnPathPolicyChanged();
  }
}

bool CallDevice::IsDirectConnectInFlight() const {
  return ActivePathsView().direct.connect_inflight;
}

CallDirectSeatPorts CallDevice::DirectSeatPorts() {
  CallDirectSeatPorts ports;
  LiveMediaClaim* seat = &seat_;
  ports.acquire = [seat](const std::string& call_id) { return seat->Acquire(call_id); };
  ports.allows_path_op = [seat](const LiveMediaClaim::Token& token) { return seat->AllowsPathOp(token); };
  ports.current_token = [seat]() { return seat->CurrentToken(); };
  ports.bound_call_id = [seat]() { return seat->BoundSessionId(); };
  ports.note_start = [seat](const std::string& call_id) { seat->NoteStart(call_id); };
  return ports;
}

CallHopPathSeatPorts CallDevice::MakeTopologySeatPorts() {
  CallHopPathSeatPorts ports;
  LiveMediaClaim* seat = &seat_;
  ports.is_bound = [seat](const std::string& call_id) { return seat->IsBound(call_id); };
  ports.bound_call_id = [seat]() { return seat->BoundSessionId(); };
  ports.acquire = [seat](const std::string& call_id) { return seat->Acquire(call_id); };
  ports.allows_path_op = [seat](const LiveMediaClaim::Token& token) { return seat->AllowsPathOp(token); };
  ports.note_start = [seat](const std::string& call_id) { seat->NoteStart(call_id); };
  return ports;
}

void CallDevice::ScheduleStartDirectMedia(const std::string& call_id, const std::string& peer_identity, bool offerer) {
  if (!live_calls_.AllowsDirectPath(call_id)) {
    log().info << "ScheduleStartDirectMedia skipped (Status disallows Bridge) call_id=" << pp::logging::LogId(call_id)
               << " status=" << CallMediaStatusName(live_calls_.Status(call_id))
               << " armed=" << CallArmedPlannerName(live_calls_.ArmedPlanner(call_id));
    return;
  }
  // The device is signaling-only for duplex start — the call's `CallMedia` takes the seat and has the
  // direct driver connect.
  log().info << "ScheduleStartDirectMedia libp2p role=" << (offerer ? "offerer" : "answerer")
             << " call_id=" << pp::logging::LogId(call_id) << " peer=" << pp::logging::LogId(peer_identity);
  CallMedia* call_media = call_media_.Media(call_id);
  if (auto begun =
          call_media ? call_media->BeginDirect(peer_identity, offerer) : Roe<void>(Error("no live call for media"));
      !begun) {
    log().error << "ScheduleStartDirectMedia: " << begun.error().message << " call_id=" << pp::logging::LogId(call_id);
    last_media_error_ = CallMediaError{CallMediaErrorKind::Other, Localized("call.error.media_unavailable"),
                                       "call.error.media_unavailable"};
    NotifyRingChanged();
  }
}

void CallDevice::KickAnswererDirectMediaIfArmed(const std::string& call_id) {
  if (call_id.empty()) {
    log().info << "KickAnswererDirectMediaIfArmed skip (empty call_id)";
    return;
  }
  std::string peer;
  if (!workflow_.PeekPendingAnswererKick(call_id, &peer)) {
    auto resolved = reads_.PeerIdentityForCall(call_id);
    if (resolved && resolved->has_value()) {
      peer = **resolved;
    }
  }
  CallAnswererKickDecisionInput in;
  in.allows_direct_path = live_calls_.AllowsDirectPath(call_id);
  // IsActive alone — do not require tx/connected (capture lags StartDuplex; dogfood e157 thrash).
  in.media_already_active_same_call = media_.IsActive() && media_.ActiveSessionId() == call_id;
  in.peer_nonempty = !peer.empty();
  if (!ShouldKickAnswererDirectMedia(in)) {
    if (!in.allows_direct_path) {
      log().info << "KickAnswererDirectMediaIfArmed skip (Status disallows Bridge) call_id="
                 << pp::logging::LogId(call_id) << " status=" << CallMediaStatusName(live_calls_.Status(call_id));
    } else if (in.media_already_active_same_call) {
      log().info << "KickAnswererDirectMediaIfArmed skip (media already active) call_id="
                 << pp::logging::LogId(call_id);
    } else {
      log().warning << "KickAnswererDirectMediaIfArmed no peer call_id=" << pp::logging::LogId(call_id);
    }
    return;
  }
  log().info << "KickAnswererDirectMediaIfArmed call_id=" << pp::logging::LogId(call_id)
             << " peer=" << pp::logging::LogId(peer);
  ScheduleStartDirectMedia(call_id, peer, false);
}

LiveRelayHealth CallDevice::HopHealth() const {
  return ActivePathsView().hop_health;
}

std::optional<std::string> CallDevice::PairParticipant(const std::string& call_id) const {
  if (const CallMedia* call = call_media_.Peek(call_id); call && call->DirectIfBuilt()) {
    if (std::string peer = call->DirectIfBuilt()->PairPeer(); !peer.empty()) {
      return peer; // the participant the pair runs with
    }
  }
  auto peer = reads_.PeerIdentityForCall(call_id); // no pair running: the rows' first other participant
  if (!peer || !peer->has_value()) {
    return std::nullopt;
  }
  return **peer;
}

LiveSessionView CallDevice::SessionView() const {
  const LiveCall* active = live_calls_.Active();
  const CallMedia* call = active ? call_media_.Peek(active->Id()) : nullptr;
  return call ? call->SessionView() : LiveSessionView{};
}

LiveLinkCounters CallDevice::MediaLinkCounters() const {
  return ActivePathsView().direct.link;
}

std::string CallDevice::MediaPathKind() const {
  return ActivePathsView().direct.media_path_kind;
}

bool CallDevice::IsSfuAttached() const {
  return ActivePathsView().hop_attached;
}

void CallDevice::ClearLastMediaErrorIf(const CallMediaError& seen) {
  if (last_media_error_ && *last_media_error_ == seen) {
    last_media_error_.reset();
  }
}

std::optional<CallMediaError> CallDevice::TakeLastMediaError() {
  auto out = std::move(last_media_error_);
  last_media_error_.reset();
  return out;
}

Roe<void> CallDevice::SendCallData(const std::string& call_id, const std::vector<uint8_t>& message,
                                   const uint16_t lifetime_ms) {
  CallMedia* media = call_media_.Find(call_id);
  if (!media) {
    return Error("no live call media for " + call_id);
  }
  return media->SendData(message, lifetime_ms);
}

void CallDevice::SetOnRingChanged(RingChangedFn callback) {
  on_ring_changed_ = std::move(callback);
}

void CallDevice::SetOnRingChangedMesh(RingChangedFn callback) {
  on_ring_changed_mesh_ = std::move(callback);
}

void CallDevice::NotePeerMediaRelayCap(const std::string& peer_id, bool media_relay) {
  // Topology owns SoftMigrate nudge (N≥3 / attach-wait only — V038).
  if (media_relay_caps_.Note(peer_id, media_relay)) {
    if (auto active = reads_.ActiveLocalCall(); active && active->has_value()) {
      if (CallMedia* call = call_media_.Find((*active)->call_id)) {
        call->OnPeerMediaRelayCapLearned(peer_id);
      }
    }
  }
}

void CallDevice::NoteMeshPeerIdForRelay(const std::string& relay_identity, const std::string& peer_id) {
  if (mesh_.note_peer_device && relay_identity.rfind("account:", 0) == 0) {
    mesh_.note_peer_device(relay_identity, peer_id);
  }
  if (!peer_accounts_.Learn(relay_identity, peer_id)) {
    return;
  }
  call_media_.ForEachDirectPath([&](CallDirectPath& path) { path.NotePeerIdRelayMapping(peer_id, relay_identity); });
}

bool CallDevice::PeerHasMediaRelayCap(const std::string& peer_id) const {
  return media_relay_caps_.Has(peer_id);
}

std::vector<std::string> CallDevice::ListMediaRelayCapablePeerIds() const {
  return media_relay_caps_.ListCapable();
}

void CallDevice::NotifyRingChanged() {
  if (on_ring_changed_mesh_) {
    on_ring_changed_mesh_();
  }
  if (on_ring_changed_) {
    on_ring_changed_();
  }
}

Roe<CallRosterDetail> CallDevice::BuildRosterDetail(const std::string& call_id) const {
  return call_queries::RosterDetail(sessions_, call_id);
}

void CallDevice::StopMediaIfCall(const std::string& call_id) {
  // The device is signaling-only for duplex stop: the call registry releases the seat (Detach-then-Stop).
  call_media_.StopMedia(call_id);
}

Roe<void> CallDevice::MaybeRotateMediaKey(const std::string& call_id, const std::string& leaver_identity) {
  return workflow_.MaybeRotateMediaKey(call_id, leaver_identity);
}

Roe<void> CallDevice::EndCallLocal(CallSession& session, const std::optional<int64_t>& duration_ms,
                                   const LiveCallEndReason reason) {
  auto result = workflow_.EndCallLocal(session, duration_ms, reason);
  MaybeCatchUpAfterCall();
  return result;
}

Roe<void> CallDevice::LeaveCall(const std::string& call_id, const LiveCallEndReason reason) {
  auto result = workflow_.LeaveCall(call_id, reason);
  MaybeCatchUpAfterCall();
  return result;
}

void CallDevice::MaybeCatchUpAfterCall() {
  if (!delivery_.catch_up_after_call) {
    return;
  }
  auto active = reads_.ActiveLocalCall();
  if (active && *active) {
    return;
  }
  delivery_.catch_up_after_call();
}

bool CallDevice::IsAwaitingSfuRecovery() const {
  return ActivePathsView().hop_in_flight;
}

CallRecovery CallDevice::Recovery() const {
  return ActivePathsView().recovery;
}

void CallDevice::DropFollowUps() {
  // Hub teardown, before the store and delivery go: queued follow-ups (a roster fan-out) must not run.
  workflow_.DropFollowUps();
}

Roe<std::string> CallDevice::LocalIdentity() const {
  return control_.LocalAccountIdentity();
}

Roe<void> CallDevice::TopologyLeaveCall(const std::string& call_id) {
  // Topology leaves when the group media path cannot be kept (attach-wait timeout, failed migrate).
  return LeaveCall(call_id, LiveCallEndReason::MediaUnavailable);
}

Roe<void> CallDevice::TopologyFanOutToJoined(const std::string& call_id, CallControlType type,
                                             const std::string& detail_json, const std::string& display,
                                             const std::string& skip_identity) {
  return control_.FanOutToJoined(call_id, type, detail_json, display, skip_identity);
}

Roe<void> CallDevice::SendDirect(const std::string& peer_identity, CallControlType type, const std::string& detail_json,
                                 const std::string& display) {
  return control_.SendDirect(peer_identity, type, detail_json, display);
}

void CallDevice::SetLastMediaError(CallMediaError error) {
  last_media_error_ = std::move(error);
}

void CallDevice::ClearMediaActivity() {
  if (const LiveCall* shown = live_calls_.Shown()) {
    live_calls_.NoteActivity(shown->Id(), {});
  }
}

void CallDevice::TopologyNoteMediaAttempted(const std::string& call_id) {
  live_calls_.NoteMediaAttempted(call_id);
}

void CallDevice::RequestInboxSync() {
  if (delivery_.sync_inbox_from_wake) {
    delivery_.sync_inbox_from_wake(true);
  }
}

Roe<std::optional<std::string>> CallDevice::PeerIdentityForCall(const std::string& call_id) const {
  return reads_.PeerIdentityForCall(call_id);
}

Roe<std::optional<std::string>> CallDevice::MeshPeerIdForAccount(const std::string& account) const {
  return peer_accounts_.PeerIdForAccount(account);
}

Roe<std::optional<std::string>> CallDevice::RelayIdentityForMeshPeerId(const std::string& call_id,
                                                                       const std::string& peer_id) const {
  // Prefer the call's participants whose contact carries the inbound stream's PeerId.
  std::vector<std::string> participants;
  if (!call_id.empty() && !peer_id.empty()) {
    auto rows = sessions_.ListParticipants(call_id);
    if (!rows) {
      return rows.error();
    }
    for (const CallParticipant& row : *rows) {
      participants.push_back(row.identity);
    }
  }
  return peer_accounts_.AccountForPeerId(peer_id, participants);
}

bool CallDevice::OwnAccountDevice(const std::string& call_id, const std::string& peer_id) const {
  if (mesh_.local_mesh_peer_id && peer_id == mesh_.local_mesh_peer_id()) {
    return true;
  }
  if (mesh_.own_account_device && mesh_.own_account_device(peer_id)) {
    return true;
  }
  auto local = control_.LocalAccountIdentity();
  if (!local) {
    return false;
  }
  if (peer_id == *local) {
    return true;
  }
  auto mapped = RelayIdentityForMeshPeerId(call_id, peer_id);
  return mapped && mapped->has_value() && mapped->value() == *local;
}

std::optional<std::string> CallDevice::AcceptSentForCall(const std::string& call_id) const {
  return workflow_.AcceptSentForCall(call_id);
}

void CallDevice::ApplyArrival(const std::string& call_id, const std::string& identity, const std::string& peer_id) {
  auto local = control_.LocalAccountIdentity();
  if (!local) {
    return;
  }
  if (auto applied = workflow_.ApplyImplicitAccept(call_id, identity, peer_id, *local); !applied) {
    log().warning << "implicit accept failed call_id=" << pp::logging::LogId(call_id)
                  << " err=" << applied.error().message;
  }
}

void CallDevice::ApplyAcceptOnLeg(const direct_report::AcceptOnLeg& accept) {
  auto local = control_.LocalAccountIdentity();
  if (!local) {
    return;
  }
  if (auto applied =
          workflow_.ApplyAcceptOnLeg(accept.call_id, accept.identity, accept.peer_id, accept.detail_json, *local);
      !applied) {
    log().warning << "accept on the leg failed call_id=" << pp::logging::LogId(accept.call_id)
                  << " err=" << applied.error().message;
  }
}

} // namespace pp::calls
