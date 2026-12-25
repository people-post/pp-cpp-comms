#pragma once

#include "common/Lifetime.h"
#include "common/Module.h"
#include "conversation/GroupMissedMemory.h"
#include "conversation/types/IGroupMissedStore.h"
#include "conversation/types/IGroupRosterStore.h"
#include "conversation/types/IThreadStore.h"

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

/**
 * A group's late mail to one member, everyone's together: a quarter of what a relay keeps for an account (pp-specs
 * contracts/relay/NODE_RELAY_RECORDS.md), so most of it stays for other mail. In a full group each sender's part still
 * holds a short message beside the largest card. It is counted for each group: someone in several gets as much of each.
 */
inline constexpr size_t kMaxLateBytesToMember = 4 * 1024 * 1024;
inline constexpr size_t kMaxLateRecordsToMember = 250;
/** What messages take on a relay. */
struct LateTakes {
  size_t bytes = 0;
  size_t records = 0;
  LateTakes operator+(const LateTakes& other) const { return {bytes + other.bytes, records + other.records}; }
  bool Within(const LateTakes& most) const { return bytes <= most.bytes && records <= most.records; }
};
/** Handed over at a time to one member; the next when those have ended. */
inline constexpr size_t kLateAtOnce = 10;
/** This device's part of it in a group of `members` (the recipient and we are among them). */
LateTakes LateShare(size_t members);

/**
 * Our messages in a group that a member did not get, as we had no key of theirs: which they are is kept
 * (IGroupMissedStore), and they go to that member once a card of theirs is known — the same message id and time, sealed
 * anew, waking nobody. Text, pictures, files, contact cards and a transaction's line in the chat go; reactions, edits,
 * deletions and what an app acts on (System: payment offers and claims, the group's events) do not. The newest
 * go: as many as this device's share holds (LateShare), at most kMaxMissedCopies.
 *
 * Our card is most of what a late copy takes, and a device drops a message whose sender's card it has not. So the first
 * goes alone, with the card, and the others go without once it is out: a mailbox is read in its order. That holds in
 * one mailbox only: one that no relay with the card took whole goes again, with the card.
 *
 * A row goes when the member has the message, when the relay refuses it for good, when the message is gone, failed or no
 * longer the chat's, when the member or the group is, or after kMissedCopyKeptMs. A mailbox that is full, or a relay
 * out of reach, ends the outbox's tries but not the row: the rows go again at the next start, or once another message
 * has reached that member. One that stays full that long loses them by the days alone.
 *
 * Thread-safe. Sending runs on a worker.
 */
class LateCopies : public Module {
public:
  /** One message to one member. */
  struct Late {
    Thread thread;
    ThreadMessage message;
    GroupRosterMember member;
    /** Our card rides. */
    bool with_card = true;
  };
  struct Ports {
    /** A card of the account is kept (no lookup). */
    std::function<bool(const std::string& account_id)> known;
    /** Hands `late`'s copies for every device of its member to the outbox: how many sends that made. */
    std::function<Roe<size_t>(const Late& late)> send;
    /** About what those copies take on a relay. */
    std::function<LateTakes(const Late& late)> takes;
    /** Runs `job` on a worker. */
    std::function<void(std::function<void()> job)> post;
    std::function<int64_t()> now_ms;
  };
  /** What became of one send of a late copy. */
  enum class End {
    /** Failed, and the outbox tries it again: not ended. */
    Trying,
    Out,
    /** Out over a link to the device, no relay between. */
    OutDirect,
    /** The relay takes these bytes at no time. */
    Refused,
    /** Not now: tried as often as the outbox does, or never on its way. */
    NotNow,
  };

  /** `kept`: where the rows are, null: in memory until this goes. The stores must outlive this. */
  LateCopies(IGroupMissedStore* kept, IGroupRosterStore& roster, const IThreadStore& threads, Ports ports);
  ~LateCopies();

