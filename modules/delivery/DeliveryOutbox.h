#pragma once

#include "core/runtime/BackgroundActivity.h"
#include "delivery/RelayClients.h"
#include "common/Lifetime.h"
#include "common/Module.h"
#include "delivery/types/IDirectMessageClient.h"
#include "delivery/types/RelayEnvelope.h"
#include "delivery/types/MessageRecordTypes.h"
#include "delivery/DeliveryNotice.h"

#include <cstdint>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {

class IRelayClient;

/** One envelope to get to a peer. */
struct DeliveryRequest {
  RelayEnvelope envelope;
  /** The transcript row it carries; empty for the control lane (nothing to mark). */
  std::string thread_id;
  std::string message_id;
  /** Amp dial key of the peer (its account); empty: relay only. */
  std::string amp_peer_key;
  /** The peer's Account ID when the relay may carry it (its inbox); none: Amp only. */
  std::optional<std::string> relay_recipient;
  /**
   * The account to dial over Amp when the relay says it does not know the recipient (`recipient_not_registered`: a
   * peer reachable without our relay); empty: none. A record the relay should carry to every device names it here,
   * not in `amp_peer_key`; it goes to the devices it has copies for.
   */
  std::string amp_fallback_key;
  /** Time-critical signaling (a call's): the critical worker lane, and the relay first when it may carry it. */
  bool critical_lane = false;
  /**
   * A control-lane record: how long after its signed time it is still worth sending (its kind's lifetime,
   * RetryWindowMsOf); 0: kControlRetryWindowMs.
   */
  int64_t control_window_ms = 0;
  /** One member's copy of a group message (their account): its outcome is that member's, not the row's. */
  std::string group_member;
  /**
   * One of a message's several records (a device's copy over its link, the relay record for the rest):
   * the row is delivered once any is, and failed only while none is. Names the device, or "relay".
   */
  std::string copy_device;
  /**
   * One attempt: what fails is not queued here, and its sender decides whether it goes again. It keeps no place in its
   * chat's order: it waits for no earlier message, and no later one waits for it. It always ends with an outcome, a
   * failed one when it was called off (Cancel), which for any other request is no outcome.
   */
  bool once = false;
};

/** How a request (or its retry) ended. Reported on a worker thread, in send order per request. */
struct DeliveryOutcome {
  std::string thread_id;
  std::string message_id;
  bool ok = false;
  MessageTransport transport = MessageTransport::Relay;
  SendFailure failure = SendFailure::NoAddress;
  std::string detail;
  /** As the request's. */
  std::string group_member;
  std::string copy_device;
  bool once = false;
  /** The relay recipient (an Account ID) the outcome is for; empty when the relay was not tried. */
  std::string relay_recipient;
  /** `failure` PaymentRequired: the recipient's initiation floor the relay named (pp_credit minor units). */
  int64_t initiation_floor = 0;
  /**
   * A failure after which the outbox tries again (queued for a retry, or a control-lane retry scheduled): not the
   * request's end, so its row stays queued. False on every outcome that ends the request.
   */
  bool retrying = false;
  /**
   * As this request ended, another of the same message was on its way still, or had delivered it with the outcome not
   * told to its end: the row is that one's to mark. A failure then does not fail the message.
   */
  bool others_decide = false;
  /** The relay refused these bytes for good (RelayRefusedForGood): the same send would be refused at any time. */
  bool refused = false;
  /** The relay refused it for its stranger quota (the recipient has not added us): the chat is held. */
  bool stranger_quota = false;
  /**
   * No relay knows the recipient, and these of its devices the record had a copy for were reached over no link either.
   * With `ok`: another device was.
   */
  std::vector<std::string> unreached_devices;
};

