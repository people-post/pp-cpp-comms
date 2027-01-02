#include "delivery/DeliveryOutbox.h"

#include "delivery/CardAhead.h"
#include "delivery/NodeRelayAnswer.h"

#include "delivery/types/RelayStreamKey.h"
#include "common/runtime/AppRuntime.h"
#include "delivery/types/Names.h"
#include "delivery/OutboundMessage.h"
#include "core/net/OrgBackendClients.h"
#include "common/Utilities.h"
#include "common/LogText.h"
#include "core/runtime/BackgroundActivity.h"

#include <algorithm>
#include <iterator>
#include <memory>
#include <unordered_set>
#include <utility>

namespace pp::delivery {

DeliveryOutbox::DeliveryOutbox(std::function<std::shared_ptr<IDirectMessageClient>()> direct_chat)
    : direct_chat_(std::move(direct_chat)) {
  redirectLogger("DeliveryOutbox");
}

DeliveryOutbox::~DeliveryOutbox() {
  std::vector<uint64_t> timers;
  {
    std::lock_guard lock(mutex_);
    for (const auto& entry : control_retries_) {
      timers.push_back(entry.second.timer_id);
    }
    control_retries_.clear();
  }
  for (const uint64_t timer : timers) {
    AppRuntime::CancelCoordinatorTimer(timer);
  }
  lifetime_.InvalidateAndWait();
}

namespace {

/** Over a link: the notice ahead of `envelope`, when it has one, and `envelope` once that is answered. */
void SendPairAsync(const std::shared_ptr<IDirectMessageClient>& chat, const std::string& peer_key,
                   const RelayEnvelope& envelope, std::function<void(DirectSendRoe)> on_done) {
  if (!envelope.ahead) {
    chat->SendEnvelopeAsync(peer_key, envelope, std::move(on_done));
    return;
  }
  chat->SendEnvelopeAsync(peer_key, envelope.ahead->Notice(),
                          [chat, peer_key, envelope, on_done = std::move(on_done)](DirectSendRoe notice) mutable {
                            if (!notice) {
                              on_done(std::move(notice));
                              return;
                            }
                            chat->SendEnvelopeAsync(peer_key, envelope, std::move(on_done));
                          });
}

/**
 * The Amp key each of `envelope`'s copies goes over a link by: the device it is for, or `account_key` for an account
 * copy (and for an envelope that lists none). More than one: no single link's answer ends the record.
 */
std::vector<std::string> LinkKeysOf(const RelayEnvelope& envelope, const std::string& account_key) {
  std::vector<std::string> keys;
  for (const RelayCopy& copy : RelayCopiesOf(envelope)) {
    const std::string& key = copy.recipient_device.empty() ? account_key : copy.recipient_device;
    if (std::find(keys.begin(), keys.end(), key) == keys.end()) {
      keys.push_back(key);
    }
  }
  if (keys.empty()) {
    keys.push_back(account_key);
  }
  return keys;
}

/** Where an attempt's node relays' answer goes: a message's (it has a row in `thread_id`); none on the control lane. */
std::shared_ptr<NodeRelayAnswer> NodeRelaysOf(const std::string& thread_id) {
  return thread_id.empty() ? nullptr : std::make_shared<NodeRelayAnswer>();
}

} // namespace

DeliveryOutcome DeliveryOutbox::RelayFailureOutcome(DeliveryOutcome outcome, const std::string& recipient,
                                                    const Error& failure) {
  outcome.ok = false;
  outcome.failure = SendFailureFromRelay(failure);
  outcome.detail = failure.message;
  outcome.relay_recipient = recipient;
  outcome.initiation_floor = RelayPaymentRequiredFloor(failure);
  outcome.refused = RelayRefusedForGood(failure);
  outcome.stranger_quota = RelayStrangerQuota(failure);
  return outcome;
}

DeliveryOutcome DeliveryOutbox::DroppedOutcome(const Pending& item) {
  return RelayFailureOutcome(DeliveryOutcome{.thread_id = item.thread_id,
                                             .message_id = item.message_id,
                                             .group_member = item.group_member,
                                             .copy_device = item.copy_device},
                             item.relay_recipient, item.last_failure);
}

void DeliveryOutbox::Report(DeliveryOutcome outcome) {
  if (on_outcome_) {
    on_outcome_(outcome);
  }
}

void DeliveryOutbox::Finish(DeliveryOutcome outcome) {
  bool followers = false;
  const std::string thread_id = outcome.thread_id;
  const std::string message_id = outcome.message_id;
  const bool marks_delivered = outcome.ok && !outcome.once && !thread_id.empty();
  if (!thread_id.empty()) {
    std::lock_guard lock(mutex_);
    EndActiveLocked(message_id);
    outcome.others_decide = active_.contains(message_id) || telling_delivered_.contains(message_id);
    if (marks_delivered) {
      ++telling_delivered_[message_id];
    }
    // Its chat's later messages that waited untried behind it go now, in order.
    followers = !active_.contains(message_id) && outcome.group_member.empty() &&
                std::any_of(queue_.begin(), queue_.end(), [&](const Pending& item) {
                  return item.thread_id == thread_id && item.group_member.empty() && item.attempt_count == 0;
                });
  }
  Report(std::move(outcome));
  if (marks_delivered) {
    std::lock_guard lock(mutex_);
    if (const auto it = telling_delivered_.find(message_id); --it->second == 0) {
      telling_delivered_.erase(it);
    }
  }
  if (followers) {
    AppRuntime::PostWorkerNormal(lifetime_.Bind([this, thread_id]() { Retry(thread_id); }));
  }
}

uint64_t DeliveryOutbox::BeginActive(const std::string& thread_id, const std::string& message_id,
                                     const bool unordered) {
  std::lock_guard lock(mutex_);
  const uint64_t serial = ++next_serial_;
  if (thread_id.empty() || message_id.empty()) {
    return serial;
  }
  ActiveSend& active = active_[message_id];
  if (active.requests == 0) {
    active.started_ms = util::MonotonicNowMs();
    active.thread_id = thread_id;
    active.first_serial = serial;
    active.unordered = unordered;
  }
  ++active.requests;
  return serial;
}

bool DeliveryOutbox::WaitsBehindEarlierLocked(const std::string& thread_id, const std::string& message_id) const {
  const auto mine = active_.find(message_id);
  if (thread_id.empty() || mine == active_.end() || mine->second.unordered) {
    return false;
  }
  return std::any_of(active_.begin(), active_.end(), [&](const auto& entry) {
    return entry.first != message_id && !entry.second.unordered && entry.second.thread_id == thread_id &&
           entry.second.first_serial < mine->second.first_serial;
  });
}

std::unordered_map<std::string, uint64_t> DeliveryOutbox::UnderWayLocked(const std::vector<Pending>& queued) const {
  std::unordered_set<std::string> ids;
  for (const Pending& item : queued) {
    ids.insert(item.message_id);
  }
  std::unordered_map<std::string, uint64_t> first;
  for (const auto& [message_id, active] : active_) {
    if (active.unordered || ids.contains(message_id)) {
      continue;
    }
    const auto [it, added] = first.emplace(active.thread_id, active.first_serial);
    if (!added) {
      it->second = std::min(it->second, active.first_serial);
    }
  }
  return first;
}

std::string DeliveryOutbox::OrderLane(const Pending& item) {
  return item.group_member.empty() ? item.thread_id : item.thread_id + "|" + item.group_member;
}

void DeliveryOutbox::EndActiveLocked(const std::string& message_id) {
  const auto it = active_.find(message_id);
  if (it == active_.end()) {
    return;
  }
  if (--it->second.requests <= 0) {
    active_.erase(it);
    cancelled_.erase(message_id);
  }
}

bool DeliveryOutbox::CancelledLocked(const std::string& thread_id, const std::string& message_id,
                                     const uint64_t serial) const {
  if (thread_id.empty()) {
    return false;
  }
  const auto it = cancelled_.find(message_id);
  return it != cancelled_.end() && serial <= it->second;
}

bool DeliveryOutbox::EndIfCancelled(const std::string& thread_id, const std::string& message_id,
                                    const uint64_t serial) {
  bool wake = false;
  {
    std::lock_guard lock(mutex_);
    if (!CancelledLocked(thread_id, message_id, serial)) {
      return false;
    }
    log().info << "send cancelled message_id=" << message_id << " (no further attempt)";
    EndActiveLocked(message_id);
    wake = FollowersFreeLocked(thread_id);
  }
  if (wake) {
    WakeFollowers({thread_id});
  }
  return true;
}

bool DeliveryOutbox::EndIfCancelled(const DeliveryOutcome& unended, const uint64_t serial) {
  if (!EndIfCancelled(unended.thread_id, unended.message_id, serial)) {
    return false;
  }
  if (unended.once) {
    DeliveryOutcome outcome = unended;
    outcome.ok = false;
    outcome.detail = "Called off";
    Report(std::move(outcome));
  }
  return true;
}

bool DeliveryOutbox::FollowersFreeLocked(const std::string& thread_id) const {
  if (thread_id.empty()) {
    return false;
  }
  const auto queued = [&](const std::string& message_id) {
    return std::any_of(queue_.begin(), queue_.end(),
                       [&](const Pending& item) { return item.message_id == message_id; });
  };
  const bool waiting = std::any_of(queue_.begin(), queue_.end(), [&](const Pending& item) {
    return item.thread_id == thread_id && item.group_member.empty() && item.attempt_count == 0;
  });
  return waiting && std::none_of(active_.begin(), active_.end(), [&](const auto& entry) {
           return !entry.second.unordered && entry.second.thread_id == thread_id && !queued(entry.first);
         });
}

void DeliveryOutbox::WakeFollowers(const std::vector<std::string>& thread_ids) {
  for (const std::string& thread_id : thread_ids) {
    AppRuntime::PostWorkerNormal(lifetime_.Bind([this, thread_id]() { Retry(thread_id); }));
  }
}

std::optional<int64_t> DeliveryOutbox::SendStartedMs(const std::string& message_id) const {
  std::lock_guard lock(mutex_);
  const auto it = active_.find(message_id);
  if (it == active_.end()) {
    return std::nullopt;
  }
  return it->second.started_ms;
}

bool DeliveryOutbox::Enqueue(Pending pending) {
  const std::string thread_id = pending.thread_id;
  bool wake = false;
  {
    std::lock_guard lock(mutex_);
    if (EnqueueLocked(std::move(pending))) {
      return true;
    }
    wake = FollowersFreeLocked(thread_id); // cancelled on its way: what waited behind it goes
  }
  if (wake) {
    WakeFollowers({thread_id});
  }
  return false;
}

bool DeliveryOutbox::EnqueueLocked(Pending pending) {
  if (CancelledLocked(pending.thread_id, pending.message_id, pending.serial)) {
    log().info << "send cancelled message_id=" << pending.message_id << " (not queued again)";
    EndActiveLocked(pending.message_id);
    return false;
  }
  queue_.push_back(std::move(pending));
  return true;
}

namespace {

/** What `request`'s outcomes say of it, before it ended. */
DeliveryOutcome UnendedOf(const DeliveryRequest& request) {
  return {.thread_id = request.thread_id,
          .message_id = request.message_id,
          .group_member = request.group_member,
          .copy_device = request.copy_device,
          .once = request.once};
}

} // namespace

void DeliveryOutbox::Send(DeliveryRequest request) {
  request.envelope.row_thread_id = request.thread_id; // the relays that accept a copy are noted on that row
  request.envelope.node_relays = NodeRelaysOf(request.thread_id);
  const bool critical = request.critical_lane;
  const uint64_t serial =
      BeginActive(request.thread_id, request.message_id, request.once || !request.group_member.empty());
  if (!critical && request.relay_recipient) {
    // In a 1:1 chat messages arrive in the order they were sent: one still on its way — or queued for a retry — holds a
    // later one back; it waits in the queue, untried, and goes right after the earlier one (Finish) or with the next
    // retry, in order.
    std::lock_guard lock(mutex_);
    if (WaitsBehindEarlierLocked(request.thread_id, request.message_id)) {
      log().info << "send waits behind an earlier message of its chat message_id=" << request.message_id;
      EnqueueLocked(Pending{.envelope = std::move(request.envelope),
                            .message_id = request.message_id,
                            .thread_id = request.thread_id,
                            .attempt_count = 0,
                            .amp_peer_key = request.amp_peer_key,
                            .amp_fallback_key = request.amp_fallback_key,
                            .group_member = request.group_member,
                            .copy_device = request.copy_device,
                            .relay_recipient = *request.relay_recipient,
                            .serial = serial,
                            .last_failure = Error("Waiting behind an earlier message")});
      return;
    }
  }
  auto work = [this, serial, request = std::move(request)]() mutable {
    if (EndIfCancelled(UnendedOf(request), serial)) {
      return;
    }
    // From the attempt's start until its outcome is written (the row marked, in the outcome handler): an app going to
    // the background meanwhile is given the time to hear the answer and record it (a relay that took the message while
    // the app was being suspended left the row unsent for good).
    auto background = std::make_shared<BackgroundActivity>("message send");
    auto post_continue = [critical = request.critical_lane](std::function<void()> fn) {
      if (critical) {
        AppRuntime::PostWorkerCritical(std::move(fn));
      } else {
        AppRuntime::PostWorkerNormal(std::move(fn));
      }
    };
    // `direct`: the direct send's failure when it was tried — what the notice says when the relay
    // cannot carry the envelope either.
    auto finish_relay = [this, serial, request, background](std::optional<DirectSendFailure> direct) {
      // After a direct failure the relay is a new attempt.
      if (direct && EndIfCancelled(UnendedOf(request), serial)) {
        return;
      }
      DeliveryOutcome outcome = UnendedOf(request);
      if (!request.relay_recipient) {
        outcome.failure = direct ? SendFailureFromDirect(direct->GetCode()) : SendFailure::NoAddress;
        outcome.detail = direct ? direct->message : "Peer has no Account ID for the relay";
        Finish(std::move(outcome));
        return;
      }
      IRelayClient* relay = relay_.load(std::memory_order_acquire);
      if (!relay) {
        outcome.failure = direct ? SendFailureFromDirect(direct->GetCode()) : SendFailure::RelayNotConfigured;
        outcome.detail = direct ? direct->message : "Relay client not configured";
        Finish(std::move(outcome));
        return;
      }
      if (auto sent = relay->Send(request.envelope); !sent) {
        if (RelayRecipientNotRegistered(sent.error())) {
          EndUnknownRecipient(UnknownRecipient{.envelope = request.envelope,
                                               .links_account = request.amp_fallback_key,
                                               .serial = serial,
                                               .outcome = std::move(outcome),
                                               .recipient = *request.relay_recipient,
                                               .failure = sent.error(),
                                               .after = [background] {}});
          return;
        }
        if (NodeRelaysMayHaveIt(request.envelope, sent.error())) {
          WaitForNodeRelays(
              NodeRelayWait{.node_relays = request.envelope.node_relays,
                            .serial = serial,
                            .outcome = std::move(outcome),
                            .recipient = *request.relay_recipient,
                            .taken =
                                [this, serial, request, failure = sent.error()] {
                                  if (!request.once && QuietTryAgain(1, failure)) {
                                    KeepQuiet(Quiet{.envelope = request.envelope,
                                                    .thread_id = request.thread_id,
                                                    .message_id = request.message_id,
                                                    .serial = serial,
                                                    .attempt_count = 1});
                                  }
                                },
                            .not_taken = [this, serial, request, background,
                                          failure = sent.error()] { EndFirstTry(request, serial, failure); },
                            .after = [background] {}});
          return;
        }
        EndFirstTry(request, serial, sent.error());
        return;
      }
      outcome.ok = true;
      outcome.transport = MessageTransport::Relay;
      outcome.relay_recipient = *request.relay_recipient;
      Finish(std::move(outcome));
    };

    const std::shared_ptr<IDirectMessageClient> chat = direct_chat_ ? direct_chat_() : nullptr;
    const bool reachable = chat && !request.amp_peer_key.empty() && chat->IsPeerReachable(request.amp_peer_key);
    const bool connected = chat && !request.amp_peer_key.empty() && chat->IsPeerConnected(request.amp_peer_key);
    if (ControlAlsoGoesDirect(connected, request.relay_recipient.has_value(), request.critical_lane)) {
      // A live link carries it in milliseconds where the inbox can take tens of seconds; the relay copy still goes (the
      // outcome is its), and the receiver applies whichever lands first.
      SendPairAsync(
          chat, request.amp_peer_key, request.envelope,
          LinkAnswer([this, message_id = request.message_id, peer = request.amp_peer_key](const DirectSendRoe& direct) {
            if (!direct) {
              log().info << "control direct copy failed message_id=" << message_id
                         << " peer=" << pp::logging::LogId(peer) << " err=" << direct.error().message
                         << " (the relay copy stands)";
            }
          }));
      finish_relay(std::nullopt);
      return;
    }
    // Call signaling: Amp's open + ack per message races media setup — the relay first when it can
    // carry it; Amp remains for Amp-only peers.
    if (!DirectSendTriesAmpFirst(reachable, request.relay_recipient.has_value(), request.critical_lane)) {
      finish_relay(std::nullopt);
      return;
    }
    // Fire and forget: this worker is free while the mesh pump drives the open + ack.
    SendDirect(
        chat, request.amp_peer_key, request.envelope,
        [this, request, post_continue, finish_relay = std::move(finish_relay)](DirectSendRoe direct) mutable {
          post_continue([this, request, direct = std::move(direct), finish_relay = std::move(finish_relay)]() mutable {
            if (direct) {
              DeliveryOutcome outcome = UnendedOf(request);
              outcome.ok = true;
              outcome.transport = MessageTransport::Direct;
              Finish(std::move(outcome));
              return;
            }
            log().info << "direct send failed message_id=" << request.message_id
                       << " peer=" << pp::logging::LogId(request.amp_peer_key) << " err=" << direct.error().message
                       << " (relay next when routed)";
            finish_relay(direct.error());
          });
        });
  };
  if (critical) {
    AppRuntime::PostWorkerCritical(std::move(work));
  } else {
    AppRuntime::PostWorkerNormal(std::move(work));
  }
}

void DeliveryOutbox::EndFirstTry(const DeliveryRequest& request, const uint64_t serial, const Error& failure) {
  const std::string recipient = request.relay_recipient.value_or("");
  if (request.once) {
    Finish(RelayFailureOutcome(UnendedOf(request), recipient, failure));
    return;
  }
  Pending pending{.envelope = request.envelope,
                  .message_id = request.message_id,
                  .thread_id = request.thread_id,
                  .attempt_count = 1,
                  .amp_peer_key = request.amp_peer_key,
                  .amp_fallback_key = request.amp_fallback_key,
                  .group_member = request.group_member,
                  .copy_device = request.copy_device,
                  .relay_recipient = recipient,
                  .serial = serial,
                  .last_failure = failure,
                  .control_window_ms = request.control_window_ms};
  if (RelayStrangerQuota(failure)) {
    pending.not_before_ms = util::MonotonicNowMs() + StrangerQuotaRetryAfter(1).count();
  }
  const bool control_lane = request.thread_id.empty();
  bool again = false;
  if (control_lane) {
    again = RetryControlLater(std::move(pending), failure);
  } else if ((again = OutboxRetryAgain(1, failure)) && !Enqueue(std::move(pending))) {
    return; // Cancelled while it was on the way: it ends here.
  }
  log().warning << "relay send failed message_id=" << request.message_id << " peer=" << pp::logging::LogId(recipient)
                << " err=" << failure.message
                << (!again         ? " (not retried)"
                    : control_lane ? " (retrying shortly)"
                                   : " (queued for retry)");
  DeliveryOutcome outcome = RelayFailureOutcome(UnendedOf(request), recipient, failure);
  // Queued for a retry: the send goes on, so the failure is reported without ending it (its row stays queued).
  if (again) {
    outcome.retrying = true;
    Report(std::move(outcome));
  } else {
    Finish(std::move(outcome));
  }
}

void DeliveryOutbox::SendDirect(const std::shared_ptr<IDirectMessageClient>& chat, const std::string& peer_key,
                                const RelayEnvelope& envelope, std::function<void(DirectSendRoe)> on_done) {
  // Whatever the transport does, the attempt ends — its answer, or after direct_send_timeout_ a retryable "not
  // confirmed" (the relay next, or the queue).
  SendPairAsync(chat, peer_key, envelope,
                AnswerWithin<DirectSendRoe>(
                    direct_send_timeout_,
                    [this, peer_key]() -> DirectSendRoe {
                      log().info << "direct send unanswered peer=" << pp::logging::LogId(peer_key) << " after "
                                 << std::chrono::duration_cast<std::chrono::seconds>(direct_send_timeout_).count()
                                 << " s";
                      return DirectSendFailure::Of(DirectSendErr::NotConfirmed, "Direct send unanswered");
                    },
                    LinkAnswer(std::move(on_done))));
}

std::function<void(DirectSendRoe)> DeliveryOutbox::LinkAnswer(std::function<void(DirectSendRoe)> on_done) const {
  return lifetime_.Bind(std::move(on_done));
}

template <typename Answer>
std::function<void(Answer)> DeliveryOutbox::AnswerWithin(const std::chrono::milliseconds limit,
                                                         std::function<Answer()> late,
                                                         std::function<void(Answer)> on_done) {
  // Whichever comes first is the one; the other is dropped. An answer that never comes leaves the timer's copy to end
  // it.
  struct Once {
    std::atomic<bool> done{false};
    std::function<void(Answer)> on_done;
  };
  auto once = std::make_shared<Once>();
  once->on_done = std::move(on_done);
  const uint64_t timer = AppRuntime::ScheduleCoordinatorOneShot(limit, lifetime_.Bind([once, late = std::move(late)]() {
    if (once->done.exchange(true)) {
      return;
    }
    auto finish = std::move(once->on_done);
    finish(late());
  }));
  return [once, timer](Answer answer) {
    if (once->done.exchange(true)) {
      return;
    }
    AppRuntime::CancelCoordinatorTimer(timer);
    auto finish = std::move(once->on_done);
    finish(std::move(answer));
  };
}

void DeliveryOutbox::EndBatch(const std::vector<std::string>& lanes, std::vector<Pending> still_pending) {
  std::vector<std::string> follow; // threads with untried items left: one more pass, in order
  {
    std::lock_guard lock(mutex_);
    for (const std::string& lane : lanes) {
      batch_lanes_.erase(lane);
    }
    for (Pending& item : still_pending) {
      EnqueueLocked(std::move(item));
    }
    for (const Pending& item : queue_) {
      if (item.attempt_count == 0 && item.not_before_ms == 0 &&
          std::find(lanes.begin(), lanes.end(), OrderLane(item)) != lanes.end() &&
          std::find(follow.begin(), follow.end(), item.thread_id) == follow.end()) {
        // Waited behind this batch's lane and was never tried: unless its lane is blocked by a failure the batch
        // queued again (that one goes first, at the next retry), it goes now.
        const bool behind_failure = std::any_of(queue_.begin(), queue_.end(), [&](const Pending& other) {
          return OrderLane(other) == OrderLane(item) && other.message_id != item.message_id &&
                 other.serial < item.serial && other.attempt_count > 0;
        });
        if (!behind_failure) {
          follow.push_back(item.thread_id);
        }
      }
    }
  }
  for (const std::string& thread_id : follow) {
    AppRuntime::PostWorkerNormal(lifetime_.Bind([this, thread_id]() { Retry(thread_id); }));
  }
}

void DeliveryOutbox::EndUnknownRecipient(UnknownRecipient send) {
  const std::shared_ptr<NodeRelayAnswer> node_relays = std::exchange(send.envelope.node_relays, nullptr);
  if (!node_relays || !node_relays->Asked()) {
    EndOverLinks(std::move(send));
    return;
  }
  WaitForNodeRelays(NodeRelayWait{.node_relays = node_relays,
                                  .serial = send.serial,
                                  .outcome = send.outcome,
                                  .recipient = send.recipient,
                                  .not_taken = [this, send] { EndOverLinks(send); },
                                  .after = send.after});
}

bool DeliveryOutbox::NodeRelaysMayHaveIt(const RelayEnvelope& envelope, const Error& failure) {
  return (RelayFailedItself(failure) || NoRelayToAsk(failure)) && envelope.node_relays && envelope.node_relays->Asked();
}

void DeliveryOutbox::WaitForNodeRelays(NodeRelayWait wait) {
  const std::shared_ptr<NodeRelayAnswer> node_relays = wait.node_relays;
  node_relays->WhenEnded(AnswerWithin<bool>(
      node_relay_answer_wait_, [] { return false; },
      lifetime_.Bind([this, wait = std::move(wait)](const bool taken) { // it may be answered after this is gone
        AppRuntime::PostWorkerNormal(lifetime_.Bind([this, wait, taken] {
          if (EndIfCancelled(wait.outcome, wait.serial)) {
            wait.after(); // cancelled while it waited: it goes no other way either
            return;
          }
          if (!taken) {
            wait.not_taken();
            return;
          }
          if (wait.taken) {
            wait.taken();
          }
          DeliveryOutcome outcome = wait.outcome;
          outcome.ok = true;
          outcome.transport = MessageTransport::Relay;
          outcome.relay_recipient = wait.recipient;
          Finish(std::move(outcome));
          wait.after();
        }));
      })));
}

void DeliveryOutbox::KeepQuiet(Quiet item) {
  item.envelope.relay_with_grant_only = true;
  item.taken_ms = util::NowUnixMs();
  log().info << "a node relay took message_id=" << item.message_id << "; its other relays are tried on";
  std::lock_guard lock(mutex_);
  if (!CancelledLocked(item.thread_id, item.message_id, item.serial)) {
    quiet_.push_back(std::move(item));
  }
}

void DeliveryOutbox::TryQuiets() {
  auto round = std::make_shared<std::vector<uint64_t>>();
  {
    std::lock_guard lock(mutex_);
    if (quiet_round_ || quiet_.empty()) {
      return;
    }
    for (const Quiet& item : quiet_) {
      round->push_back(item.serial);
    }
    quiet_round_ = true;
  }
  AppRuntime::PostWorkerNormal(lifetime_.Bind([this, round]() { TryQuiet(round, 0); }));
}

void DeliveryOutbox::TryQuiet(const std::shared_ptr<const std::vector<uint64_t>>& round, const size_t at) {
  const auto find = [this, serial = (*round)[at]] { // under mutex_: a cancel may take it out at any time
    return std::find_if(quiet_.begin(), quiet_.end(), [serial](const Quiet& q) { return q.serial == serial; });
  };
  std::optional<Quiet> item;
  {
    std::lock_guard lock(mutex_);
    if (const auto it = find(); it != quiet_.end()) {
      item = *it;
    }
  }
  if (item) {
    IRelayClient* relay = relay_.load(std::memory_order_acquire);
    bool again = false;
    const bool in_time = util::NowUnixMs() - item->taken_ms < quiet_tries_window_.count();
    if (relay && in_time && !Paused(item->thread_id)) {
      const auto sent = relay->Send(item->envelope);
      again = !sent && QuietTryAgain(item->attempt_count, sent.error());
      log().info << "quiet try message_id=" << item->message_id << " attempt=" << item->attempt_count + 1
                 << (sent ? " taken" : " err=" + sent.error().message) << (again ? " (tried again later)" : "");
    }
    std::lock_guard lock(mutex_);
    if (const auto it = find(); it != quiet_.end()) {
      if (again) {
        ++it->attempt_count;
      } else {
        quiet_.erase(it);
      }
    }
  }
  if (at + 1 < round->size()) {
    AppRuntime::PostWorkerNormal(lifetime_.Bind([this, round, at]() { TryQuiet(round, at + 1); }));
    return;
  }
  std::lock_guard lock(mutex_);
  quiet_round_ = false;
}

void DeliveryOutbox::EndOverLinks(UnknownRecipient send) {
  const auto finish = [this, send](const std::vector<std::string>& took) {
    if (!EndIfCancelled(send.outcome, send.serial)) {
      FinishFallback(send, took);
    }
    send.after();
  };
  if (!TryAmpFallback(send.envelope, send.links_account, [finish](const std::vector<std::string>& took) {
        AppRuntime::PostWorkerNormal([finish, took] { finish(took); });
      })) {
    finish({});
  }
}

void DeliveryOutbox::FinishFallback(const UnknownRecipient& send, const std::vector<std::string>& took) {
  DeliveryOutcome outcome = send.outcome;
  for (const RelayCopy& copy : RelayCopiesOf(send.envelope)) {
    const std::string& device = copy.recipient_device; // empty: the account's copy, for no device by name
    if (!device.empty() && std::find(took.begin(), took.end(), device) == took.end()) {
      outcome.unreached_devices.push_back(device);
    }
  }
  if (!took.empty()) {
    outcome.ok = true;
    outcome.transport = MessageTransport::Direct;
    Finish(std::move(outcome));
    return;
  }
  log().warning << "relay send failed message_id=" << outcome.message_id
                << " peer=" << pp::logging::LogId(send.recipient) << " err=" << send.failure.message
                << " (not retried)";
  Finish(RelayFailureOutcome(std::move(outcome), send.recipient, send.failure));
}

bool DeliveryOutbox::TryAmpFallback(const RelayEnvelope& envelope, const std::string& account_key,
                                    std::function<void(const std::vector<std::string>& took)> on_done) {
  const std::shared_ptr<IDirectMessageClient> chat = direct_chat_ ? direct_chat_() : nullptr;
  if (account_key.empty() || !chat) {
    return false;
  }
  std::vector<std::string> keys = LinkKeysOf(envelope, account_key);
  std::erase_if(keys, [&chat](const std::string& key) { return !chat->IsPeerReachable(key); });
  if (keys.empty()) {
    return false;
  }
  log().info << "relay does not know the recipient message_id=" << envelope.message_id << "; over a link to "
             << keys.size() << " of " << pp::logging::LogId(account_key) << "'s devices";
  // Each device gets it over its own link; done when all have answered.
  struct Gather {
    std::mutex mutex;
    size_t left = 0;
    std::vector<std::string> took;
    std::function<void(const std::vector<std::string>&)> on_done;
  };
  auto gather = std::make_shared<Gather>();
  gather->left = keys.size();
  gather->on_done = std::move(on_done);
  for (const std::string& key : keys) {
    SendDirect(chat, key, envelope, [gather, key](DirectSendRoe direct) {
      {
        std::lock_guard lock(gather->mutex);
        if (direct) {
          gather->took.push_back(key);
        }
        if (--gather->left > 0) {
          return;
        }
      }
      gather->on_done(gather->took); // the last answer: nobody writes it any more
    });
  }
  return true;
}

bool DeliveryOutbox::RetryControlLater(Pending item, const Error& failure) {
  const auto delay = ControlRetryAfter(item.attempt_count, util::NowUnixMs() - item.envelope.timestamp, failure,
                                       item.control_window_ms);
  if (!delay) {
    return false;
  }
  uint64_t seq = 0;
  {
    std::lock_guard lock(mutex_);
    seq = ++next_control_retry_;
  }
  const std::string message_id = item.message_id;
  const bool quota_held = RelayStrangerQuota(failure);
  const uint64_t timer = AppRuntime::ScheduleCoordinatorOneShot(*delay, lifetime_.Bind([this, seq]() {
    std::optional<Pending> due;
    {
      std::lock_guard lock(mutex_);
      auto it = control_retries_.find(seq);
      if (it == control_retries_.end()) {
        return; // Cancelled, or released by a grant, as it fired.
      }
      due = std::move(it->second.item);
      control_retries_.erase(it);
    }
    AppRuntime::PostWorkerCritical(
        lifetime_.Bind([this, item = std::move(*due)]() mutable { RetryControlNow(std::move(item)); }));
  }));
  // Recorded after scheduling (the timer's lock is not taken under ours); the delay is a second at least.
  std::lock_guard lock(mutex_);
  control_retries_[seq] =
      ControlRetry{.timer_id = timer, .message_id = message_id, .item = std::move(item), .quota_held = quota_held};
  return true;
}

void DeliveryOutbox::RetryControlNow(Pending item) {
  IRelayClient* relay = relay_.load(std::memory_order_acquire);
  if (!relay) {
    Enqueue(std::move(item));
    return;
  }
  auto sent = relay->Send(item.envelope);
  DeliveryOutcome outcome{.thread_id = item.thread_id,
                          .message_id = item.message_id,
                          .group_member = item.group_member,
                          .copy_device = item.copy_device};
  if (sent) {
    log().info << "control retry delivered message_id=" << item.message_id << " attempt=" << item.attempt_count + 1;
    outcome.ok = true;
    outcome.transport = MessageTransport::Relay;
    Report(std::move(outcome));
    return;
  }
  item.attempt_count += 1;
  const int attempts = item.attempt_count;
  const RelayEnvelope envelope = item.envelope;
  if (RetryControlLater(std::move(item), sent.error())) {
    return;
  }
  log().warning << "control retry gave up message_id=" << outcome.message_id << " attempts=" << attempts
                << " err=" << sent.error().message;
  Report(RelayFailureOutcome(std::move(outcome), envelope.recipient_account_id.value_or(""), sent.error()));
}

void DeliveryOutbox::Cancel(const std::string& message_id) {
  std::vector<uint64_t> timers;
  std::vector<std::string> wake; // chats whose later messages waited behind this one, untried
  {
    std::lock_guard lock(mutex_);
    std::vector<std::string> threads;
    std::erase_if(queue_, [&](const Pending& pending) {
      if (pending.message_id != message_id) {
        return false;
      }
      if (!pending.thread_id.empty()) {
        EndActiveLocked(pending.message_id);
        if (std::find(threads.begin(), threads.end(), pending.thread_id) == threads.end()) {
          threads.push_back(pending.thread_id);
        }
      }
      return true;
    });
    std::erase_if(quiet_, [&](const Quiet& item) { return item.message_id == message_id; });
    for (const std::string& thread_id : threads) {
      if (FollowersFreeLocked(thread_id)) {
        wake.push_back(thread_id);
      }
    }
    if (active_.contains(message_id)) {
      cancelled_[message_id] = next_serial_; // what is still on its way (or held by a Retry) goes no further
    }
    std::erase_if(control_retries_, [&](const auto& entry) {
      if (entry.second.message_id != message_id) {
        return false;
      }
      timers.push_back(entry.second.timer_id);
      return true;
    });
  }
  for (const uint64_t timer : timers) {
    AppRuntime::CancelCoordinatorTimer(timer);
  }
  WakeFollowers(wake);
}

void DeliveryOutbox::PurgeThread(const std::string& thread_id) {
  std::lock_guard lock(mutex_);
  std::erase_if(quiet_, [&](const Quiet& item) { return item.thread_id == thread_id; });
  std::erase_if(queue_, [&](const Pending& pending) {
    if (pending.thread_id != thread_id) {
      return false;
    }
    if (!pending.thread_id.empty()) {
      EndActiveLocked(pending.message_id);
    }
    return true;
  });
}

void DeliveryOutbox::ReleaseHeldFor(const std::string& recipient) {
  if (recipient.empty()) {
    return;
  }
  bool held = false;
  std::vector<std::pair<uint64_t, ControlRetry>> released; // by refusal order (seq)
  {
    std::lock_guard lock(mutex_);
    std::erase_if(control_retries_, [&](auto& entry) {
      if (!entry.second.quota_held || entry.second.item.relay_recipient != recipient) {
        return false;
      }
      released.emplace_back(entry.first, std::move(entry.second));
      return true;
    });
    for (Pending& item : queue_) {
      if (item.not_before_ms != 0 && item.relay_recipient == recipient) {
        item.not_before_ms = 0;
        held = true;
      }
    }
  }
  std::sort(released.begin(), released.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  for (auto& [seq, retry] : released) {
    AppRuntime::CancelCoordinatorTimer(retry.timer_id);
    RetryControlNow(std::move(retry.item));
  }
  if (held || !released.empty()) {
    log().info << "grant from " << pp::logging::LogId(recipient)
               << " arrived: sending what its stranger quota held back (control " << released.size() << ")";
  }
  if (held) {
    Retry();
  }
}

void DeliveryOutbox::Retry(const std::string& only_thread) {
  if (only_thread.empty()) {
    TryQuiets();
  }
  std::vector<Pending> pending;
  std::vector<std::string> lanes;           // the order lanes this batch takes (no other batch runs them meanwhile)
  const int64_t now_ms = util::NowUnixMs(); // wall: the age of a stored send time (envelope.timestamp)
  const int64_t mono_ms = util::MonotonicNowMs(); // monotonic: a stranger-quota backoff (not_before_ms)
  {
    std::lock_guard lock(mutex_);
    std::vector<Pending> all;
    all.swap(queue_);
    // In the order they were first sent: a lane's (a 1:1 chat's, a group member's) items go one after another, and one
    // not due yet (a stranger-quota backoff) holds back every later one of its lane.
    std::stable_sort(all.begin(), all.end(), [](const Pending& a, const Pending& b) { return a.serial < b.serial; });
    const std::unordered_map<std::string, uint64_t> under_way = UnderWayLocked(all);
    std::unordered_map<std::string, std::string> held; // lane -> the message holding it (its other copies may go)
    for (Pending& item : all) {
      const std::string lane = OrderLane(item);
      const bool other_thread = !only_thread.empty() && item.thread_id != only_thread;
      const bool lane_busy = batch_lanes_.contains(lane); // another batch is sending it: it keeps the order
      const auto holder = held.find(lane);
      const bool held_back = holder != held.end() && holder->second != item.message_id;
      const auto earlier = item.group_member.empty() ? under_way.find(item.thread_id) : under_way.end();
      const bool passes = earlier != under_way.end() && earlier->second < item.serial; // one still on its way
      if (other_thread || lane_busy || held_back || passes || item.not_before_ms > mono_ms) {
        if (!other_thread && holder == held.end()) {
          held.emplace(lane, item.message_id);
        }
        queue_.push_back(std::move(item));
        continue;
      }
      if (std::find(lanes.begin(), lanes.end(), lane) == lanes.end()) {
        lanes.push_back(lane);
      }
      pending.push_back(std::move(item));
    }
    for (const std::string& lane : lanes) {
      batch_lanes_.insert(lane);
    }
  }
  std::vector<Pending> dropped; // rows whose request ends here (not sent again)
  std::erase_if(pending, [this, now_ms, &dropped](const Pending& item) {
    const bool control_lane = item.thread_id.empty();
    if (OutboxSendStillWanted(control_lane, now_ms - item.envelope.timestamp, Paused(item.thread_id),
                              item.control_window_ms)) {
      return false;
    }
    if (!control_lane) {
      dropped.push_back(item);
    }
    return true;
  });
  for (const Pending& item : dropped) {
    Finish(DroppedOutcome(item)); // its row was queued until now: the last failure is its end
  }
  if (pending.empty()) {
    EndBatch(lanes, {});
    return;
  }
  AppRuntime::PostWorkerNormal(
      [this, batch = RetryBatch{.lanes = std::move(lanes), .pending = std::move(pending)}]() mutable {
        RunBatch(std::move(batch));
      });
}

DeliveryOutbox::RetryBatch DeliveryOutbox::TakeLane(RetryBatch& batch, const size_t from, const std::string& lane) {
  RetryBatch own{.lanes = {lane}};
  const auto take = [&lane](std::vector<Pending>& items, const size_t first, std::vector<Pending>& to) {
    const auto begin = items.begin() + static_cast<std::ptrdiff_t>(std::min(first, items.size()));
    const auto gone = std::stable_partition(begin, items.end(), [&](const Pending& i) { return OrderLane(i) != lane; });
    std::move(gone, items.end(), std::back_inserter(to));
    items.erase(gone, items.end());
  };
  take(batch.pending, from, own.pending);
  take(batch.still_pending, 0, own.still_pending);
  if (auto blocked = batch.blocked.extract(lane)) {
    own.blocked.insert(std::move(blocked));
  }
  std::erase(batch.lanes, lane);
  return own;
}

void DeliveryOutbox::EndRetry(RetryBatch& batch, Pending item, const Error& failure) {
  if (!OutboxRetryAgain(item.attempt_count, failure)) {
    Finish(RelayFailureOutcome(DeliveryOutcome{.thread_id = item.thread_id,
                                               .message_id = item.message_id,
                                               .group_member = item.group_member,
                                               .copy_device = item.copy_device},
                               item.envelope.recipient_account_id.value_or(""), failure));
    return;
  }
  item.attempt_count += 1;
  item.last_failure = failure;
  batch.blocked.emplace(OrderLane(item), item.message_id);
  if (RelayStrangerQuota(failure)) {
    item.not_before_ms = util::MonotonicNowMs() + StrangerQuotaRetryAfter(item.attempt_count).count();
  }
  batch.still_pending.push_back(std::move(item));
}

void DeliveryOutbox::RunBatch(RetryBatch run) {
  // As a first send's: the batch's outcomes are written before the app may be suspended.
  auto background = std::make_shared<BackgroundActivity>("message retry");
  // No relay set (yet): each item still counts the try (try_relay: "Relay client not configured"), so one never waits
  // forever on a relay that does not come — it fails once its retries are used up.
  auto batch = std::make_shared<RetryBatch>(std::move(run));
  // Held by this call and by each send still in flight; it reaches itself only weakly. A strong
  // self-capture was a cycle that kept every batch's closure alive after it ended.
  auto process = std::make_shared<std::function<void(size_t)>>();
  *process = [this, batch, background,
              weak_process = std::weak_ptr<std::function<void(size_t)>>(process)](size_t index) {
    const auto process = weak_process.lock();
    if (!process) {
      return;
    }
    if (index >= batch->pending.size()) {
      EndBatch(batch->lanes, std::move(batch->still_pending));
      return;
    }
    Pending item = std::move(batch->pending[index]);
    if (const auto holder = batch->blocked.find(OrderLane(item));
        holder != batch->blocked.end() && holder->second != item.message_id) {
      batch->still_pending.push_back(std::move(item)); // behind an earlier one still to be tried again: untried
      (*process)(index + 1);
      return;
    }
    if (Paused(item.thread_id)) {
      Finish(DroppedOutcome(item)); // dropped, not queued again: its request ends with its last failure
      (*process)(index + 1);
      return;
    }
    if (EndIfCancelled(item.thread_id, item.message_id, item.serial)) {
      (*process)(index + 1);
      return;
    }
    // Over a link only when the record holds one copy: that link's answer ends it. One with several goes by the relay,
    // which reaches everyone it is for.
    const std::vector<std::string> link_keys =
        LinkKeysOf(item.envelope,
                   !item.amp_peer_key.empty() ? item.amp_peer_key : item.envelope.recipient_account_id.value_or(""));
    const bool several = link_keys.size() > 1;
    const std::string peer_key = several ? std::string() : link_keys.front();
    auto try_relay = [this, batch, background, process, index, several](Pending item) mutable {
      if (EndIfCancelled(item.thread_id, item.message_id, item.serial)) {
        (*process)(index + 1);
        return;
      }
      item.envelope.node_relays = NodeRelaysOf(item.thread_id);
      IRelayClient* relay = relay_.load(std::memory_order_acquire);
      auto result = relay ? relay->Send(item.envelope) : Roe<void>(Error("Relay client not configured"));
      if (result) {
        Finish(DeliveryOutcome{.thread_id = item.thread_id,
                               .message_id = item.message_id,
                               .ok = true,
                               .transport = MessageTransport::Relay,
                               .group_member = item.group_member,
                               .copy_device = item.copy_device,
                               .relay_recipient = item.envelope.recipient_account_id.value_or("")});
      } else if (RelayRecipientNotRegistered(result.error())) {
        // As a first send's. It may wait: its chat's later items go when it ended, the batch's others now. A record of
        // one copy has tried its link already.
        auto behind = std::make_shared<RetryBatch>(TakeLane(*batch, index + 1, OrderLane(item)));
        EndUnknownRecipient(UnknownRecipient{.envelope = item.envelope,
                                             .links_account = several ? item.amp_fallback_key : std::string(),
                                             .serial = item.serial,
                                             .outcome = {.thread_id = item.thread_id,
                                                         .message_id = item.message_id,
                                                         .group_member = item.group_member,
                                                         .copy_device = item.copy_device},
                                             .recipient = item.relay_recipient,
                                             .failure = result.error(),
                                             .after = [this, background, behind] { RunBatch(std::move(*behind)); }});
        (*process)(index + 1);
        return;
      } else if (NodeRelaysMayHaveIt(item.envelope, result.error())) {
        // As a first send's; its chat's later items wait as above.
        auto behind = std::make_shared<RetryBatch>(TakeLane(*batch, index + 1, OrderLane(item)));
        const auto go_on = [this, background, behind] { RunBatch(std::move(*behind)); };
        WaitForNodeRelays(NodeRelayWait{.node_relays = item.envelope.node_relays,
                                        .serial = item.serial,
                                        .outcome = {.thread_id = item.thread_id,
                                                    .message_id = item.message_id,
                                                    .group_member = item.group_member,
                                                    .copy_device = item.copy_device},
                                        .recipient = item.relay_recipient,
                                        .taken =
                                            [this, item, failure = result.error()] {
                                              if (QuietTryAgain(item.attempt_count, failure)) {
                                                KeepQuiet(Quiet{.envelope = item.envelope,
                                                                .thread_id = item.thread_id,
                                                                .message_id = item.message_id,
                                                                .serial = item.serial,
                                                                .attempt_count = item.attempt_count + 1});
                                              }
                                            },
                                        .not_taken =
                                            [this, item, behind, go_on, failure = result.error()] {
                                              EndRetry(*behind, item, failure);
                                              go_on();
                                            },
                                        .after = go_on});
      } else {
        EndRetry(*batch, std::move(item), result.error());
      }
      (*process)(index + 1);
    };
    const std::shared_ptr<IDirectMessageClient> chat = direct_chat_ ? direct_chat_() : nullptr;
    if (!peer_key.empty() && chat && chat->IsPeerReachable(peer_key)) {
      const RelayEnvelope envelope = item.envelope;
      SendDirect(
          chat, peer_key, envelope,
          [this, process, index, item = std::move(item),
           try_relay = std::move(try_relay)](DirectSendRoe direct) mutable {
            AppRuntime::PostWorkerNormal([this, process, index, item = std::move(item),
                                          try_relay = std::move(try_relay), direct = std::move(direct)]() mutable {
              if (direct) {
                Finish(DeliveryOutcome{.thread_id = item.thread_id,
                                       .message_id = item.message_id,
                                       .ok = true,
                                       .transport = MessageTransport::Direct,
                                       .group_member = item.group_member,
                                       .copy_device = item.copy_device});
                (*process)(index + 1);
                return;
              }
              try_relay(std::move(item));
            });
          });
      return;
    }
    try_relay(std::move(item));
  };
  (*process)(0);
}

} // namespace pp::delivery
