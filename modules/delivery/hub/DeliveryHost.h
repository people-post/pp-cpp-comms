#pragma once

#include "delivery/ControlLane.h"
#include "delivery/DeliveryOutbox.h"
#include "delivery/RecipientRelays.h"
#include "delivery/RelayGrantCoordinator.h"
#include "delivery/RelayInboxCoordinator.h"
#include "delivery/ControlSend.h"
#include "delivery/types/IRelayGrantStore.h"
#include "delivery/RelayClients.h"
#include "delivery/RelaySendCoordinator.h"
#include "common/Error.h"
#include "common/Module.h"
#include "common/WorkerPool.h"
#include "delivery/types/IDirectMessageClient.h"
#include "delivery/types/MessageRecordTypes.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {

class E2ePublicSessionKeys;

/**
 * Delivery's runtime for the records the products send and receive, on the records plane below them (its second cut out
 * of messaging's MeshDeliveryOrchestrator): the outbox every envelope leaves by (DeliveryOutbox: Amp or the relay, the
 * retries), the control lane (identified system messages: call signaling, the account's notices to its other devices),
 * this account's relay grants and a recipient's relays from its kept card (RecipientRelays), and our relay inboxes
 * (RelayInboxCoordinator): their polls, the preferred relay's health and what it says of our registration, clearing
 * what they still hold.
 *
 * What is not delivery's reaches it through Ports its owner sets (the orchestrator, which owns one and delegates to
 * it): the mesh's direct-chat transport and the card exchange over it, where a contact added by QR is written, what a
 * poll's batch and a send's outcome do to the transcript (the receive pipeline, the rows' marks), and which threads'
 * sends are paused. Who gets a grant (contacts, group members) is the owner's too: it sets it on RelayGrants().
 *
 * Threads: sends and the control lane from any thread (they run on the workers); the relays are set on the owner's
 * thread (the hub's); the polls run on the background worker, their batches are taken on the critical worker and
 * their acks on the normal one. The hooks are read under locks, from any thread.
 */
class DeliveryHost : public Module {
public:
  /** The preferred relay's last HTTP poll outcome, for the ambient status chrome. */
  enum class RelayPollState {
    Unknown = 0,
    Ok = 1,
    Failed = 2,
  };

  /** Our relays' clients, as the owner's relay set gives them. */
  struct Relays {
    /** The preferred relay's: clearing the inbox. */
    std::shared_ptr<IRelayClient> preferred;
    /** Where the outbox sends: by the recipient's relay list (RelaySendCoordinator); null: `preferred`. */
    IRelayClient* sender = nullptr;
    /** Our inboxes, preferred first (polled). */
    std::vector<RelayInbox> inboxes;
  };

  /** What the owner answers for it. Set once (SetPorts), before anything is sent or polled; one not set: nothing. */
  struct Ports {
    /** The mesh's direct-chat transport while it is attached (null: none — the relay only). Any thread. */
    std::function<IDirectMessageClient*()> direct_chat;
    /**
     * Asks a device of `account_id` for its newest card (the card exchange over the mesh, RecipientRelays::DeviceAsk).
     * Not set: no device is asked (the directories are).
     */
    RecipientRelays::DeviceAsk ask_card;
    /** Where a recipient with no kept card is written (a contact added by QR: its locator's relay). */
    std::function<std::vector<std::string>(const std::string& account_id)> starting_relays;
    /** A poll's batch from one of our relays, taken in for `account_id` (the receive pipeline); the critical worker. */
    std::function<void(const RelayInboxCoordinator::Batch& batch, const std::string& account_id)> take;
    /** How a send (or its retry) ended, on the worker that finished it: its row is marked before the UI hears of it. */
    std::function<void(const DeliveryOutcome& outcome)> sent;
    /** A thread whose sends are paused (its E2E session compromised): its retries are dropped. Any thread. */
    std::function<bool(const std::string& thread_id)> thread_paused;
  };

  /**
   * `identity` signs and names us; `own_cards` our card and whether this device still speaks for the account;
   * `account_keys` the peers' kept cards; `session_keys` the pairs' e2e_public sessions the control lane seals in.
   * `relay`: the preferred relay's message client until SetRelays gives the set.
   */
  DeliveryHost(IdentityStore& identity, OwnCards& own_cards, AccountKeyResolver& account_keys,
               E2ePublicSessionKeys& session_keys, std::shared_ptr<IRelayClient> relay);