/**
 * Gets envelopes to peers: Amp first when the peer is reachable that way (DirectSendTriesAmpFirst:
 * the critical lane prefers the relay, and also sends over a live link at once — ControlAlsoGoesDirect),
 * else — or after a direct failure — the relay, to the peer's Account ID. A failed relay send is
 * queued and retried when the inbox syncs (OutboxRetryAgain; one refused for the recipient's stranger quota
 * not before its backoff, StrangerQuotaRetryAfter), except on the control lane: signaling is live, so it is
 * sent again on a short backoff while it is fresh (ControlRetryAfter). Sends run on the worker pool, never
 * on the caller's thread.
 *
 * A message whose recipient no https relay knows ends with the recipient's node relays' answer, when it left a copy with
 * them: delivered when one took it (pp-specs contracts/relay/CARD_ENTRIES.md § delivery), else as with no node relay,
 * over links (EndUnknownRecipient). So does one whose https relays failed themselves (RelayFailedItself), or that has
 * none to go to (NoRelayToAsk), but for what follows: delivered when a node relay took it, and its chat goes on, while
 * the tries it has left at relays that failed go on quietly (Quiet); else queued as with no node relay. The control
 * lane waits for no such answer: its records have no row, and nothing reads how they end.
 *
 * Thread-safe. The outcome handler runs on a worker: the owner updates its rows there, before it
 * tells the UI, so a retract or cancel cannot race the mark.
 */
class DeliveryOutbox : public Module {
public:
  /** `direct_chat`: the attached direct-chat transport now (null: none — relay only). */
  explicit DeliveryOutbox(std::function<std::shared_ptr<IDirectMessageClient>()> direct_chat);
  /**
   * Cancels the control lane's pending retries and waits out what runs bound to the outbox. Nothing else reaches it
   * once it is gone, for two reasons:
   * - a worker step is the runtime's to drop: the owner frees the outbox only after the teardown quiesce
   *   (AppRuntime::QuiesceForTeardown);
   * - an answer of a link or a node relay is not the runtime's (the transport may outlive the outbox): what it runs
   *   here, and the worker step it posts, are bound to the outbox as the send is made (StepOnAnswer, SendPair).
   * What is bound never waits for the thread that frees the outbox and takes no lock that thread holds then, so the
   * wait ends with the step under way (at the longest, a relay send). A send whose answer is still to come ends with no
   * outcome: who reads the outcomes goes with the outbox.
   */
  ~DeliveryOutbox();

  /** Any thread: the sends on workers read it (the relay set's sender, stable once given). */
  void SetRelayClient(IRelayClient* relay) { relay_.store(relay, std::memory_order_release); }
  void SetOnOutcome(std::function<void(const DeliveryOutcome&)> handler) { on_outcome_ = std::move(handler); }
  /** A thread whose sends are paused (e.g. its E2E session is compromised): its retries are dropped. */
  void SetThreadPaused(std::function<bool(const std::string& thread_id)> paused) { paused_ = std::move(paused); }

