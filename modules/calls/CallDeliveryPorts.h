#pragma once

#include "calls/CallControl.h"
#include "core/crypto/CryptoTypes.h"
#include "common/Error.h"

#include <functional>
#include <string>
#include <utility>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls {

/** One recipient's message in a send to many: each is sealed for its own pair. */
struct CallControlSend {
  std::string peer_identity;
  CallControl control;
  /** A call invite: it wakes the peer as an incoming call does. */
  bool urgent = false;
};

/** How one recipient's went: queued, or why not. */
struct CallControlSent {
  std::string peer_identity;
  Roe<void> queued;
};
using CallControlsSent = std::function<void(std::vector<CallControlSent> results)>;

/** What calls ask of whoever delivers their messages (`calls_binding` answers with delivery's). */
struct CallDeliveryPorts {
  /**
   * Call signaling to a peer on the control lane (no thread, never a transcript row; a copy per device of the peer's).
   * `urgent`: a call invite — the relay wakes the peer as for an incoming call.
   */
  std::function<pp::Roe<void>(const std::string& peer_identity, const CallControl& control, bool urgent)> send_control;
  /**
   * Call signaling to many peers at once (V058 2): each resolved and sealed for its pair off the calls loop, in
   * parallel; `done` (optional, any thread) gets one result each.
   */
  std::function<void(std::vector<CallControlSend> sends, CallControlsSent done)> send_control_to_many;
  /**
   * A control notice to our own account's other devices (a call answered here stops ringing there); nothing when this
   * device is the account's only one. Unset: not told.
   */
  std::function<pp::Roe<void>(const CallControl& control)> notify_own_devices;
  /**
   * The people of a call we answered or are in: they get our relay grant, so their signaling to us is a contact's on
   * our relay, not a stranger's held to its small quota. Any thread; returns at once. Unset: none.
   */
  std::function<void(std::vector<std::string> accounts)> grant_call_peers;
  std::function<void(bool force)> sync_inbox_from_wake;
  /** A group call rang here and ended with the user neither answering nor declining: the thread's unread + notice. Unset: none. */
  std::function<void(const std::string& thread_id, bool video)> note_missed_group_call;
  /**
   * After the last local call ends — flush inbox + TailSync that were deferred while
   * HasActiveLocalCall. No-op while another call is still ActiveLocalCall.
   */
  std::function<void()> catch_up_after_call;

  bool IsBound() const {
    return static_cast<bool>(send_control) && static_cast<bool>(send_control_to_many) &&
           static_cast<bool>(sync_inbox_from_wake);
  }
};

/** What calls give whoever delivers their messages, while bound. Any thread. */
struct CallInbound {
  /** Takes one that came: hands it to the calls' owner and returns at once. A `CallSummary` is a chat's line, never given here. */
  std::function<void(InboundCallControl received)> receive;
  /** A call goes on here: what a call would suffer from waits (key rotation, background history). */
  std::function<bool()> has_active_local_call;
};

/**
 * Where calls bind and unbind what they give (`calls_binding` binds it as delivery's family of call control). One call stack
 * at a time: a host builds the next one after this one's is unbound (`unbind` takes away whatever is bound). A copy of what
 * was bound may still be used after `unbind`, and after the stack: it says no call goes on, and what it is given goes nowhere.
 */
struct CallInboundPort {
  std::function<void(CallInbound inbound)> bind;
  std::function<void()> unbind;
};

/**
 * A send to many made of `send_control`, one send after another on the caller's thread, `done` inline: for a
 * host without a control lane of its own (the call probe, tests).
 */
inline auto ControlSendsOneByOne(
    std::function<pp::Roe<void>(const std::string& peer_identity, const CallControl& control, bool urgent)>
        send_control) {
  return [send_control = std::move(send_control)](std::vector<CallControlSend> sends, CallControlsSent done) {
    std::vector<CallControlSent> results;
    results.reserve(sends.size());
    for (const CallControlSend& send : sends) {
      results.push_back(CallControlSent{.peer_identity = send.peer_identity,
                                        .queued = send_control(send.peer_identity, send.control, send.urgent)});
    }
    if (done) {
      done(std::move(results));
    }
  };
}

} // namespace pp::calls