  /** The start: the rows of an earlier run whose member has a card now go. Once; a relay is there. */
  void Start();
  /** `member` got no copy of `message`, for want of a key: kept before anyone is told of it. */
  void Missed(const std::string& group_id, const std::string& member, const ThreadMessage& message);
  /** Whether something waits for `account_id` (cheap: no store is read). */
  bool WaitsFor(const std::string& account_id) const;
  /** A card changed what we know of the account: GoTo, later. For the kept cards' lock (WatchedPeerCards). */
  void CardChanged(const std::string& account_id) {
    Post([this, account_id]() { GoTo(account_id); });
  }
  /** A message reached the account: what waits for it goes, if a card of it is kept. */
  void GoTo(const std::string& account_id);
  /**
   * One send of a group message to `member` ended (or was tried). True when it was a late copy: its member was reported
   * missed when the message was sent, so a failure is not told again.
   */
  bool Ended(const std::string& group_id, const std::string& member, const std::string& message_id, End end);
  /** The relay `relay_key` took one send of `message_id` to `member`: told before that send ends. */
  void Accepted(const std::string& member, const std::string& message_id, const std::string& relay_key);
  /** The roster lost `member`, or (empty) the group ended. */
  void Gone(const std::string& group_id, const std::string& member);
  /** The message was deleted, or its send called off: its sends end without a word. */
  void Cancelled(const std::string& message_id);
  /** The chat's sends were dropped: they end without a word. */
  void ThreadDropped(const std::string& thread_id);
  /** Nothing of this runs any more once it returns. */
  void Stop() { lifetime_.InvalidateAndWait(); }

private:
  using Key = std::tuple<std::string, std::string, std::string>; // the member, the group, the message
  struct Flight {
    GroupMissedCopy row;
    std::string thread_id;
    bool with_card = false;
    LateTakes takes;
    std::optional<size_t> sends; // not known until `send` has answered
    size_t ended = 0;
    /** How many of the sends each relay took (kDirect: that went over a link). */
    std::map<std::string, size_t> taken_by;
    bool refused = false;
    bool not_now = false;
  };
  struct Run {
    std::map<Key, Flight> flying;
    bool handing_over = true;
    bool stopped = false; // not now: the rest waits for the next start or the next message that reaches them
    bool again = false;   // asked for while it ran
    /** Where one that carried our card is, whole: the next go without it. */
    std::set<std::string> card_at;
    /** One without the card went to none of those: once this portion is over, the card goes again. */
    bool card_lost = false;
  };
  static constexpr char kDirect[] = "direct";

  static Key KeyOf(const GroupMissedCopy& row) { return {row.member_identity, row.group_id, row.message_id}; }
  void Post(std::function<void()> job);
  void HandOver(const std::string& member);
  struct Sendable {
    GroupMissedCopy row;
    Late late;
  };
  /** The member's next to go, oldest first; what may go no more is forgotten. */
  std::vector<Sendable> Batch(const std::string& member);
  /** Of `rows`, one group's oldest first, those that go; the rest are forgotten. None while the group is checked. */
  std::vector<Sendable> OfGroupLocked(const std::string& member, const std::vector<GroupMissedCopy>& rows,
                                      bool card_shown);
  /** `flight` has ended: whether its row goes. */
  bool OverLocked(Run& run, const Flight& flight);
  void CutFlights(const std::function<bool(const Flight& flight)>& cut);
  /** After a flight of `member` changed: forgets what is over, and goes on once none is left. */
  void SettleLocked(const std::string& member);
  void RefreshWaitingLocked(const std::string& member);

  GroupMissedMemory memory_;
  IGroupMissedStore& rows_;
  IGroupRosterStore& roster_;
  const IThreadStore& threads_;
  Ports ports_;
  /** The runs, and every write of the rows with what follows from it. */
  std::mutex mutex_;
  std::map<std::string, Run> runs_;
  /** What went out late since this started, by member and group: LateShare counts it. */
  std::map<std::pair<std::string, std::string>, LateTakes> spent_;
  /** The members with rows. Its own lock, taken last and never held across a store: WaitsFor waits for nothing. */
  mutable std::mutex waiting_mutex_;
  std::set<std::string> waiting_;
  pp::Lifetime lifetime_;
};

} // namespace pp::messaging