  void Send(DeliveryRequest request);
  /**
   * Send what is queued again (when the inbox is synced: the relay is likely reachable) — only `only_thread`'s when
   * named. In the order the messages were first sent, one after another per 1:1 chat (or group member): an item not
   * due, or failing and queued again, holds back the later ones of its chat (they arrive in the order sent).
   * A record of one copy goes over a link to whom it is for first; one of several copies goes by the relay. The quiet
   * tries (Quiet) go beside them, when no thread is named.
   */
  void Retry(const std::string& only_thread = {});
  /**
   * `recipient`'s grant to us just arrived: what its stranger quota held back is due now (a contact's send) — the
   * control-lane retries first, in the order they were refused (a call invite before its later `call_ended`), then
   * the queue is sent again. Blocking (relay sends), so off the UI thread.
   */
  void ReleaseHeldFor(const std::string& recipient);
  /**
   * Drop a message's queued sends and its control-lane retries. A transcript row's requests sent until now start no
   * new attempt either (a first send on its way, an item a Retry holds): one that fails is not queued again, and
   * nothing more is reported for it. Only the attempt already handed to a transport can still go out. A later Send of
   * the same id is a new request and goes as usual.
   */
  void Cancel(const std::string& message_id);
  /** Drop a thread's queued sends (synchronously: before its next send). */
  void PurgeThread(const std::string& thread_id);
  /**
   * When the send of transcript row `message_id` that is still under way started: from its first request's Send
   * until its last request ends (delivered, failed and not queued again, dropped, cancelled), counting each of a
   * group's members and each copy. None when nothing of it is in flight or queued. In memory only (none after a
   * restart); the control lane is not tracked. It changes nothing that is reported or retried. Any thread. On the
   * monotonic clock (util::MonotonicNowMs): never compared with a message's stored time.
   */
  std::optional<int64_t> SendStartedMs(const std::string& message_id) const;
  /** How long a direct (Amp) send may go unanswered before it counts as a retryable failure (tests: shorter). */
  void SetDirectSendTimeoutForTest(const std::chrono::milliseconds timeout) { direct_send_timeout_ = timeout; }
  /**
   * How long a message no https relay took waits for the recipient's node relays' answer: room for one relay's identity
   * check and its answer, each at its own deadline (AmpRelayTransport), and a little more. A relay that takes it later
   * than that, asked after others that did not answer, leaves the message failed or queued; sent again, it goes to that
   * relay first (RelayHealth).
   */
  static constexpr std::chrono::milliseconds kNodeRelayAnswerWait{20000};
  void SetNodeRelayAnswerWaitForTest(const std::chrono::milliseconds wait) { node_relay_answer_wait_ = wait; }
  /**
   * How long after a node relay took a message its quiet tries (Quiet) go on. All they still bring is the copy with the
   * wake. An hour, a judgement: long enough for a relay that restarts or a network that comes back; after it the
   * recipient has most likely had the message, and a wake for it is only noise.
   */
  static constexpr std::chrono::milliseconds kQuietTriesWindow{60 * 60 * 1000};
  void SetQuietTriesWindowForTest(const std::chrono::milliseconds window) { quiet_tries_window_ = window; }
  /** How many messages are remembered as cancelled (tests: the record stays bounded). */
  size_t CancelledCountForTest() const {
    std::lock_guard lock(mutex_);
    return cancelled_.size();
  }

private:
  struct Pending {
    RelayEnvelope envelope;
    std::string message_id;
    std::string thread_id;
    int attempt_count = 0;
    /** The request's Amp dial key (empty: the envelope's recipient), its fallback key and group member. */
    std::string amp_peer_key;
    std::string amp_fallback_key;
    std::string group_member;
    std::string copy_device;
    /** The relay inbox it goes to (the request's relay_recipient). */
    std::string relay_recipient;
    /** Not tried again before this (util::MonotonicNowMs): a send refused for the recipient's stranger quota waits it out. */
    int64_t not_before_ms = 0;
    /** Its request's (BeginActive): a Cancel after the Send stops it. */
    uint64_t serial = 0;
    /** Why its last attempt failed: what is reported if it is dropped without another try (a paused thread). */
    Error last_failure;
    /** A control-lane record's: as DeliveryRequest::control_window_ms. */
    int64_t control_window_ms = 0;
  };

  /**
   * A message a node relay took while the https relays failed themselves: what is left of its tries, for the copy with
   * the wake that only they serve. Its request has ended, delivered, and nothing of this is told, however it ends. It
   * goes with the recipient's grant or not at all, so it takes nothing of what the recipient allows a stranger, and no
   * answer but the relays' failure brings another try (QuietTryAgain). It holds nothing up, a cancel drops it, and it
   * ends with kQuietTriesWindow. In memory only: none after a restart.
   */
  struct Quiet {
    RelayEnvelope envelope;
    std::string thread_id;
    std::string message_id;
    /** Its request's, which no other has. */
    uint64_t serial = 0;
    int attempt_count = 0;
    /** When the node relay took it (util::NowUnixMs: a device's sleep counts, which the monotonic clock may leave out). */
    int64_t taken_ms = 0;
  };

