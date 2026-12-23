#include "calls/hub/CallStack.h"
#include "calls/CallControlFamily.h"

#include "core/types/MeshConfig.h"
#include "calls/CallTypes.h"
#include "core/runtime/AppLifecycle.h"
#include "common/runtime/AppRuntime.h"
#include "common/LogText.h"
#include "live/types/MediaSessionsOwner.h"
#include "calls/hub/CallDirectPath.h"
#include "calls/types/CallLifecycleTypes.h"

#include <functional>
#include <optional>
#include <type_traits>
#include <variant>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls {

CallStack::CallStack() {
  redirectLogger("CallStack");
  publish_hook_ = executor_.AddAfterTaskHook([this]() { PublishUiState(); });
}

CallStack::~CallStack() {
  chrome_self_.Invalidate();
  Shutdown();
  // Last, on the owner: nothing queued or enqueued during Shutdown runs after this (refs held
  // elsewhere go quiet), and no hook or event is mid-flight while the members are destroyed.
  executor_.RunAndWait([this]() {
    loop_.Close();
    executor_.RemoveAfterTaskHook(publish_hook_);
  });
}

// --- hub-facing lifecycle edges: run on the calls owner, the caller waits -----------------------

void CallStack::BuildSessions(const CallStackDeps& deps) {
  executor_.RunAndWait([&]() { BuildSessionsOnOwner(deps); });
}

void CallStack::OnMeshServicesStarted() {
  executor_.RunAndWait([this]() { OnMeshServicesStartedOnOwner(); });
}

void CallStack::PrepareForMeshStop(const std::function<void()>& abort_inflight_circuit) {
  executor_.RunAndWait([&]() { PrepareForMeshStopOnOwner(abort_inflight_circuit); });
}

void CallStack::FinishMeshStop() {
  executor_.RunAndWait([this]() { FinishMeshStopOnOwner(); });
}

// --- edge adapters: other threads enqueue; Dispatch routes on the owner ------------------------------

void CallStack::OnLocalNetwork(const MobilityAttachment& attachment, const bool changed, const bool moved) {
  loop_.Enqueue(calls_event::LocalNetworkChanged{attachment, changed, moved});
}

void CallStack::OnObservedAddressChanged() {
  loop_.Enqueue(calls_event::ObservedAddressChanged{});
}

void CallStack::OnGroupMembersGone(const std::string& group_id, std::optional<std::string> identity) {
  loop_.Enqueue(calls_event::GroupMembersGone{group_id, std::move(identity)});
}

void CallStack::OnAccountDevicesRemoved(const std::string& identity) {
  loop_.Enqueue(calls_event::AccountDevicesRemoved{identity});
}

void CallStack::ReloadMobilityOverride() {
  loop_.Enqueue(calls_event::MobilityOverrideChanged{});
}

void CallStack::Dispatch(CallStackEvent& event) {
  const auto now = LivePathMobility::Clock::now();
  std::visit(
      [this, now](auto& e) {
        using E = std::decay_t<decltype(e)>;
        if constexpr (std::is_same_v<E, calls_event::LocalNetworkChanged>) {
          last_attachment_ = e.attachment;
          attachment_known_ = true;
          AfterMobilityEvent(mobility_.OnAttachment(e.attachment, e.changed, now));
          if (e.moved && call_sessions_) {
            call_device_->OnLocalNetworkMoved();
          }
        } else if constexpr (std::is_same_v<E, calls_event::ObservedAddressChanged>) {
          AfterMobilityEvent(mobility_.OnObservedAddressChanged(now));
        } else if constexpr (std::is_same_v<E, calls_event::MobilityOverrideChanged>) {
          ApplyMobilityOverrideOnOwner();
        } else if constexpr (std::is_same_v<E, calls_event::MobilityWake>) {
          mobility_wake_.Fired();
          AfterMobilityEvent(mobility_.OnWake(now));
        } else if constexpr (std::is_same_v<E, calls_event::CallControlReceived>) {
          if (!call_sessions_) {
            return;
          }
          if (auto applied = call_sessions_->ApplyInboundControl(e.message, e.sender_identity, e.relay_created_at_ms,
                                                                 e.relay_server_time_ms);
              !applied) {
            log().warning << "inbound call control failed message_id=" << e.message.id
                          << " err=" << applied.error().message;
          }
        } else if constexpr (std::is_same_v<E, calls_event::RelayChosen>) {
          if (call_sessions_) {
            call_device_->ReachSignals().AnnounceCircuitR1(e.circuit_r1);
          }
        } else if constexpr (std::is_same_v<E, calls_event::MeshPeerIdLearned>) {
          if (call_sessions_) {
            call_device_->NoteMeshPeerIdForRelay(e.account_identity, e.peer_id);
          }
        } else if constexpr (std::is_same_v<E, calls_event::GroupMembersGone>) {
          if (call_sessions_) {
            call_device_->Workflow().OnGroupMembersGone(e.group_id, e.identity);
          }
        } else if constexpr (std::is_same_v<E, calls_event::AccountDevicesRemoved>) {
          if (call_sessions_) {
            call_device_->Workflow().OnAccountDevicesRemoved(e.identity);
          }
        } else if constexpr (std::is_same_v<E, calls_event::SessionsCommand>) {
          e.run(call_sessions_.get());
        } else if constexpr (std::is_same_v<E, calls_event::ForSessions>) {
          if (call_sessions_ && e.generation == sessions_generation_) {
            call_device_->Handle(e.event);
          }
        } else if constexpr (std::is_same_v<E, calls_event::SignalingPunchRequested>) {
          if (!call_sessions_) {
            e.done(Error("Calls unavailable"));
            return;
          }
          call_device_->ReachSignals().RequestSignalingPunch(e.target_peer_id, e.my_addrs, std::move(e.done));
        } else {
          static_assert(!sizeof(E), "route every CallStackEvent");
        }
      },
      event);
}

