#pragma once

#include "delivery/RelayClients.h"
#include "core/net/RelayInboxCursor.h"
#include "common/Lifetime.h"
#include "common/Module.h"
#include "delivery/types/RelayEnvelope.h"

#include <atomic>
#include <deque>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {

/** One of our relay inboxes: the relay's origin and its client. */
struct RelayInbox {
  std::string origin;
  std::shared_ptr<IRelayClient> client;
};

/**
 * Polls every relay inbox of ours: the preferred relay at every sync (the app's pace, BackgroundSyncScheduler), the
 * others at every kOtherRelaysEverySyncs-th — and all of them on a forced sync (a push or a wake: any relay may hold
 * the mail that woke us). Another relay is polled only once we are registered there. Each inbox keeps its own cursor
 * (persisted, RelayInboxCursors, by relay: a relay made preferred keeps its cursor, one no longer ours loses it) and
 * one poll at a time; a batch is handed to `take` on the ingest lane, then acked on the relay it came from. The next poll
 * does not wait for that, but the file does, and then the ack: they say what is taken in with every batch before it, so
 * a device stopped midway reads the rest again when it starts (what it had is dropped as seen). A message
 * that arrives through two relays is taken twice: the receive pipeline drops the second by its id. A cursor counts in
 * one mailbox: the registration we held there (Ports::mailbox, kept beside the cursor). A fresh registration is a new
 * mailbox numbered from the start, so a cursor kept for another one, or while it was not known, is dropped and that
 * inbox is read from its start (what was taken already is dropped as seen); cursors from a file that noted no mailbox
 * at all (an older app's) are read again once, in two phases per relay (RelayInboxReread): first on from the kept
 * cursor exactly as before, until an empty page; then from the inbox's start, skipping what the relay stored before the
 * file's last write (kRereadFloorSlackMs), until an empty page. A relay that refuses the poll for good
 * (IsPermanentRelayRefusal: `426 client_upgrade_required`, `400 relay_upgrade_required` / `unsupported_sign_version`,
 * `401 wrong_audience`) is not polled again, forced or not, for kRefusedFirstMs, doubling to kRefusedMaxMs while it
 * keeps refusing; an answer ends the back-off. Thread-safe; the polls' HTTP runs on the `poll` lane. Its tear-down
 * waits for the steps around a poll under way, never for the poll's request (it may wait out a timeout): that poll's
 * answer, and every task it posted that has not run, then do nothing.
 */
class RelayInboxCoordinator : public Module {
public:
  static constexpr int kOtherRelaysEverySyncs = 4;
  /** After a permanent refusal: the first wait before that relay is polled again, and the longest. */
  static constexpr int64_t kRefusedFirstMs = 60 * 1000;
  static constexpr int64_t kRefusedMaxMs = 30 * 60 * 1000;
  /**
   * Phase 2 of an older app's file's re-read skips the records the relay stored before the file's last write less this
   * (clock skew between this device and the relay).
   */
  static constexpr int64_t kRereadFloorSlackMs = 10 * 60 * 1000;
  /** Phase 2 skips the records phase 1 took, by message id: at most this many noted per relay (in memory only). */
  static constexpr size_t kRereadTakenMax = 4096;
  /** What a read of an inbox from its start brings is got at one time for this long at most (NoteReceived). */
  static constexpr int64_t kReadFromStartMs = 10 * 60 * 1000;

  using Post = std::function<void(std::function<void()>)>;

  /** A poll's messages, as one relay gave them. */
  struct Batch {
    std::string origin;
    bool preferred = false;
    std::vector<RelayEnvelope> messages;
  };