  /** A control-lane retry waiting on its timer: the item it sends (taken by the timer, or by ReleaseHeldFor). */
  struct ControlRetry {
    uint64_t timer_id = 0;
    std::string message_id;
    Pending item;
    /** Refused for the recipient's stranger quota: its grant arriving sends it at once. */
    bool quota_held = false;
  };

  /** An outcome after which the request goes on (failed, queued for a retry). */
  void Report(DeliveryOutcome outcome);
  /** A request's last outcome: it leaves `active_` first, then is reported as Report does. */
  void Finish(DeliveryOutcome outcome);
  /** A request starts (Send): its serial. The control lane (no thread) is not tracked. */
  uint64_t BeginActive(const std::string& thread_id, const std::string& message_id, bool unordered = false);
  /** A 1:1 message of `thread_id` sent earlier than `message_id` is still on its way or queued. Holds `mutex_`. */
  bool WaitsBehindEarlierLocked(const std::string& thread_id, const std::string& message_id) const;
  /**
   * The 1:1 chats with a message on its way that is not among `queued`, and the first such one's serial: a retry leaves
   * the later ones be (its end sends them, Finish). Not a group's: a member's messages are first sent without waiting
   * for each other (BeginActive, `unordered`), and the member takes them in whatever order they come. Holds `mutex_`.
   */
  std::unordered_map<std::string, uint64_t> UnderWayLocked(const std::vector<Pending>& queued) const;
  /** The lane an item keeps its order in: its 1:1 chat, or its group member in a group. */
  static std::string OrderLane(const Pending& item);
  /** What one Retry sends again, one item after another; no other batch runs its lanes meanwhile. */
  struct RetryBatch {
    std::vector<std::string> lanes;
    std::vector<Pending> pending;
    /** Queued again when it ends: failed and to be tried later, or untried behind one that was. */
    std::vector<Pending> still_pending;
    /** A lane whose item failed and is tried again later, and that message: its later items wait, untried, behind it. */
    std::unordered_map<std::string, std::string> blocked;
  };
  void RunBatch(RetryBatch run);
  /** `lane` out of `batch`, with its items from `from` on, as a batch of its own: what waits for one of its sends. */
  static RetryBatch TakeLane(RetryBatch& batch, size_t from, const std::string& lane);
  /** A retry batch ended: its lanes free, what it queued again back in the queue, waiting followers sent. */
  void EndBatch(const std::vector<std::string>& lanes, std::vector<Pending> still_pending);
  /** One request of `message_id` ended (with its last, the record of a cancel). Holds `mutex_`. */
  void EndActiveLocked(const std::string& message_id);
  /** A transcript row's request cancelled after it was sent (Cancel). Holds `mutex_`. */
  bool CancelledLocked(const std::string& thread_id, const std::string& message_id, uint64_t serial) const;
  /** Before an attempt: true (and the request ended, nothing reported) when it was cancelled. */
  bool EndIfCancelled(const std::string& thread_id, const std::string& message_id, uint64_t serial);
  /** So for a first send; `unended` names its request (UnendedOf). One for a single attempt is told of it. */
  bool EndIfCancelled(const DeliveryOutcome& unended, uint64_t serial);
  /**
   * `thread_id`'s 1:1 messages that wait, untried, behind an earlier one, and nothing of the chat still on its way
   * outside the queue (whose end wakes them, Finish): they may go now. Holds `mutex_`.
   */
  bool FollowersFreeLocked(const std::string& thread_id) const;
  /** A request of `thread_id` ended without an outcome (cancelled): its waiting followers go now (FollowersFreeLocked). */
  void WakeFollowers(const std::vector<std::string>& thread_ids);
  /** Queued for a retry; false (and the request ended, nothing reported) when it was cancelled. */
  bool Enqueue(Pending pending);
  bool EnqueueLocked(Pending pending);
  /** The outcome of a failed relay send to `recipient`: its notice, and the floor a `payment_required` named. */
  static DeliveryOutcome RelayFailureOutcome(DeliveryOutcome outcome, const std::string& recipient,
                                             const Error& failure);
  /** A queued item dropped without another try (its thread paused): its last failure, final. */
  static DeliveryOutcome DroppedOutcome(const Pending& item);
  /** A send whose recipient no https relay knows, as its attempt left it. */
  struct UnknownRecipient {
    RelayEnvelope envelope;
    /** The account to dial for its links (TryAmpFallback); empty: links are not tried. */
    std::string links_account;
    uint64_t serial = 0;
    /** The request's part of the outcome (no result yet), the recipient, and the relay's answer. */
    DeliveryOutcome outcome;
    std::string recipient;
    Error failure;
    /** Once it ended, whichever way (cancelled too). */
    std::function<void()> after;
  };
  /**
   * The end of such a send. The recipient's node relays were left a copy: their answer first, for
   * node_relay_answer_wait_ at most; delivered by relay when one took it. Else over links (EndOverLinks). Only its own
   * chat's later messages wait for that: a retry's other chats go on.
   */
  void EndUnknownRecipient(UnknownRecipient send);
  void EndOverLinks(UnknownRecipient send);
  /** An attempt no https relay took, its copy left with the recipient's node relays. */
  struct NodeRelayWait {
    std::shared_ptr<NodeRelayAnswer> node_relays;
    uint64_t serial = 0;
    /** The request's part of the outcome (no result yet), and the recipient. */
    DeliveryOutcome outcome;
    std::string recipient;
    /** One took it, before its end is told; may be empty. */
    std::function<void()> taken;
    /** None did, or none answered: what ends the attempt then. */
    std::function<void()> not_taken;
    /** Once it ended delivered, or was cancelled. */
    std::function<void()> after;
  };
  /** Their answer, for node_relay_answer_wait_ at most, and then one of its ends, on a worker. */
  void WaitForNodeRelays(NodeRelayWait wait);
  /**
   * Whether an attempt that ended in `failure` waits for them: the https relays failed themselves, or there is none, and
   * the node relays were asked.
   */
  static bool NodeRelaysMayHaveIt(const RelayEnvelope& envelope, const Error& failure);
  /** A first send's end in `failure`: queued for a retry, or failed. */
  void EndFirstTry(const DeliveryRequest& request, uint64_t serial, const Error& failure);
  /** A queued item's try ended in `failure`: back into `batch` for a later retry, its lane behind it, or failed. */
  void EndRetry(RetryBatch& batch, Pending item, const Error& failure);
  /** Its tries left are quiet ones from now on, unless it was cancelled. */
  void KeepQuiet(Quiet item);
  /** One quiet try of each there is now, unless an earlier round still runs. */
  void TryQuiets();
  /** The round's item `at`, and then the next one. Blocking (a relay send). */
  void TryQuiet(const std::shared_ptr<const std::vector<uint64_t>>& round, size_t at);
  /**
   * `on_done` with the first of the answer given to the function returned and, `limit` from now, `late()`; whatever
   * comes second is dropped.
   */
  template <typename Answer>
  std::function<void(Answer)> AnswerWithin(std::chrono::milliseconds limit, std::function<Answer()> late,
                                           std::function<void(Answer)> on_done);
  /**
   * The relay does not know `envelope`'s recipient: over a link to each device it has a copy for (an account copy: to
   * `account_key`, the request's `amp_fallback_key`), when one can be had — then true, and `on_done` is called once
   * every one of them has answered, with the keys of those that took it. Delivered when one device took it; a device
   * that did not is not tried again here (FinishFallback names it).
   */
  bool TryAmpFallback(const RelayEnvelope& envelope, const std::string& account_key,
                      std::function<void(const std::vector<std::string>& took)> on_done);
  /** Its end, final: delivered over a link when a device `took` it, else the relay's failure; and who was not reached. */
  void FinishFallback(const UnknownRecipient& send, const std::vector<std::string>& took);
  /**
   * Over a link: the notice ahead of `envelope`, when it has one, and `envelope` once that is answered (nothing more
   * once the outbox is gone). `on_done` runs on the transport's thread, maybe after the outbox is gone: a StepOnAnswer,
   * or bound to `lifetime_` and no more than a log line there.
   */
  void SendPair(const std::shared_ptr<IDirectMessageClient>& chat, const std::string& peer_key,
                const RelayEnvelope& envelope, std::function<void(DirectSendRoe)> on_done) const;
  /**
   * What an answer runs, on whichever thread it comes: `step` on a worker, and nothing once the outbox is gone. `step`
   * is bound here, before the send is handed on, and not as the answer comes: the destructor's wait covers what was
   * bound before it began, and nothing bound while it is under way.
   */
  template <typename Answer>
  std::function<void(Answer)> StepOnAnswer(std::function<void(Answer)> step, bool critical = false) const;
  /** `chat`'s SendEnvelopeAsync, ended by `direct_send_timeout_` when the transport never answers. */
  void SendDirect(const std::shared_ptr<IDirectMessageClient>& chat, const std::string& peer_key,
                  const RelayEnvelope& envelope, std::function<void(DirectSendRoe)> on_done);
  /** Schedule the control-lane send again after `failure` (ControlRetryAfter); false: given up. */
  bool RetryControlLater(Pending item, const Error& failure);
  /** A control-lane retry's turn: over the relay, again later when that fails. */
  void RetryControlNow(Pending item);
  bool Paused(const std::string& thread_id) const { return !thread_id.empty() && paused_ && paused_(thread_id); }