void CallStack::ApplyMobilityOverrideOnOwner() {
  const auto pinned = ResolveMobilityOverride(network_->Config()->mobility);
  AfterMobilityEvent(mobility_.SetOverride(pinned, LivePathMobility::Clock::now()));
}

void CallStack::AfterMobilityEvent(const bool local_class_changed) {
  mobility_wake_.ArmAt(mobility_.NextWakeAt(LivePathMobility::Clock::now()));
  if (!local_class_changed || !call_sessions_) {
    return;
  }
  // Our class flipped mid-call: tell the peer (caps_update) and re-plan the live call.
  if (auto active = reads_->ActiveLocalCall(); active && active->has_value()) {
    call_device_->ReachSignals().AnnounceCapsUpdate();
    NotifyPathPolicyChangedOnOwner((*active)->call_id);
  }
}

void CallStack::NotifyPathPolicyChangedOnOwner(const std::string& call_id) {
  if (call_sessions_) {
    call_device_->OnPathPolicyChanged(call_id);
  }
}

void CallStack::SetCallInvitePolicy(const conversation::LiveInvitePolicy policy) {
  inbound_call_policy_.store(policy, std::memory_order_relaxed);
  executor_.RunAndWait([this, policy]() {
    if (call_sessions_) {
      call_sessions_->SetCallInvitePolicy(policy);
    }
  });
}

void CallStack::SetInboundCallAudience(const mesh::InboundAudience audience) {
  SetCallInvitePolicy(LiveInvitePolicyOf(audience));
}

void CallStack::SetDevFailCallRead(std::function<bool()> fail) {
  std::lock_guard lock(dev_fail_call_read_mu_);
  dev_fail_call_read_ = std::move(fail);
}

void CallStack::SetOnCallData(std::function<void(const CallDataEvent&)> callback) {
  executor_.RunAndWait([this, &callback]() {
    on_call_data_ = std::move(callback);
    if (call_device_) {
      call_device_->SetOnCallData(on_call_data_);
    }
  });
}

void CallStack::SetOnInviteBlocked(std::function<void(const BlockedCallInvite&)> callback) {
  executor_.RunAndWait([this, &callback]() {
    on_invite_blocked_ = std::move(callback);
    if (call_sessions_) {
      call_sessions_->SetOnInviteBlocked(on_invite_blocked_);
    }
  });
}

LivePathPolicy CallStack::PathPolicyFor(const std::string& call_id) const {
  // The pair's policy is the pair's: this device's class and the class of the participant the pair is with (K013).
  const std::optional<std::string> pair = call_sessions_ ? call_device_->PairParticipant(call_id) : std::nullopt;
  const LivePathPolicy policy =
      DecideCallPathPolicy(mobility_.OwnClass(), pair ? mobility_.RemoteClass(call_id, *pair) : MobilityClass::Unknown);
  const LiveCall* call = call_sessions_ ? call_device_->Live().Find(call_id) : nullptr;
  const std::optional<std::string> peer = call ? call->SolePeer() : std::nullopt;
  const LiveDirectAnswer answer = network_->MayReachDirectly(peer);
  if (answer.gated) {
    NoteDisclosureAnswer(call_id, call, peer, answer);
  }
  if (answer.allowed) {
    return policy;
  }
  // Outside the audience — or, with a narrower audience, a peer not known yet: disclosure is the risk.
  return RelayOnlyPolicy(policy);
}