  struct Ports {
    /** Where a poll runs (blocking HTTP): the background worker. */
    Post poll;
    /** Where a batch is taken in: the critical worker. */
    Post ingest;
    /** Where an ack runs (HTTP): the normal worker. */
    Post ack;
    /** Takes a batch in for `account_id` (the receive pipeline), on the ingest lane. */
    std::function<void(const Batch& batch, const std::string& account_id)> take;
    /** A poll's outcome (null: it answered), on the poll lane. */
    std::function<void(const std::string& origin, bool preferred, const Error* failure)> polled;
    /** Whether another relay may be polled now (we are registered there); none: always. */
    std::function<bool(const std::string& origin)> ready;
    /** Monotonic ms (the refusal back-off); none: the steady clock. */
    std::function<int64_t()> now_ms;
    /** Our wall clock (Unix ms: when a batch was got); none: the system's. */
    std::function<int64_t()> wall_ms;
    /**
     * The registration we hold at that relay now (its `registration_id`: new for a fresh registration — a new mailbox
     * —, the same across renewals); empty: unknown, the cursor kept is used. None: always unknown.
     */
    std::function<std::string(const std::string& origin, bool preferred)> mailbox;
    /** When the cursor file in `profile_data_dir` was last written (Unix ms); none: RelayInboxCursorFileWrittenMs. */
    std::function<std::optional<int64_t>(const std::string& profile_data_dir)> cursors_written_ms;
  };

  explicit RelayInboxCoordinator(Ports ports);
  ~RelayInboxCoordinator() override;

  /**
   * Ours, preferred first; `profile_data_dir` keeps the cursors (empty: in memory only). An inbox whose relay, client
   * and place did not change is kept (a poll under way there goes on, its cursor kept); another's poll under way ends.
   * The cursor of a relay no longer listed is dropped (from the file too, once an account's cursors were read: written
   * on the ack lane, not the caller's thread).
   */
  void SetInboxes(std::vector<RelayInbox> inboxes, std::string profile_data_dir);
  /** A sync (scheduled, or `force`d by a wake) for `account_id`. */
  void Sync(bool force, const std::string& account_id);
  /** Ours, preferred first. */
  std::vector<RelayInbox> Inboxes() const;

private:
  struct Inbox {
    RelayInbox relay;
    bool preferred = false;
    std::atomic<bool> pending{false};
    std::atomic<bool> again{false};
    /** A permanent refusal's back-off: not polled before refused_until_ms; 0: none. Guarded by mutex_. */
    int64_t refused_until_ms = 0;
    int64_t refused_backoff_ms = 0;
  };