  void SetPorts(Ports ports);

  // --- Our relays and their inboxes ----------------------------------------------------
  /** The relays' clients changed (the owner's thread): the outbox's sender, the preferred relay, the inboxes polled. */
  void SetRelays(Relays relays);
  /** The profile's folder: the inboxes' cursors live there. */
  void SetProfileDataDir(std::string profile_data_dir);
  /** The preferred relay's message client (replaced by SetRelays). Any thread. */
  std::shared_ptr<IRelayClient> PreferredRelay() const;
  /**
   * A sync: what the outbox holds is sent again (the relay is likely reachable), then our relay inboxes are polled
   * (RelayInboxCoordinator): the preferred one at every sync, the others at every fourth; `force` (a push, a wake)
   * polls every one.
   */
  void SyncInbox(bool force);
  /**
   * Holds every inbox poll (none goes until released): mail waits on the relays. The app lab's probe uses it to keep
   * messages on a relay while it replays requests; nothing in the app holds. Any thread.
   */
  void HoldInboxSync(bool held) { inbox_sync_held_.store(held, std::memory_order_release); }
  /** Whether another relay of ours may be polled now (we are registered there); none: always. Any thread. */
  void SetInboxReady(std::function<bool(const std::string& origin)> ready);
  /**
   * The registration we hold at an inbox's relay now (RelayInboxCoordinator::Ports::mailbox: a cursor counts in that
   * mailbox); none, or empty: unknown. Any thread.
   */
  void SetInboxMailbox(std::function<std::string(const std::string& origin, bool preferred)> mailbox);
  /** Each poll of an inbox of ours (`ok`: it answered), on the poll lane (My relays' reachability). */
  void SetOnInboxPolled(std::function<void(const std::string& origin, bool ok)> polled);
  /** Me recovery: delete undelivered relay rows older than `older_than_days` (does not clear local chat). */
  Roe<RelayDeleteResult> ClearUndeliveredOlderThan(int older_than_days);

  // --- The preferred relay's health (its polls) ----------------------------------------
  RelayPollState RelayPoll() const { return static_cast<RelayPollState>(relay_poll_.load(std::memory_order_relaxed)); }
  /**
   * Forget the last poll result (back to Unknown) WITHOUT firing the callback: the owner just reset its own copy,
   * and the next result, Ok included, must count as a change or the owner never hears it.
   */
  void ResetRelayPoll() { relay_poll_.store(static_cast<int>(RelayPollState::Unknown), std::memory_order_relaxed); }
  /**
   * The relay health changed (Unknown/Ok/Failed): fired only on a change, on the poll worker thread, so keep the
   * callback short and thread-safe. Set before messaging runs; pass nullptr to clear (any thread).
   */
  void SetOnRelayPollChanged(std::function<void(RelayPollState)> callback);
  /**
   * Our preferred relay answered a poll `not_registered` (IsRelayUserNotRegistered), after the health is marked
   * Failed: called on the poll worker on every such poll (each ~2 s in the foreground), so keep it short and
   * thread-safe. Set before messaging runs; pass nullptr to clear (any thread).
   */
  void SetOnRelayNotRegistered(std::function<void()> callback);

  // --- The outbox ----------------------------------------------------------------------------
  /** Amp-or-relay sends and their retries; outcomes come back to Ports::sent on a worker. */
  DeliveryOutbox& Outbox() { return outbox_; }
  const DeliveryOutbox& Outbox() const { return outbox_; }
  /** What the outbox holds is sent again (DeliveryOutbox::Retry). */
  void RetryFailedOutbound();

  // --- The control lane ----------------------------------------------------------------------
  /**
   * The lane itself, for what a device the account's newest list leaves out still sends (the card, copy and device-list
   * asks): everything that speaks for the account goes through SendControl.
   */
  ControlLane& Lane() { return control_lane_; }
  /**
   * Send `control` (an identified system message) to `peer_identity` on the control lane (kRelayRouteControl): a copy
   * per device on the peer's card, each E2E under that device pair's e2e_public session (the account copy for a peer
   * with no card), not sequenced, never stored. Queued on the critical lane — the relay first (retried while fresh),
   * else Amp. Our card rides it when the peer may not hold it; `with_card` when the caller knows it may hold none of
   * ours (ControlLane::Send). Refused on a device the account's newest list leaves out. `on_handed` (optional): told
   * when the queued record ends (LaneHanded).
   */
  Roe<void> SendControl(const std::string& peer_identity, const ThreadMessage& control, bool urgent = false,
                        bool with_card = false, LaneHanded on_handed = {});
  /** Each of `sends` on the control lane, sealed per pair and in parallel off this thread (ControlLane::SendToMany). */
  void SendControlToMany(std::vector<ControlSend> sends, ControlSendsDone done = {},
                         WorkerLane lane = WorkerLane::Critical);
  /**
   * A control notice to our own account's other devices (one record to our own mailbox, sealed to the account KEM):
   * applied there by its family (a call taken here). Nothing when our card lists only us (then `on_handed` is told
   * true at once: there is no one to hand it to). `fact`: a Fact of ours (SiblingNotice::Fact), not signaling.
   */
  Roe<void> NotifyOwnDevices(const ThreadMessage& control, LaneHanded on_handed = {}, bool fact = false);