void CallStack::NoteDisclosureAnswer(const std::string& call_id, const LiveCall* call,
                                     const std::optional<std::string>& peer, const LiveDirectAnswer& answer) const {
  // What the call's direct-or-relay answer was judged on, once per call and change: the key, the audience, the sets.
  std::string line = std::string("key=") + (peer ? *peer : std::string("-")) +
                     " peers=" + std::to_string(call ? call->Peers().size() : 0) +
                     " audience=" + std::to_string(answer.audience) + " contacts=" + std::to_string(answer.contacts) +
                     " friendly=" + std::to_string(answer.friendly) + " direct=" + (answer.allowed ? "1" : "0");
  {
    std::lock_guard lock(disclosure_log_mu_);
    std::string& last = disclosure_logged_[call_id];
    if (last == line) {
      return;
    }
    last = line;
    if (disclosure_logged_.size() > 64) {
      disclosure_logged_.clear(); // a few calls' worth; a forgotten call logs once more
    }
  }
  log().info << "path disclosure call_id=" << pp::logging::LogId(call_id) << " " << line;
}

void CallStack::DetachMeshMedia() {
  executor_.RunAndWait([this]() { DetachMeshMediaOnOwner(); });
}

void CallStack::RebindMeshMedia() {
  executor_.RunAndWait([this]() { RebindMeshMediaOnOwner(); });
}

void CallStack::ResetSessions() {
  executor_.RunAndWait([this]() { ResetSessionsOnOwner(); });
}

void CallStack::AbortCallMediaForShutdown() {
  executor_.RunAndWait([this]() { AbortCallMediaForShutdownOnOwner(); });
}

void CallStack::RegisterCallPeerListenMultiaddrs(const std::string& identity,
                                                 const std::vector<std::string>& multiaddrs) {
  executor_.RunAndWait([&]() { RegisterCallPeerListenMultiaddrsOnOwner(identity, multiaddrs); });
}

void CallStack::PostToSessions(std::function<void(CallSessionManager* calls)> run) {
  loop_.Enqueue(calls_event::SessionsCommand{std::move(run)});
}

void CallStack::RunOnOwner(const std::function<void(CallDevice&)>& op) {
  executor_.RunAndWait([&]() {
    if (call_device_) {
      op(*call_device_);
    }
  });
}

void CallStack::PublishUiState() {
  CallUiState state;
  if (call_sessions_) {
    // What the calls show (V037), projected from the calls this device has.
    const LiveCalls& live = call_device_->Live();
    state.phase = live.Phase();
    state.media_status = live.Status();
    state.media_take = live.Take();
    state.media_path = live.Path();
    if (const LiveCall* shown = live.Shown()) {
      state.active_call_id = shown->Id();
      state.live_since_ms = shown->MediaProgress().live_since_ms;
      state.alone_until_ms = call_device_->AloneUntilMs(shown->Id());
      state.media_activity = shown->Activity();
    }
    state.accepting_call_id = call_device_->AcceptingCallId();
    if (const LiveCall* ring = live.TheRing()) {
      state.last_ring_call_id = ring->Id();
    }
    state.last_error = call_device_->LastError();
    state.last_error_key = call_device_->LastErrorKey();
    if (const LiveCall* ended = call_device_->Live().LastEndedByPeer()) {
      state.remote_ended_call_id = ended->Id();
      state.remote_ended_declined = ended->EndReason() == LiveCallEndReason::DeclinedByPeer;
    }
    if (const LiveCall* failed = call_device_->Live().LastFailed()) {
      state.failed_call_id = failed->Id();
      state.failed_call = *failed->Failure();
    }
    state.recovery = call_device_->Recovery();
    state.last_media_error = call_device_->PeekLastMediaError();
    state.hop_health = call_device_->HopHealth();
    state.session = call_device_->SessionView();
    state.media_path_kind = call_device_->MediaPathKind();
    state.media_link = call_device_->MediaLinkCounters();
  }
  state.want_ephemeral_listen = want_ephemeral_listen_;
  state.connect_in_flight = call_sessions_ && call_device_->IsDirectConnectInFlight();
  state.sessions_identity = call_sessions_.get();
  state.available = call_sessions_ != nullptr;
  if (ui_state_tap_) {
    ui_state_tap_(state);
  }
  ui_state_.Set(std::move(state));
}

