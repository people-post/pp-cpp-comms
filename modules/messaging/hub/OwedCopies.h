#pragma once

#include "common/Lifetime.h"
#include "common/Module.h"
#include "conversation/OwedCopyMemory.h"
#include "conversation/types/IOwedCopyStore.h"
#include "conversation/types/IThreadStore.h"
#include "core/people/AccountCard.h"

#include <cstddef>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>
#include "messaging/types/Names.h"

namespace pp::messaging {

/** Handed over at a time to one account; the next when those have ended. */
inline constexpr size_t kOwedAtOnce = 10;

/**
 * Our messages that went out while a device of the recipient's did not get its copy: no relay knew the recipient, and no
 * link to that device was up (DeliveryOutcome::unreached_devices). Which they are is kept (IOwedCopyStore), and the copy
 * goes to that device later: the same message id and time, sealed anew, waking nobody. The row in the chat is delivered
 * and stays so.
 *
 * When: over a link to the device that is up when the inbox is synced (LinksUp); and by relay, to every device owed
 * one, once a relay took a message of ours for the account (RelayTook), which says it has a mailbox again — with the
 * account's grant alone: of a stranger a relay takes few, and those are for what the person writes. It opens no link of
 * its own. A link that goes down between the look and the send may be dialled by that send; an ordinary open
 * still passes the address gate, so the cost is a dial, not a disclosure.
 *
 * One rule says what goes, judged when it goes: an owed copy goes only where the same message, sent now, would still go
 * to that device. So the device is on the kept card of its account, the chat may be sent to from this device, a group
 * has the account as a member, and the message is there, went out, and is one that is sent again as itself
 * (StoredResendAllowed). There is no check of its own beside that, of trust neither: were sends to someone stopped, what
 * they are owed would stop with them, in the same place (Ports::may_send). A row that can go no more is forgotten then;
 * one that only cannot go now stays.
 *
 * The recipient's devices only: our own have the sent copies and the history. Beside LateCopies, which is for a group's
 * member of whom no card was known, and counts per member.
 *
 * Of a group's chats and the public 1:1 chat with an account. A private 1:1 chat (ThreadChannel::E2e) is sealed to the
 * account, not to its devices, so no device of it is ever named; nothing would be kept of one.
 *
 * Every copy handed over ends by Ended, one whose send was called off too (DeliveryRequest::once). Until then the
 * account's run goes on, and the next waits for it.
 *
 * Bounds: kMaxOwedToDevice, kMaxOwedCopies, kOwedCopyKeptMs. Thread-safe. Sending runs on a worker.
 *
 * Locks: `mutex_` is held across the rows' store and, in Batch, across the threads' store and the ports `linked`,
 * `may_send` and `now_ms`. Those read (the links' table, the roster, the chat's key scope, the billing and the identity)
 * under their own locks, and nothing that holds one of those calls in here. `post` only queues.
 * `devices`, `grant_held` and `send` are called without it.
 */
class OwedCopies : public Module {
public:
  /** One message to one device. */
  struct Owed {
    Thread thread;
    ThreadMessage message;
    std::string account_id;
    AccountCardDevice device;
  };
  enum class Way {
    /** Over the device's link, which is up. */
    Link,
    /** By relay; over the link where one is up. */
    Relay,
  };
  /** Whether a message to `account_id` in a chat goes now. */
  enum class May {
    Go,
    NotNow,
    Never,
  };
  struct Ports {
    /** The account's devices on its kept card (no lookup); none: not known now. */
    std::function<std::vector<AccountCardDevice>(const std::string& account_id)> devices;
    std::function<bool(const std::string& device)> linked;
    std::function<May(const Thread& thread, const std::string& account_id)> may_send;
    /** Whether a relay takes what we send the account as a contact's: we hold its grant. */
    std::function<bool(const std::string& account_id)> grant_held;
    /** Hands the copy to the outbox, for one attempt; its end always comes, by Ended. */
    std::function<Roe<void>(const Owed& owed, Way way)> send;
    /** Runs `job` on a worker. */
    std::function<void(std::function<void()> job)> post;
    std::function<int64_t()> now_ms;
  };
  enum class End {
    Took,
    /** The relay takes these bytes at no time. */
    Refused,
    NotNow,
  };

  /** `kept`: where the rows are, null: in memory until this goes. The stores must outlive this. */
  OwedCopies(IOwedCopyStore* kept, const IThreadStore& threads, Ports ports);
  ~OwedCopies();

  /** `message_id`, sent to `account_id` in `thread`, did not reach these `devices`. Nothing is kept of one that failed. */
  void Unreached(const Thread& thread, const std::string& account_id, const std::string& message_id,
                 const std::vector<std::string>& devices);
  /**
   * The inbox is synced: what is owed to devices we have a link to goes over it. The first time also reads whom an
   * earlier run left rows for.
   */
  void LinksUp();
  /** A relay took a message of ours for `account_id`: what its devices are owed goes. */
  void RelayTook(const std::string& account_id) { GoTo(account_id, Way::Relay); }
  /** Whether any row is kept (cheap: no store is read). */
  bool Any() const;
  /** The copy of `message_id` handed over for `device` (Ports::send) ended. */
  void Ended(const std::string& device, const std::string& message_id, End end);
  /** Another send of the message reached that device (it asked for it): it is owed no more. */
  void Reached(const std::string& account_id, const std::string& device, const std::string& message_id);
  /** Nothing of this runs any more once it returns. */
  void Stop() { lifetime_.InvalidateAndWait(); }

private:
  using Key = std::pair<std::string, std::string>; // the device, the message
  struct Run {
    Way way = Way::Link;
    std::map<Key, OwedCopy> flying;
    bool handing_over = true;
    bool stopped = false;     // the rest waits for the next occasion
    std::optional<Way> again; // asked for while it ran
  };
  /** One chat of a batch: none when its rows wait. */
  struct Chat {
    May may = May::NotNow;
    Thread thread;
  };

  /** The accounts an earlier run left rows for, once. */
  void ReadWaiting();
  void GoTo(const std::string& account_id, Way way);
  void HandOver(const std::string& account_id, Way way);
  /** The account's next to go, oldest first; what may go no more is forgotten. */
  std::vector<std::pair<OwedCopy, Owed>> Batch(const std::string& account_id, Way way);
  Chat ChatOf(const OwedCopy& row) const;
  /** After a flight of the account changed: goes on, or ends the run, once none is left. */
  void SettleLocked(const std::string& account_id);
  void RefreshWaitingLocked(const std::string& account_id);

  OwedCopyMemory memory_;
  IOwedCopyStore& rows_;
  const IThreadStore& threads_;
  Ports ports_;
  /** The runs, and every write of the rows with what follows from it. */
  std::mutex mutex_;
  std::map<std::string, Run> runs_;
  bool waiting_read_ = false;
  /** The accounts with rows. Its own lock, taken last and never held across a store. */
  mutable std::mutex waiting_mutex_;
  std::set<std::string> waiting_;
  pp::Lifetime lifetime_;
};

} // namespace pp::messaging