  /**
   * The polls of `inbox` for `account_id`, on the poll lane: each reads its cursor, asks the relay (`this` not reached
   * while it waits), then takes the answer, as long as this coordinator lasts.
   */
  std::function<void()> PollTask(const std::shared_ptr<Inbox>& inbox, const std::string& account_id);
  int64_t NowMs() const;
  /** `inbox` waits out a permanent refusal's back-off at `now_ms`. */
  bool BackingOff(const Inbox& inbox, int64_t now_ms) const;
  /** A poll of `inbox` was refused for good (true) or answered (false): its back-off grows or ends. */
  void NoteRefusal(Inbox& inbox, bool permanent);
  /** The cursor a poll of `inbox` reads from now. */
  std::string PollCursor(const Inbox& inbox, const std::string& account_id);
  /** A poll of `inbox` from the cursor `asked` answered `poll`: whether `inbox` polls again (when asked to) now. */
  bool TakePoll(const std::shared_ptr<Inbox>& inbox, const std::string& account_id, const std::string& asked,
                Roe<RelayPollResult>& poll);
  /** The cursor kept for `inbox`; none when it was kept for another `mailbox` than this one (dropped then). */
  std::string CursorOf(const Inbox& inbox, const std::string& account_id, const std::string& mailbox);
  /** The batch up to `cursor` was read: the next poll goes on from there. Its number for TakenIn; none: not ours. */
  std::optional<uint64_t> KeepCursor(const Inbox& inbox, const std::string& account_id, const std::string& cursor);
  /** That batch is taken in: writes the file as far as every batch before is too. The cursor to ack, when one is. */
  std::optional<std::string> TakenIn(const std::string& relay, uint64_t batch);
  /**
   * An older app's file's re-read at `inbox`, after a poll answered `messages` and `next_cursor`: phase 1 takes them all
   * and, once the inbox is read through (an empty page with no cursor), moves to phase 2 (the cursor dropped: true, the
   * page's cursor is not kept); phase 2 takes those stored since its floor and, read through, ends. None under way:
   * nothing changes (false).
   */
  bool ApplyReread(const Inbox& inbox, std::vector<RelayEnvelope>& messages, const std::string& next_cursor);
  /**
   * Notes on the messages of `poll`, which `inbox` answered from the cursor `asked`, when this device got them
   * (RelayEnvelope::received_at_ms): now, or for what one read from the start brings, that read's start. Reads from the
   * start at several relays that overlap are one. One begins only with a poll we send without a cursor, and ends at the
   * relay's first empty page (no record, and no cursor further on), or kReadFromStartMs after it began by our steady
   * clock, whatever the relay answers. After a restart midway the rest is got as it comes.
   */
  void NoteReceived(const Inbox& inbox, const std::string& asked, RelayPollResult& poll);
  /** Phase 2's floor for an older app's file last written at `written_ms`; none when that time cannot be trusted. */
  static std::optional<int64_t> RereadFloor(std::optional<int64_t> written_ms);
  void LoadCursorsLocked(const std::string& account_id);
  /** How far an inbox is read, and in which mailbox. */
  struct Place {
    std::string cursor;
    std::string mailbox;
    std::optional<RelayInboxReread> reread;
  };
  Place PlaceLocked(const std::string& relay) const;
  /** The file's places, just read. */
  void KeepLoadedLocked();
  /** `relay`'s place changed other than by a batch: the file has it once the batches read before are taken in. */
  void KeepPlaceLocked(const std::string& relay);
  /** Drops what is kept of relays not listed and writes the file (cursors read for an account). */
  void SaveCursorsLocked();
  /** SaveCursorsLocked on the ack lane (called without the lock; the task takes it). */
  void SaveCursorsSoon();
  /** The inbox kept for `relay` at that place (same origin, client and role); none: it changed. */
  std::shared_ptr<Inbox> KeptLocked(const RelayInbox& relay, bool preferred) const;

  Ports ports_;
  mutable std::mutex mutex_;
  std::vector<std::shared_ptr<Inbox>> inboxes_;
  std::string profile_data_dir_;
  std::string cursors_account_;
  /** The cursors read, by relay (RelayOriginKey). */
  std::map<std::string, std::string> cursors_;
  /** The mailbox each relay's cursor counts in (the registration id), by relay (RelayOriginKey). */
  std::map<std::string, std::string> mailboxes_;
  /** The relays (RelayOriginKey) whose inbox is being read from its start, and when the first of those reads began. */
  std::set<std::string> reading_from_start_;
  int64_t read_from_start_ms_ = 0;
  int64_t read_from_start_steady_ms_ = 0;
  /** An older app's file's re-reads under way, by relay (RelayOriginKey). */
  std::map<std::string, RelayInboxReread> rereads_;
  /** The message ids phase 1 of a re-read took, by relay (RelayOriginKey); lost on a restart (duplicates only). */
  std::map<std::string, std::unordered_set<std::string>> phase1_taken_;
  /** A batch read and maybe not taken in yet. */
  struct Read {
    uint64_t batch = 0;
    bool taken = false;
    /** Where the inbox is read once this batch and all before it are taken in. */
    Place place;
    std::string cursor;
    std::string mailbox;
  };
  /** Per relay (RelayOriginKey), in the order read, from the first not taken in. */
  std::map<std::string, std::deque<Read>> read_;
  /** What the file has: each relay's place with nothing before it left to take in. */
  std::map<std::string, Place> stored_;
  uint64_t batches_ = 0;
  uint64_t syncs_ = 0;
  /** What the lanes run for this coordinator (last: gone first, its tear-down waits for them). */
  pp::Lifetime lifetime_;
};

} // namespace pp::delivery