void CallStack::BindNetwork() {
  ReleaseNetwork();
  if (deps_.network) {
    own_network_ = LiveMeshNetwork::Unbound();
    network_ = deps_.network;
  } else {
    // The deprecated fields, as a binding of the stack's own (calls-through-live C4 removes them).
    own_network_ = LiveMeshNetwork::Unbound(); // the one before goes first: it holds the connectivity
    if (deps_.connectivity) {
      LiveMeshNetwork::Deps deps;
      deps.connectivity = deps_.connectivity;
      deps.media_relay = deps_.media_relay;
      deps.host = deps_.mesh;
      deps.set_on_relay_chosen = deps_.set_on_relay_chosen;
      if (!deps.set_on_relay_chosen) {
        deps.set_on_relay_chosen = LiveMeshNetwork::RelayChosenSlotOf(*deps_.connectivity);
      }
      deps.address_disclosure = deps_.address_disclosure;
      deps.mesh_config = deps_.mesh_config;
      deps.list_directory_nodes = deps_.list_directory_nodes;
      deps.list_dht_nodes = deps_.list_dht_nodes;
      deps.node_reputation = deps_.node_reputation;
      deps.effective_seeds = deps_.effective_seeds;
      deps.seed_dial_ok = deps_.seed_dial_ok;
      if (auto made = LiveMeshNetwork::Make(std::move(deps))) {
        own_network_ = std::move(*made);
      } else {
        log().error << "calls have no network: " << made.error().message;
      }
    }
    network_ = own_network_.get();
  }
  // Each comes on another thread (the mesh's lane, the app's): hop to the calls owner. They hold the loop's ref, not the
  // stack: a late one after teardown is a no-op.
  LiveNetworkUser user;
  // H011: the relay our circuit reach chose is announced to the call peer.
  user.on_relay_chosen = [loop = loop_.Share()](const std::string& relay) {
    loop.Enqueue(calls_event::RelayChosen{relay});
  };
  // H012: when Amp introducers are exhausted, exchange punch candidates over call-control.
  user.on_punch_request = [loop = loop_.Share()](const std::string& target_peer_id,
                                                 const std::vector<std::string>& my_addrs,
                                                 std::function<void(Roe<void>)> on_done) {
    loop.Enqueue(calls_event::SignalingPunchRequested{target_peer_id, my_addrs, std::move(on_done)});
  };
  user.on_network_change = [loop = loop_.Share()](const LiveNetworkChange& change) {
    loop.Enqueue(calls_event::LocalNetworkChanged{change.attachment, change.changed, change.moved});
  };
  if (auto subscribed = network_->Subscribe(std::move(user))) {
    network_user_ = *subscribed;
  } else if (deps_.network || deps_.connectivity) {
    log().error << "calls hear nothing from the network: " << subscribed.error().message;
  }
}

void CallStack::ReleaseNetwork() {
  if (network_user_) {
    network_->Unsubscribe(*std::exchange(network_user_, std::nullopt));
  }
  if (network_ != own_network_.get()) {
    network_ = own_network_.get(); // the lent one's owner closes it now
  }
}

void CallStack::DetachMeshMediaOnOwner() {
  if (call_sessions_) {
    call_device_->SetMediaRelayDeps({});
    call_device_->DetachDirectPathReach();
  }
}

void CallStack::RebindMeshMediaOnOwner() {
  BindMediaProducts();
  ApplyMobilityOverrideOnOwner();
}

void CallStack::BindMediaProducts() {
  if (!live_host_ || !call_sessions_ || !call_session_store_ || !call_media_keys_ || !call_media_engine_) {
    return;
  }
  call_device_->AttachDirectPath(DirectPathDeps());
  call_device_->SetMediaRelayDeps(network_->HopRelay(live_host_->Device()));
  // Call state ports (mesh stop cleared them): one bind point with BuildSessions.
  BindCallState();
  PublishUiState();
}