  // --- Relay grants and recipients' relays ------------------------------------------------
  /** This account's relay grants: issued to who we accept, held from who accepted us. */
  RelayGrantCoordinator& RelayGrants() { return relay_grants_; }
  /** Where the relay grants are kept (the profile's store); none: none are issued or attached. */
  void SetRelayGrantStore(IRelayGrantStore* store);
  /**
   * The participants of a live session (a call) we answered or are in get our relay grant, off the caller's thread.
   */
  void GrantSessionPeers(std::vector<std::string> accounts);
  /** A grant from `grantor` was kept: what its stranger quota held back is sent at once (the outbox). Any thread. */
  void OnGrantReceived(const std::string& grantor);
  /** A recipient's relays from its kept card, and its newest card fetched when they are stale. */
  RecipientRelays& Recipients() { return recipient_relays_; }
  /** Whose directories a stale recipient's card is asked of: our relays, then our other directories. */
  void SetCardDirectories(std::vector<std::string> origins) { recipient_relays_.SetDirectories(std::move(origins)); }
  /** A recipient's relays for the sender, from the cards kept here (valid while this lives). */
  RelayRoutes RecipientRelayRoutes() { return recipient_relays_.Routes(); }
  /** The relay recipient for `account_id`: the Account ID itself (its inbox); none for another kind of id. */
  static std::optional<std::string> RelayRecipientFor(const std::string& account_id);

private:
  /** Ports::direct_chat (null when not set). */
  IDirectMessageClient* DirectChat() const;
  RelayInboxCoordinator::Ports InboxPorts();
  bool InboxReady(const std::string& origin) const;
  std::string InboxMailbox(const std::string& origin, bool preferred) const;
  void StoreRelayPoll(RelayPollState state);

  IdentityStore& identity_;
  OwnCards& own_cards_;
  Ports ports_;
  /** Where the inboxes keep their cursors (SetProfileDataDir); the owner's thread. */
  std::string profile_data_dir_;
  /** The preferred relay's, replaced by SetRelays: read it with PreferredRelay (any thread). */
  mutable std::mutex relay_mu_;
  std::shared_ptr<IRelayClient> relay_;
  /** Amp-or-relay sends and their retries; outcomes come back to Ports::sent on a worker. */
  DeliveryOutbox outbox_;
  /** Identified system messages to a peer (call signaling): E2E, unsequenced, never stored. */
  ControlLane control_lane_;
  /** Relay grants issued and held; after the control lane, which carries them. */
  RelayGrantCoordinator relay_grants_;
  /** A recipient's relays from its kept card, and its newest card fetched when they are stale. */
  RecipientRelays recipient_relays_;
  std::atomic<bool> inbox_sync_held_{false};
  /** 0 = Unknown, 1 = Ok, 2 = Failed — see RelayPollState. */
  std::atomic<int> relay_poll_{0};
  std::mutex relay_poll_cb_mu_;
  std::function<void(RelayPollState)> on_relay_poll_changed_;
  std::function<void()> on_relay_not_registered_; // under relay_poll_cb_mu_
  std::mutex inbox_polled_mu_;
  std::function<void(const std::string&, bool)> on_inbox_polled_;
  mutable std::mutex inbox_ready_mu_;
  std::function<bool(const std::string&)> inbox_ready_;
  std::function<std::string(const std::string&, bool)> inbox_mailbox_; // guarded by inbox_ready_mu_
  /** Our relay inboxes, polled (last: its posted polls capture this, and it reads the members above). */
  RelayInboxCoordinator inboxes_;
};

} // namespace pp::delivery
