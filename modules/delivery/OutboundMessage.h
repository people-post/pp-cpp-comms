#pragma once

#include "delivery/types/SendRelayOptions.h"

#include "common/Error.h"
#include "delivery/types/RelayEnvelope.h"
#include "delivery/types/IChatTargets.h"
#include "delivery/types/IMessageRows.h"
#include "delivery/types/MessageRecordTypes.h"
#include "core/crypto/CryptoTypes.h"
#include "delivery/types/IPeerSessionStore.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>

#include "delivery/types/Names.h"

namespace pp::delivery {

/**
 * What a send of ours writes and puts on the wire: the outbound message row, its sealed payload and
 * its envelope (unsigned — signing is the identity's). MeshDeliveryOrchestrator picks the
 * transports and runs the send; these hold the rules both the direct and the group send share.
 */

// --- The message row --------------------------------------------------------------------------------

/**
 * A pending, relay-visible message from us (rich payload options applied). `options.message_id` / `timestamp_ms`, when
 * set, win over `id` / `now_ms`.
 */
ThreadMessage NewOutboundMessage(const std::string& thread_id, const std::string& text, const SendRelayOptions& options,
                                 std::string id, int64_t now_ms);

/** The per-target reaction cap; never stops a delete. */
Roe<void> CheckAnnotationCap(const IMessageRows& store, const std::string& thread_id, const ThreadMessage& message);

/**
 * Whether `target_id` already carries kMaxAnnotationsPerTarget annotations the cap counts: reactions (and types this
 * build does not know), never deletes or edits. CountAnnotationsForTarget, which counts every annotation row, stays as
 * it is (the "anything aimed at it?" check on ingest).
 */
Roe<bool> AnnotationCapReached(const IMessageRows& store, const std::string& thread_id, const std::string& target_id);

/** A number of ours may go out: at most kMaxSenderSeq, which every receiver refuses past. */
Roe<void> CheckOwnNumber(uint64_t sender_seq);

/**
 * Check the reaction cap, number `message` on its thread's chat target (sender seq, session epoch) and append it to
 * `store` (the app's thread store is both). One the cap refuses takes no number.
 */
Roe<ThreadMessage> AppendOutboundMessage(IChatTargets& targets, IMessageRows& store, ThreadMessage message);

// --- A direct send ------------------------------------------------------------------------------------

struct DirectSendGate {
  bool direct_thread = false;
  ThreadChannel channel = ThreadChannel::E2ePublic;
  bool peer_known = false;
  /** E2E: the thread's integrity is broken (messaging paused). */
  bool compromised = false;
  /** E2E: the key is verified with the contact. */
  bool psk_ready = true;
  /** Public: this chat continues on another device. */
  bool locked_out = false;
};

/** Whether this device may send on the thread now (and why not). */
Roe<void> CheckDirectSendAllowed(const DirectSendGate& gate);

/** The peer's account KEM public key (the directory's). */
using PeerKemPublicFn = std::function<Roe<ByteVector>(const PeerSessionKey&)>;

struct SealedPayload {
  std::string payload_b64;
  std::optional<std::string> key_init_b64;
};

/**
 * The direct send's payload: E2E channels encrypt under the epoch's master PSK — on a public chat
 * with none yet, under a session opened to the peer's account key, announced by a key_init on every
 * send until the peer is heard under it; plaintext channels encode. `options.key_init_b64` (a key
 * rotation) requires the current key and is carried as given.
 */
Roe<SealedPayload> SealDirectPayload(const ThreadMessage& message, const DirectChatTarget& thread_target,
                                     const std::string& sender_account_id, const SendRelayOptions& options,
                                     IPeerSessionStore& psk_store, const PeerKemPublicFn& peer_kem);

/** A copy of a message for one of the peer's devices: numbered in that device pair, sealed under its session. */
struct PairCopy {
  ThreadMessage numbered;
  SealedPayload sealed;
};

/**
 * `message`'s copy in the device-pair session `pair` (its `peer_device` set): at the session's epoch
 * (opened to `peer_device_kem` if there is none yet, announced by a key_init on every send until the
 * device is heard under it), numbered by the pair. E2E public only.
 */
Roe<PairCopy> SealPairCopy(const ThreadMessage& message, const std::string& sender_account_id,
                           const SendRelayOptions& options, IPeerSessionStore& psk_store, const PeerSessionKey& pair,
                           const ByteVector& peer_device_kem);

/** Who sends, as an envelope names us. */
struct EnvelopeSender {
  /** Our Account ID: the envelope's sender and, on the relay, the sending account. */
  std::string account_id;
  /** This device's PeerId: it signs the envelope. */
  std::string device;
  /** Our account card (JSON), carried with every key_init so the peer can verify and answer every device. */
  std::optional<Object> card;
  /** The recipient's mailbox has the card already, in a record before this one: it does not ride again. */
  bool card_shown = false;
};

/** The account copy of a numbered message (every device of the account reads it). */
RelayCopy AccountCopy(const ThreadMessage& numbered, SealedPayload sealed);
/** A device's copy, as SealPairCopy numbered and sealed it. */
RelayCopy DeviceCopy(const std::string& device, PairCopy copy);

/**
 * Whether a chat-route send wakes the recipient: what the sender decided (`options.wake`: a system-control row its
 * owner counts as news for the recipient wakes, a copy re-sent to a device that asked for it does not), else by the
 * content — true for what the transcript shows as a new message, false for annotations (reactions, retracts, edits),
 * system-control rows (a payload naming a `control_type`: call summary, group membership, ...) and anything else.
 * Only such a send carries a `wake_hint`, which is what the relay pushes on.
 */
bool RaisesWakePush(const ThreadMessage& message, const SendRelayOptions& options);

/**
 * A direct send's envelope to the account `recipient` (its relay inbox): one relay record with `copies` for the
 * account's devices, or the account copy. `order_key`: its relay index. `options`: the send's, for whether it wakes the
 * recipient (RaisesWakePush).
 */
RelayEnvelope BuildDirectEnvelope(const ThreadMessage& message, const SendRelayOptions& options,
                                  const EnvelopeSender& sender, ThreadChannel channel, const std::string& recipient,
                                  std::vector<RelayCopy> copies, uint64_t order_key);

/**
 * Control-lane signaling (call control) prefers the relay when a route is known (Amp's open + ack per message races the
 * media setup); everything else tries Amp first when the peer is reachable there.
 */
bool DirectSendTriesAmpFirst(bool amp_reachable, bool has_relay_route, bool critical_lane);

/**
 * Control-lane signaling to a peer with a live link goes over it as well as by the relay — at once, not after a relay
 * failure. The relay is kept (it reaches every device and survives a link that is about to drop); the receiver's
 * control lane takes the first copy and drops the other.
 */
bool ControlAlsoGoesDirect(bool peer_connected, bool has_relay_route, bool critical_lane);

// --- A group send -------------------------------------------------------------------------------------

/**
 * One member's envelope of a group send: `copies` for the member's devices (each a pairwise payload numbered in its
 * device pair, with a key_init while that session is ours and not yet confirmed), or the member's account copy,
 * addressed to the member's account (its relay inbox). The route names no group (the copies carry it inside);
 * `group_id` only makes the pair's stream id. `options`: the send's, for whether it wakes the member (RaisesWakePush).
 */
RelayEnvelope BuildGroupMemberEnvelope(const ThreadMessage& message, const SendRelayOptions& options,
                                       const EnvelopeSender& sender, const std::string& group_id,
                                       const std::string& recipient, std::vector<RelayCopy> copies, uint64_t order_key);

// --- The outbox: sends queued after a failed relay attempt ----------------------------------------

/**
 * A control-lane record is tried promptly this long; one of an undeclared kind, not past it. A declared kind is tried
 * for its lifetime (MessageKinds: RetryWindowMsOf) — a call's signaling two minutes, a file ask a week.
 */
inline constexpr int64_t kControlRetryWindowMs = 2 * 60 * 1000;

/**
 * Whether a queued send is still worth trying: a control-lane record only within its window (`control_window_ms`,
 * its kind's lifetime; 0: kControlRetryWindowMs), and nothing on a chat whose messaging is paused (integrity broken).
 */
bool OutboxSendStillWanted(bool control_lane, int64_t age_ms, bool thread_paused, int64_t control_window_ms = 0);

/**
 * After another failed relay attempt (`attempts` so far, the last ending in `failure`): queue it again, or give up
 * (failed) — at once when the relay refused the request itself (a rejected notice was sent again on every poll).
 */
bool OutboxRetryAgain(int attempts, const Error& failure);

/**
 * The relay refused the record itself (malformed, too large): it takes these bytes at no time. Not so for a recipient it
 * does not know, one that charges, or an app it finds too old: those may change.
 */
bool RelayRefusedForGood(const Error& failure);
/**
 * The relay could not be reached or failed itself (a transport failure, a timeout, a 5xx): no answer to the send, and it
 * may take it later.
 */
bool RelayFailedItself(const Error& failure);
/** No relay is set up for the send, here or by the recipient's card: none was asked (RelaySendCoordinator). */
bool NoRelayToAsk(const Error& failure);
/**
 * After another failed quiet try (DeliveryOutbox: a message a node relay took) of `attempts` so far: tried again only
 * while the relays fail themselves. Whatever a relay answers ends it: a price is not paid and the recipient's stranger
 * quota not waited for.
 */
bool QuietTryAgain(int attempts, const Error& failure);
/** The relay answered a send `recipient_not_registered`: the recipient is not on this relay. Final. */
bool RelayRecipientNotRegistered(const Error& failure);
/** The relay answered a send `payment_required`: the recipient charges strangers. Final until paid. */
bool RelayPaymentRequired(const Error& failure);
/** The recipient's initiation floor (pp_credit minor units) a `payment_required` named; 0 when it named none. */
int64_t RelayPaymentRequiredFloor(const Error& failure);
/** The relay answered a send `stranger_quota_exceeded`: sent again later, after a backoff. */
bool RelayStrangerQuota(const Error& failure);
/**
 * The relay refused the grant the send carried (`grant_expired`, `invalid_grant`). That is the relay's word: the grant is
 * the recipient's, signed (RelayGrantCoordinator::GrantRefused).
 */
bool RelayGrantRefused(const Error& failure);
/** How long a send refused for the stranger quota waits before its next try (`attempts` so far): 1 min, doubling to 16. */
std::chrono::milliseconds StrangerQuotaRetryAfter(int attempts);
/** A send refused for the stranger quota is tried at most this many times (about two hours of backoff). */
inline constexpr int kMaxStrangerQuotaAttempts = 8;

/** The control lane's prompt retries back off to this and stay there for the prompt window (kControlRetryWindowMs). */
inline constexpr std::chrono::milliseconds kControlRetryMaxDelay{16000};
/** Past the prompt window, a longer-lived record's retries keep doubling up to this. */
inline constexpr std::chrono::milliseconds kControlRetrySlowMaxDelay{5 * 60 * 1000};

/**
 * When to send a control-lane envelope again after its relay send failed (`attempts` sends so far, the
 * last ending in `failure`; the envelope `age_ms` old): 1 s, then doubling to kControlRetryMaxDelay while it is in the
 * prompt window (signaling is live, so it does not wait for an inbox wake), then on to kControlRetrySlowMaxDelay. None
 * when the relay refused the request itself, or when the retry would land past `window_ms` (its kind's lifetime; 0:
 * kControlRetryWindowMs).
 */
std::optional<std::chrono::milliseconds> ControlRetryAfter(int attempts, int64_t age_ms, const Error& failure,
                                                           int64_t window_ms = 0);

} // namespace pp::delivery