CallDirectPathDeps CallStack::DirectPathDeps() {
  CallDirectPathDeps direct;
  direct.transport = live_host_->Transport();
  direct.reach = network_->PairReach();
  direct.seed_warm = [this]() { network_->WarmSeeds(); };
  direct.seed_reserve = [this]() { network_->ReserveOnSeeds(); };
  direct.path_policy = [this](const std::string& call_id) { return PathPolicyFor(call_id); };
  if (direct.reach.diag_env) {
    // The attachment is the stack's (the mesh knows nothing of cellular); both are read on the owner.
    direct.reach.diag_env = [this, mesh_env = std::move(direct.reach.diag_env)](const std::string& peer_key) {
      LiveConnectEnv env = mesh_env(peer_key);
      env.attachment_known = attachment_known_;
      env.attachment = last_attachment_;
      return env;
    };
  }
  direct.advertised_relays = [this](const std::string& call_id) {
    for (const PeerParkedRelays& parked : peer_parked_) {
      if (parked.call_id == call_id) {
        return parked.relays;
      }
    }
    return std::vector<std::string>{};
  };
  return direct;
}

Roe<void> CallStack::InitializeStores(CallStores stores) {
  Roe<void> result;
  executor_.RunAndWait([&]() { result = InitializeStoresOnOwner(std::move(stores)); });
  return result;
}

Roe<void> CallStack::InitializeStoresOnOwner(CallStores stores) {
  if (!stores.sessions || !stores.media_keys) {
    return Error("Call stores missing");
  }
  call_session_store_ = std::move(stores.sessions);
  call_media_keys_ = std::move(stores.media_keys);
  at_rest_ = std::move(stores.at_rest);
  call_media_engine_ = std::make_unique<MediaEngine>();
  call_media_session_engine_ = std::make_unique<MediaEngineAdapter>(*call_media_engine_);
  live_host_ = std::make_unique<LiveHost>(LiveHost::Deps{call_media_session_engine_.get()});
  return {};
}

void CallStack::BuildSessionsOnOwner(const CallStackDeps& deps) {
  PP_ASSERT_ON_OWNER(kMediaSessionsOwner);
  if (call_sessions_) {
    // The manager holds every live call's state (ringing, accepting, media): rebuilding it ended
    // a call already ringing or in progress. Its ports reach the owner's current objects.
    log().info << "BuildSessions: sessions already built; kept";
    return;
  }
  deps_ = deps;
  BindNetwork();
  reads_ = std::make_unique<CallReads>(*call_session_store_, *deps_.account, *deps_.threads, deps_.conversation.get(),
                                       deps_.initiation_billing);
  {
    std::lock_guard lock(dev_fail_call_read_mu_);
    if (dev_fail_call_read_) {
      reads_->SetDevFailActiveRead(dev_fail_call_read_); // before the reads are shared with any other thread
    }
  }
  live_host_->UseDevice(deps_.live_device); // lent, or the host's own
  call_device_ = std::make_unique<CallDevice>(*deps_.threads, *deps_.transcript, *deps_.contacts, *deps_.account,
                                              *call_session_store_, *reads_, *call_media_keys_, deps_.delivery,
                                              deps_.conversation.get(), *live_host_);
  call_sessions_ = std::make_unique<CallSessionManager>(*call_device_);
  call_device_->SetInitiationBillingStore(deps_.initiation_billing);
  BindSessionOutbox();
  BindCallControlInbound();
  // No manager tracks the calls left open in the store (a previous run, or one reset since).
  call_sessions_->AbandonOrphanedCallsAfterRestart();
  call_device_->SetOnRingChangedMesh([this]() { SyncHubEphemeralListen(); });
  call_device_->SetNodePorts(MakeNodePorts());
  call_sessions_->SetCallInvitePolicy(
      inbound_call_policy_.load(std::memory_order_relaxed)); // a rebuilt session manager keeps the choice
  if (on_invite_blocked_) {
    call_sessions_->SetOnInviteBlocked(on_invite_blocked_); // and the GUI's listener
  }
  if (on_call_data_) {
    call_device_->SetOnCallData(on_call_data_); // the calls' messages, to the GUI's listener
  }
  call_device_->ReachSignals().SetMeshPorts(network_->ReachPorts());
  BindCallState();
  RebindMeshMedia();
}