  std::function<std::shared_ptr<IDirectMessageClient>()> direct_chat_;
  /** A direct send's answer is waited for this long (the transport's own deadline is a few seconds). */
  std::chrono::milliseconds direct_send_timeout_{30000};
  std::chrono::milliseconds node_relay_answer_wait_ = kNodeRelayAnswerWait;
  std::chrono::milliseconds quiet_tries_window_ = kQuietTriesWindow;
  std::atomic<IRelayClient*> relay_{nullptr};
  std::function<void(const DeliveryOutcome&)> on_outcome_;
  std::function<bool(const std::string&)> paused_;
  /** A row's sends under way: when the first started (util::MonotonicNowMs), and how many requests have not ended. */
  struct ActiveSend {
    int64_t started_ms = 0;
    int requests = 0;
    /** Its chat, and its first request's serial (its place in the chat's order). */
    std::string thread_id;
    uint64_t first_serial = 0;
    /** It keeps no place there: a group's message, or a request for one attempt. */
    bool unordered = false;
  };

  mutable std::mutex mutex_;
  std::vector<Pending> queue_;
  std::vector<Quiet> quiet_;
  /** A round of quiet tries is on (TryQuiets). */
  bool quiet_round_ = false;
  /** By message id (SendStartedMs). */
  std::unordered_map<std::string, ActiveSend> active_;
  /** By message id: how many of its deliveries are being told (Finish), after their requests ended. */
  std::unordered_map<std::string, int> telling_delivered_;
  /** Order lanes a retry batch is sending now: another batch leaves them alone. */
  std::unordered_set<std::string> batch_lanes_;
  /**
   * A cancelled message's requests up to this serial: none of them starts another attempt. Only while the message is
   * in `active_` (it goes with its last request), so it holds no more ids than `active_` does.
   */
  std::unordered_map<std::string, uint64_t> cancelled_;
  /** The last request's serial (BeginActive). */
  uint64_t next_serial_ = 0;
  /** By a sequence number of ours: the timer's id is not known until it is scheduled. */
  std::unordered_map<uint64_t, ControlRetry> control_retries_;
  uint64_t next_control_retry_ = 0;
  /** What the retry timers run, and what an answer does, binds to it: nothing of theirs reaches a destroyed outbox. */
  pp::Lifetime lifetime_;
};

} // namespace pp::delivery