void CallStack::BindSessionOutbox() {
  // The manager's events come back through the queue; one from a manager since rebuilt is dropped.
  // Copies travel into completions other owners hold (park, attach, quote): they keep the loop's
  // ref, never the stack, so a late one after teardown is a no-op.
  const uint64_t generation = ++sessions_generation_;
  OwnerOutbox<SessionEvent>::Sink sink;
  sink.emit = [loop = loop_.Share(), generation](SessionEvent event) {
    loop.Enqueue(calls_event::ForSessions{generation, std::move(event)});
  };
  sink.after = [loop = loop_.Share(), generation](std::chrono::milliseconds delay, SessionEvent event) {
    return loop.After(delay, calls_event::ForSessions{generation, std::move(event)});
  };
  sink.cancel = [loop = loop_.Share()](OwnerExecutor::TimerId id) { loop.Cancel(id); };
  call_device_->SetOutbox(OwnerOutbox<SessionEvent>(std::move(sink)));
}

void CallStack::BindCallControlInbound() {
  if (!deps_.system_controls) {
    return;
  }
  CallControlFamilyPorts inbound;
  // Receive threads hand call control to the calls owner: fire and forget with a copy — ApplyInboundControl only reads
  // the message; failures are logged there.
  inbound.receive = [loop = loop_.Share()](const ThreadMessage& message, const SystemControlContext& context) {
    loop.Enqueue(calls_event::CallControlReceived{message, context.sender_identity, context.relay_created_at_ms,
                                                  context.relay_server_time_ms});
  };
  inbound.has_active_local_call = [this]() { return HasActiveLocalCall(); };
  deps_.system_controls->Bind(MakeCallControlFamily(std::move(inbound)));
}

/** What the sessions read about this node: listen addrs, mesh PeerId, caps; and where peers' addrs go. */
CallNodePorts CallStack::MakeNodePorts() {
  CallNodePorts ports;
  ports.note_peer_device = deps_.note_peer_device;
  ports.prefetch_peer_reach = [prefetch = deps_.prefetch_peer_reachability](const std::string& identity) {
    // Warm only (async association / DHT lookup) — on the hub's thread, which owns what it reads.
    // Captures the hub's port, not this stack: a teardown may race the post.
    if (prefetch) {
      AppRuntime::PostUI([prefetch, identity]() { prefetch(identity); });
    }
  };
  ports.local_listen_multiaddrs = [this]() { return network_->LocalListenAddrs(); };
  ports.may_learn_our_address = [this](const std::string& peer) { return network_->MayReachDirectly(peer).allowed; };
  ports.knows_contact = [this](const std::string& account) { return network_->KnowsContact(account); };
  ports.local_mesh_peer_id = [this]() { return network_->LocalPeerId(); };
  ports.own_account_device = deps_.own_account_device;
  ports.on_peer_caps = [this](const std::string& call_id, const std::string& identity, const CallPeerCaps& caps) {
    if (mobility_.NoteRemote(call_id, identity, caps.mobility)) {
      NotifyPathPolicyChangedOnOwner(call_id);
    }
  };
  ports.local_peer_caps = [this]() { return LocalPeerCaps(); };
  // H013: what our CallAccept advertises and what the
  // answerer's advertised (kept for the call our reach is for: one 1:1 call reaches at a time).
  ports.parked_relays = [this]() { return network_->ParkedRelays(); };
  ports.on_peer_parked_relays = [this](const std::string& call_id, const std::vector<std::string>& relays) {
    std::erase_if(peer_parked_, [&call_id](const PeerParkedRelays& parked) { return parked.call_id == call_id; });
    if (peer_parked_.size() >= kPeerParkedCalls) {
      peer_parked_.erase(peer_parked_.begin());
    }
    peer_parked_.push_back(PeerParkedRelays{call_id, relays});
  };
  ports.register_peer_listen_multiaddrs = [this](const std::string& identity,
                                                 const std::vector<std::string>& multiaddrs) {
    RegisterCallPeerListenMultiaddrs(identity, multiaddrs);
  };
  // Park on the org's hops, so a peer reaches this device by circuit.
  ports.ensure_circuit_ready = [this]() { network_->ReserveOnSeeds(); };
  // The park completes on the mesh's thread (or at a deadline); the workflow reports it as an event.
  ports.park_circuit = [this](int timeout_ms, std::function<void(bool)> done) {
    network_->AwaitSeedParked(timeout_ms, std::move(done));
  };
  return ports;
}

/** This node's caps for invite / accept / caps update (V030, k6). */
CallPeerCaps CallStack::LocalPeerCaps() const {
  CallPeerCaps caps;
  caps.v = kCallPeerCapsVersion;
  caps.present = true;
  caps.mobility = LocalMobility();
  caps.media_relay = network_->ServesMediaRelay();
  return caps;
}

void CallStack::OnMeshServicesStartedOnOwner() {
  if (live_host_ && live_host_->StartTransport(*network_)) {
    log().info << "call-media transport=live-paths";
  }
  BindMediaProducts();
  ApplyMobilityOverrideOnOwner();
}

void CallStack::BindTestTransport(ILiveTransport* transport) {
  executor_.RunAndWait([&]() { BindTestTransportOnOwner(transport); });
}

void CallStack::BindTestTransportOnOwner(ILiveTransport* transport) {
  DetachMeshMedia();
  if (live_host_) {
    live_host_->BindTestTransport(transport);
  }
  BindMediaProducts();
}

bool CallStack::HasActiveLocalCall() {
  // Any thread (hub, receive paths, shutdown marks): the owner's snapshot, then the durable store.
  if (UiState()->want_ephemeral_listen) {
    return true;
  }
  const CallReads* reads = Reads();
  if (!reads) {
    return false;
  }
  auto active = reads->ActiveLocalCall();
  return active && active->has_value();
}

bool CallStack::WantEphemeralListen() const {
  if (executor_.IsCurrent()) {
    return want_ephemeral_listen_;
  }
  return UiState()->want_ephemeral_listen;
}

void CallStack::PrepareForMeshStopOnOwner(const std::function<void()>& abort_inflight_circuit) {
  PP_ASSERT_ON_OWNER(kMediaSessionsOwner);
  DetachMeshMedia();
  // The 1:1 path lets go of its streams between two circuit aborts, then the transport stops.
  if (abort_inflight_circuit) {
    abort_inflight_circuit();
  }
  if (call_sessions_) {
    call_device_->PrepareDirectPathForStop();
  }
  if (abort_inflight_circuit) {
    abort_inflight_circuit();
  }
  if (live_host_) {
    live_host_->StopTransport();
  }
}

void CallStack::FinishMeshStopOnOwner() {
  if (call_sessions_) {
    call_device_->DropDirectPath(); // before its transport goes
  }
  if (live_host_) {
    live_host_->ReleaseTransport();
  }
}

void CallStack::AbortCallMediaForShutdownOnOwner() {
  // Unblock Connect workers stuck in circuit RequestBridge (~8–10s) BEFORE waiting/joining.
  network_->AbortCircuitRequests();
  // Group SFU: close media_relay before LeaveCall joins capture (BlockingWrite hang on quit).
  network_->DetachRelayClient();
  // Tell the peer the call ended (fire-and-forget relay Critical send) so they StopMedia /
  // leave Connecting instead of sitting on a half-open stream after we detach.
  if (call_sessions_) {
    if (auto active = reads_->ActiveLocalCall(); active && active->has_value()) {
      log().info << "AbortCallMediaForShutdown LeaveCall call_id=" << pp::logging::LogId((*active)->call_id);
      (void)call_sessions_->LeaveCall((*active)->call_id, LiveCallEndReason::Shutdown);
    }
  }
  if (call_sessions_) {
    call_device_->PrepareDirectPathForStop();
  }
  if (live_host_) {
    live_host_->DetachTransport();
  }
}

bool CallStack::IsConnectWorkerInflight() const {
  return UiState()->connect_in_flight;
}

void CallStack::RegisterCallPeerListenMultiaddrsOnOwner(const std::string& identity,
                                                        const std::vector<std::string>& multiaddrs) {
  if (identity.rfind("account:", 0) != 0) {
    network_->RegisterPeerListen(identity, multiaddrs);
    return;
  }
  // An account's addresses name its device: account → PeerId, learned on the mesh's thread, noted on the calls owner.
  network_->RegisterPeerListen(identity, multiaddrs, [loop = loop_.Share(), identity](const std::string& peer_id) {
    loop.Enqueue(calls_event::MeshPeerIdLearned{identity, peer_id});
  });
}

CallSessionManager* CallStack::Calls() {
  return call_sessions_.get();
}

CallDevice* CallStack::Device() {
  return call_device_.get();
}

void CallStack::BindCallState() {
  PP_ASSERT_ON_OWNER(kMediaSessionsOwner);
  if (!call_sessions_) {
    return;
  }
  call_state_binds_.fetch_add(1, std::memory_order_relaxed);
  call_device_->SetOnCallStateChanged([this]() { OnCallStateChangedOnOwner(); });
  OnCallStateChangedOnOwner();
}

void CallStack::SetOnChromeRefresh(std::function<void()> fn) {
  executor_.RunAndWait([this, &fn]() { on_chrome_refresh_ = std::move(fn); });
}

void CallStack::OnCallStateChangedOnOwner() {
  const bool want = call_sessions_ && call_device_->Live().Phase() != CallPhase::Idle;
  // A call keeps the app working in the background (its signaling goes on).
  AppLifecycle::SetLiveSessionOn(want);
  if (want != want_ephemeral_listen_) {
    want_ephemeral_listen_ = want;
    log().info << "WantEphemeralListen=" << (want ? 1 : 0)
               << " phase=" << CallPhaseName(call_sessions_ ? call_device_->Live().Phase() : CallPhase::Idle);
    SyncHubEphemeralListen();
  }
  // GUI boundary: the chrome refresh runs on UI.
  if (!on_chrome_refresh_) {
    return;
  }
  AppRuntime::PostUI(chrome_self_.Bind([refresh = on_chrome_refresh_]() { refresh(); }));
}

void CallStack::SyncHubEphemeralListen() {
  if (!deps_.sync_mobile_ephemeral_listen) {
    return;
  }
  // The hub reads WantEphemeralListen from the snapshot: publish before it looks.
  if (executor_.IsCurrent()) {
    PublishUiState();
  }
  if (AppRuntime::CurrentlyOnUI()) {
    deps_.sync_mobile_ephemeral_listen();
    return;
  }
  // Owner / receive threads: the hub's mobile listen sync runs on UI.
  AppRuntime::PostUI([sync = deps_.sync_mobile_ephemeral_listen]() { sync(); });
}

void CallStack::DropDevice() {
  call_device_.reset();
  if (live_host_) {
    live_host_->ReleaseDevice(); // a lent one as new for the next one (its seat, doorway and relay were ours)
  }
}

void CallStack::ResetSessionsOnOwner() {
  PP_ASSERT_ON_OWNER(kMediaSessionsOwner);
  if (deps_.system_controls) {
    deps_.system_controls->Unbind("call");
  }
  call_sessions_.reset();
  DropDevice();
  reads_.reset();
  if (network_ != own_network_.get()) {
    ReleaseNetwork(); // the lent binding's owner closes it after this
  }
  ++sessions_generation_;      // its events still queued go nowhere
  chrome_self_.Invalidate();   // refreshes queued for the dropped sessions (a later bind posts fresh ones)
  OnCallStateChangedOnOwner(); // nothing is shown any more
  PublishUiState();
}

void CallStack::Shutdown() {
  executor_.RunAndWait([this]() {
    if (call_sessions_) {
      call_device_->DropFollowUps();
      call_device_->SetOnCallStateChanged({});
    }
    chrome_self_.Invalidate(); // no chrome refresh after shutdown
  });
  // LeaveCall / DeclineInvite workers must finish while sessions_ / seat still live. From the
  // caller, not the owner: the drain pumps UI and the owners.
  if (!AppRuntime::DrainWorkersThenUI(std::chrono::milliseconds(2000))) {
    log().warning << "CallStack::Shutdown: DrainWorkersThenUI budget exceeded";
  }
  executor_.RunAndWait([this]() { ReleaseOnOwner(); });
}

void CallStack::ReleaseOnOwner() {
  PP_ASSERT_ON_OWNER(kMediaSessionsOwner);
  mobility_wake_.Disarm();
  DetachMeshMedia();
  // Capture / receive threads call into the bridge (send callback): stop them before it goes.
  if (call_media_engine_ && (call_media_engine_->IsActive() || call_media_engine_->IsPacketMode())) {
    call_media_engine_->Stop();
  }
  if (call_sessions_) {
    call_device_->DropDirectPath(); // before its transport goes
  }
  if (live_host_) {
    live_host_->ReleaseTransport();
    live_host_->BindTestTransport(nullptr);
  }
  call_sessions_.reset();
  DropDevice();
  reads_.reset();
  ReleaseNetwork();
  own_network_->Close();
  live_host_.reset(); // it borrows the engine's port: before it
  call_media_session_engine_.reset();
  call_media_engine_.reset();
  at_rest_.clear();
  call_media_keys_.reset();
  call_session_store_.reset();
  PublishUiState();
}

} // namespace pp::calls
