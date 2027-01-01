#include "delivery/RelayInboxCoordinator.h"

#include "common/Diag.h"
#include "common/Utilities.h"
#include "delivery/types/MessagingLimits.h"
#include "core/net/RelayAudience.h"
#include "core/net/certificate/RelayOrigins.h"

#include <algorithm>
#include <chrono>
#include <utility>
#include "delivery/types/Names.h"
#include "delivery/OurNodeRelays.h"

namespace pp::delivery {

RelayInboxCoordinator::RelayInboxCoordinator(Ports ports) : ports_(std::move(ports)) {
  redirectLogger("RelayInboxCoordinator");
}

RelayInboxCoordinator::~RelayInboxCoordinator() {
  lifetime_.InvalidateAndWait(); // before the members those steps read go
}

std::shared_ptr<RelayInboxCoordinator::Inbox> RelayInboxCoordinator::KeptLocked(const RelayInbox& relay,
                                                                                const bool preferred) const {
  const auto kept = std::find_if(inboxes_.begin(), inboxes_.end(), [&](const std::shared_ptr<Inbox>& inbox) {
    return inbox->relay.client == relay.client && inbox->preferred == preferred &&
           RelayOriginKey(inbox->relay.origin) == RelayOriginKey(relay.origin);
  });
  return kept == inboxes_.end() ? nullptr : *kept;
}

void RelayInboxCoordinator::SetInboxes(std::vector<RelayInbox> inboxes, std::string profile_data_dir) {
  bool save = false;
  {
    std::lock_guard lock(mutex_);
    std::vector<std::shared_ptr<Inbox>> next;
    for (RelayInbox& relay : inboxes) {
      if (!relay.client) {
        continue;
      }
      if (auto kept = KeptLocked(relay, next.empty())) {
        next.push_back(std::move(kept)); // unchanged: a poll under way keeps its cursor and its follow-up
        continue;
      }
      auto inbox = std::make_shared<Inbox>();
      inbox->preferred = next.empty();
      inbox->relay = std::move(relay);
      next.push_back(std::move(inbox));
    }
    for (const auto& old : inboxes_) {
      if (std::find(next.begin(), next.end(), old) == next.end()) {
        old->again = false; // a poll under way polls once more at most, into its own (old) inbox
      }
    }
    const bool changed = next != inboxes_;
    inboxes_ = std::move(next);
    if (!cursors_account_.empty() && profile_data_dir_ == profile_data_dir) {
      save = changed; // a relay no longer ours keeps no cursor; the one made preferred keeps its own
    } else {
      profile_data_dir_ = std::move(profile_data_dir);
      cursors_account_.clear(); // read again for the next sync
      cursors_.clear();
      mailboxes_.clear();
      rereads_.clear();
      phase1_taken_.clear();
      reading_from_start_.clear();
      read_.clear();
      stored_.clear();
    }
  }
  if (save) {
    SaveCursorsSoon();
  }
}

int64_t RelayInboxCoordinator::NowMs() const {
  if (ports_.now_ms) {
    return ports_.now_ms();
  }
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

bool RelayInboxCoordinator::BackingOff(const Inbox& inbox, const int64_t now_ms) const {
  std::lock_guard lock(mutex_);
  return inbox.refused_until_ms > 0 && now_ms < inbox.refused_until_ms;
}

void RelayInboxCoordinator::NoteRefusal(Inbox& inbox, const bool permanent) {
  std::lock_guard lock(mutex_);
  if (!permanent) {
    inbox.refused_until_ms = 0;
    inbox.refused_backoff_ms = 0;
    return;
  }
  inbox.refused_backoff_ms =
      inbox.refused_backoff_ms == 0 ? kRefusedFirstMs : std::min(inbox.refused_backoff_ms * 2, kRefusedMaxMs);
  inbox.refused_until_ms = NowMs() + inbox.refused_backoff_ms;
}

std::vector<RelayInbox> RelayInboxCoordinator::Inboxes() const {
  std::lock_guard lock(mutex_);
  std::vector<RelayInbox> out;
  for (const auto& inbox : inboxes_) {
    out.push_back(inbox->relay);
  }
  return out;
}

void RelayInboxCoordinator::Sync(const bool force, const std::string& account_id) {
  if (account_id.empty()) {
    return;
  }
  std::vector<std::shared_ptr<Inbox>> due;
  {
    std::lock_guard lock(mutex_);
    const bool others = force || ++syncs_ % kOtherRelaysEverySyncs == 0;
    for (const auto& inbox : inboxes_) {
      if (inbox->preferred || others) {
        due.push_back(inbox);
      }
    }
  }
  const int64_t now = NowMs();
  for (const auto& inbox : due) {
    if (!inbox->preferred && ports_.ready && !ports_.ready(inbox->relay.origin)) {
      continue; // not registered there yet: it would refuse the poll
    }
    if (BackingOff(*inbox, now)) {
      continue; // it refused us for good a moment ago: asking every 2 s changes nothing
    }
    // Always mark a poll asked for: one in flight polls once more after it (a call's key may land meanwhile).
    inbox->again.store(true);
    if (ports_.poll) {
      ports_.poll(PollTask(inbox, account_id));
    }
  }
}

std::function<void()> RelayInboxCoordinator::PollTask(const std::shared_ptr<Inbox>& inbox,
                                                      const std::string& account_id) {
  // Bound: run only while this coordinator lasts, and its tear-down waits for one under way. The request between them
  // is not, so a tear-down never waits out a poll's timeout.
  auto cursor_of = lifetime_.Bind([this](const Inbox& polled, const std::string& account,
                                         std::optional<std::string>& cursor) { cursor = PollCursor(polled, account); });
  auto take = lifetime_.Bind([this](const std::shared_ptr<Inbox>& polled, const std::string& account,
                                    const std::string& asked, Roe<RelayPollResult>& poll,
                                    bool& again) { again = TakePoll(polled, account, asked, poll); });
  return [inbox, account_id, cursor_of = std::move(cursor_of), take = std::move(take)]() {
    bool expected = false;
    if (!inbox->pending.compare_exchange_strong(expected, true)) {
      return; // the one running sees `again`
    }
    struct PendingGuard {
      std::atomic<bool>& pending;
      ~PendingGuard() { pending = false; }
    } guard{inbox->pending};
    while (inbox->again.exchange(false)) {
      std::optional<std::string> cursor;
      cursor_of(*inbox, account_id, cursor);
      if (!cursor) {
        return; // the coordinator is gone
      }
      auto poll = inbox->relay.client->PollInbox(account_id, *cursor);
      bool again = false; // stays false when the coordinator went meanwhile
      take(inbox, account_id, *cursor, poll, again);
      if (!again) {
        return; // another relay that failed, or one refusing us for good, waits for its next turn
      }
    }
  };
}

std::string RelayInboxCoordinator::PollCursor(const Inbox& inbox, const std::string& account_id) {
  const std::string mailbox = ports_.mailbox ? ports_.mailbox(inbox.relay.origin, inbox.preferred) : std::string();
  return CursorOf(inbox, account_id, mailbox);
}

void RelayInboxCoordinator::NoteReceived(const Inbox& inbox, const std::string& asked, RelayPollResult& poll) {
  const int64_t now = ports_.wall_ms ? ports_.wall_ms() : util::NowUnixMs();
  const int64_t steady = NowMs();
  int64_t got = now;
  {
    std::lock_guard lock(mutex_);
    const std::string relay = RelayOriginKey(inbox.relay.origin);
    if (steady - read_from_start_steady_ms_ >= kReadFromStartMs) {
      reading_from_start_.clear();
    }
    if (poll.messages.empty() && (poll.next_cursor.empty() || poll.next_cursor == asked)) {
      reading_from_start_.erase(relay);
      return;
    }
    if (asked.empty()) {
      if (reading_from_start_.empty()) {
        read_from_start_ms_ = now;
        read_from_start_steady_ms_ = steady;
      }
      reading_from_start_.insert(relay);
    }
    if (reading_from_start_.contains(relay)) {
      got = std::min(now, read_from_start_ms_);
    }
  }
  for (RelayEnvelope& envelope : poll.messages) {
    envelope.received_at_ms = got;
  }
}

bool RelayInboxCoordinator::TakePoll(const std::shared_ptr<Inbox>& inbox, const std::string& account_id,
                                     const std::string& asked, Roe<RelayPollResult>& poll) {
  NoteRefusal(*inbox, !poll && IsPermanentRelayRefusal(poll.error()));
  if (!poll) {
    log().warning << "PollInbox failed relay=" << pp::delivery::RelayKeyForLog(RelayOriginKey(inbox->relay.origin))
                  << ": " << poll.error().message;
    logging::DiagLine("relay.poll_failed").Add("preferred", inbox->preferred).Fail("error", poll.error()).Emit();
    if (ports_.polled) {
      ports_.polled(inbox->relay.origin, inbox->preferred, &poll.error());
    }
    return inbox->preferred && !BackingOff(*inbox, NowMs());
  }
  if (ports_.polled) {
    ports_.polled(inbox->relay.origin, inbox->preferred, nullptr);
  }
  if (poll->messages.size() > kMaxPollBatchMessages) {
    log().warning << "PollInbox batch too large n=" << poll->messages.size() << " — skip advance";
    logging::DiagLine("relay.poll_too_large").Add("n", poll->messages.size()).Emit();
    return true;
  }
  NoteReceived(*inbox, asked, *poll);
  const bool from_start = ApplyReread(*inbox, poll->messages, poll->next_cursor);
  // The cursor moves on before the next poll: a follow-up must not fetch the same batch while it waits for ingest.
  const std::string next_cursor = from_start ? std::string() : poll->next_cursor;
  std::optional<uint64_t> read;
  if (!next_cursor.empty()) {
    read = KeepCursor(*inbox, account_id, next_cursor);
  }
  if (!poll->messages.empty()) {
    log().info << "PollInbox ok relay=" << pp::delivery::RelayKeyForLog(RelayOriginKey(inbox->relay.origin))
               << " n=" << poll->messages.size() << " cursor_advanced=" << (next_cursor.empty() ? 0 : 1);
  }
  Batch batch{.origin = inbox->relay.origin, .preferred = inbox->preferred, .messages = std::move(poll->messages)};
  if (!ports_.ingest) {
    return true; // a test's: nothing is taken in, so the file stays where it is
  }
  lifetime_.Post(ports_.ingest, [this, inbox, account_id, read, batch = std::move(batch)]() {
    if (ports_.take) {
      ports_.take(batch, account_id);
    }
    if (!read) {
      return;
    }
    // The file first, at once: the ack never goes past it, and little is read twice after a stop.
    const std::optional<std::string> cursor = TakenIn(RelayOriginKey(inbox->relay.origin), *read);
    if (!cursor || !ports_.ack) {
      return; // a batch before it is still to be taken in: its turn acks both
    }
    // Acked on the relay it came from, off the ingest lane (another HTTP round-trip).
    ports_.ack([inbox, account_id, cursor = *cursor]() {
      auto ack = inbox->relay.client->AckInbox(account_id, cursor);
      if (!ack) {
        logging::getLogger("RelayInboxCoordinator").warning
            << "Relay inbox ack failed relay=" << pp::delivery::RelayKeyForLog(RelayOriginKey(inbox->relay.origin))
            << ": " << ack.error().message;
      }
    });
  });
  return true;
}

void RelayInboxCoordinator::LoadCursorsLocked(const std::string& account_id) {
  if (cursors_account_ == account_id) {
    return;
  }
  cursors_account_ = account_id;
  cursors_.clear();
  mailboxes_.clear();
  rereads_.clear();
  phase1_taken_.clear();
  reading_from_start_.clear();
  read_.clear();
  stored_.clear();
  if (profile_data_dir_.empty()) {
    return;
  }
  const RelayInboxCursors kept = LoadRelayInboxCursors(profile_data_dir_, account_id);
  cursors_ = kept.others;
  mailboxes_ = kept.registrations.value_or(std::map<std::string, std::string>{});
  rereads_ = kept.rereads; // a re-read under way when the app stopped goes on where it was
  if (!kept.preferred.empty()) {
    // A file from before My relays names no relay for it: the preferred one's.
    std::string relay = kept.preferred_relay;
    if (relay.empty() && !inboxes_.empty()) {
      relay = RelayOriginKey(inboxes_.front()->relay.origin);
    }
    if (!relay.empty()) {
      cursors_[relay] = kept.preferred;
    }
  }
  if (!kept.registrations && !cursors_.empty()) {
    // Kept by an app that did not note their mailbox: one may be gone (a revoke or a lapse, then a fresh registration:
    // a new mailbox numbered from the start, which the old cursor skips until its numbers pass it). Each relay with a
    // cursor is read again once, in two phases, and never gets less than the older app would have given it:
    // - phase 1 is exactly what the older app does: on from its cursor, unfiltered, until a page comes back empty. That
    //   takes in a backlog the older app left behind its cursor (it kept the cursor before the batch was taken in) and
    //   everything new, whatever the clocks say;
    // - phase 2 is the healing: the inbox from its start, until a page comes back empty, skipping the records the relay
    //   stored before the file's last write (less kRereadFloorSlackMs). Up to the old cursor the device took those in
    //   already, or the person cleared or deleted them before removed ids were kept (they would come back); what lay
    //   beyond it phase 1 took. A deaf device's missed messages came after that write, as its cursor stood still. A
    //   record with no store time is taken in. With a file time that cannot be trusted (unreadable, in the future,
    //   extreme) phase 2 takes everything: old chats may come back once, nothing is lost. Clock skew can only narrow
    //   what phase 2 heals, never what phase 1 delivers.
    // What was taken already is dropped as seen (message ids, removed ids, the control lane's seen ids).
    const std::optional<int64_t> floor =
        RereadFloor(ports_.cursors_written_ms ? ports_.cursors_written_ms(profile_data_dir_)
                                              : RelayInboxCursorFileWrittenMs(profile_data_dir_));
    log().warning << "relay inbox cursors kept without their mailbox: each inbox is read on, then once from its start"
                  << (floor ? "" : " (the file's time not trusted: everything in it)");
    logging::DiagLine("relay.inbox_restart").Add("reason", "file").Emit();
    for (const auto& [relay, cursor] : cursors_) {
      rereads_[relay] = RelayInboxReread{.backfill = false, .floor_ms = floor};
    }
    KeepLoadedLocked();
    SaveCursorsLocked();
    return;
  }
  KeepLoadedLocked();
}

void RelayInboxCoordinator::KeepLoadedLocked() {
  for (const auto& [relay, cursor] : cursors_) {
    stored_[relay] = PlaceLocked(relay);
  }
  for (const auto& [relay, mailbox] : mailboxes_) {
    stored_[relay] = PlaceLocked(relay);
  }
  for (const auto& [relay, reread] : rereads_) {
    stored_[relay] = PlaceLocked(relay);
  }
}

RelayInboxCoordinator::Place RelayInboxCoordinator::PlaceLocked(const std::string& relay) const {
  Place place;
  if (const auto cursor = cursors_.find(relay); cursor != cursors_.end()) {
    place.cursor = cursor->second;
  }
  if (const auto mailbox = mailboxes_.find(relay); mailbox != mailboxes_.end()) {
    place.mailbox = mailbox->second;
  }
  if (const auto reread = rereads_.find(relay); reread != rereads_.end()) {
    place.reread = reread->second;
  }
  return place;
}

void RelayInboxCoordinator::KeepPlaceLocked(const std::string& relay) {
  if (const auto read = read_.find(relay); read != read_.end() && !read->second.empty()) {
    read->second.back().place = PlaceLocked(relay);
    return;
  }
  stored_[relay] = PlaceLocked(relay);
  SaveCursorsLocked();
}

std::optional<int64_t> RelayInboxCoordinator::RereadFloor(const std::optional<int64_t> written_ms) {
  const int64_t now_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
          .count();
  if (!written_ms || *written_ms > now_ms || *written_ms <= kRereadFloorSlackMs) {
    return std::nullopt; // unreadable, in the future (a clock set back since, a copied profile), or extreme
  }
  return *written_ms - kRereadFloorSlackMs;
}

void RelayInboxCoordinator::SaveCursorsSoon() {
  // Off the caller's thread (the hub's): a file write, under the lock a poll holds for its own.
  const auto save = [this]() {
    std::lock_guard lock(mutex_);
    SaveCursorsLocked();
  };
  if (ports_.ack) {
    lifetime_.Post(ports_.ack, save);
    return;
  }
  save();
}

void RelayInboxCoordinator::SaveCursorsLocked() {
  const auto not_ours = [this](const auto& entry) {
    return std::none_of(inboxes_.begin(), inboxes_.end(), [&entry](const std::shared_ptr<Inbox>& known) {
      return RelayOriginKey(known->relay.origin) == entry.first;
    });
  };
  std::erase_if(cursors_, not_ours);
  std::erase_if(mailboxes_, not_ours);
  std::erase_if(rereads_, not_ours);
  std::erase_if(phase1_taken_, not_ours);
  std::erase_if(read_, not_ours);
  std::erase_if(stored_, not_ours);
  if (profile_data_dir_.empty() || cursors_account_.empty()) {
    return;
  }
  RelayInboxCursors file;
  file.registrations.emplace();
  // Every relay's cursor by its origin, the preferred one's too (no slot names a "preferred" relay).
  for (const auto& [relay, place] : stored_) {
    if (!place.cursor.empty()) {
      file.others[relay] = place.cursor;
    }
    if (!place.mailbox.empty()) {
      (*file.registrations)[relay] = place.mailbox;
    }
    if (place.reread) {
      file.rereads[relay] = *place.reread;
    }
  }
  SaveRelayInboxCursors(profile_data_dir_, cursors_account_, file);
}

std::string RelayInboxCoordinator::CursorOf(const Inbox& inbox, const std::string& account_id,
                                            const std::string& mailbox) {
  std::lock_guard lock(mutex_);
  LoadCursorsLocked(account_id);
  const std::string relay = RelayOriginKey(inbox.relay.origin);
  if (!mailbox.empty()) {
    std::string& kept_for = mailboxes_[relay];
    const auto reread = rereads_.find(relay);
    if (kept_for.empty() && reread != rereads_.end() && !reread->second.backfill) {
      kept_for = mailbox; // an older app's cursor in phase 1: kept, as that app keeps it; its mailbox noted from now on
      KeepPlaceLocked(relay);
    } else if (kept_for != mailbox) {
      // A fresh registration there (a new mailbox, numbered from the start: a cursor from the old one skips it until
      // its numbers pass it), or a cursor kept while the registration there was not known. Read it from its start.
      if (!kept_for.empty()) {
        rereads_.erase(relay); // a new mailbox, read whole: nothing older in it to heal
        phase1_taken_.erase(relay);
      }
      if (cursors_.erase(relay) > 0) {
        log().warning << "relay inbox " << pp::delivery::RelayKeyForLog(relay) << ": its cursor was kept for "
                      << (kept_for.empty() ? "a registration not known then" : "another registration")
                      << "; reading the inbox from its start";
        logging::DiagLine restart("relay.inbox_restart");
        if (kept_for.empty()) {
          restart.Add("reason", "unknown");
        } else {
          restart.Add("reason", "changed");
        }
        restart.Add("preferred", inbox.preferred).Emit();
      }
      kept_for = mailbox;
      KeepPlaceLocked(relay);
    }
  }
  const auto it = cursors_.find(relay);
  return it == cursors_.end() ? std::string() : it->second;
}

bool RelayInboxCoordinator::ApplyReread(const Inbox& inbox, std::vector<RelayEnvelope>& messages,
                                        const std::string& next_cursor) {
  std::lock_guard lock(mutex_);
  const std::string relay = RelayOriginKey(inbox.relay.origin);
  const auto reread = rereads_.find(relay);
  if (reread == rereads_.end()) {
    return false;
  }
  // The relay has nothing further only when a page is empty and names no cursor: a page whose records were all
  // unreadable (skipped as it was read) comes back empty with a cursor, and the inbox goes on past it.
  const bool read_through = messages.empty() && next_cursor.empty();
  if (!reread->second.backfill) {
    if (!read_through) {
      // Phase 1: as the older app, everything. What it takes is noted, so phase 2 does not hand it in again (a late
      // duplicate re-applies some group events); at most kRereadTakenMax per relay, in memory only — beyond it, or
      // after a restart, phase 2 hands it in again and the receive pipeline drops it as seen.
      std::unordered_set<std::string>& taken = phase1_taken_[relay];
      for (const RelayEnvelope& envelope : messages) {
        if (!envelope.message_id.empty() && taken.size() < kRereadTakenMax) {
          taken.insert(envelope.message_id);
        }
      }
      return false;
    }
    reread->second.backfill = true; // drained: phase 2 reads the inbox from its start
    cursors_.erase(relay);
    log().info << "relay inbox " << pp::delivery::RelayKeyForLog(relay)
               << ": read on to its end; now once from its start";
    KeepPlaceLocked(relay);
    return true;
  }
  if (read_through) {
    rereads_.erase(reread); // read through: from now on as any inbox
    phase1_taken_.erase(relay);
    log().info << "relay inbox " << pp::delivery::RelayKeyForLog(relay)
               << ": the re-read of an older app's file is done";
    KeepPlaceLocked(relay);
    return false;
  }
  const std::optional<int64_t> floor_ms = reread->second.floor_ms;
  const auto taken = phase1_taken_.find(relay);
  const size_t before = messages.size();
  // The cursor still moves past what is skipped (the page's next_cursor).
  std::erase_if(messages, [&](const RelayEnvelope& envelope) {
    if (floor_ms && envelope.relay_created_at_ms && *envelope.relay_created_at_ms > 0 &&
        *envelope.relay_created_at_ms < *floor_ms) {
      return true;
    }
    return taken != phase1_taken_.end() && taken->second.contains(envelope.message_id);
  });
  if (messages.size() < before) {
    log().info << "relay inbox " << pp::delivery::RelayKeyForLog(relay) << ": re-read from its start skipped "
               << (before - messages.size())
               << " record(s): stored before an older app last wrote its file, or taken in already";
  }
  return false;
}

std::optional<uint64_t> RelayInboxCoordinator::KeepCursor(const Inbox& inbox, const std::string& account_id,
                                                          const std::string& cursor) {
  std::lock_guard lock(mutex_);
  const bool current = std::any_of(inboxes_.begin(), inboxes_.end(),
                                   [&inbox](const std::shared_ptr<Inbox>& known) { return known.get() == &inbox; });
  if (!current) {
    return std::nullopt; // the inboxes changed meanwhile: this one's cursor is no longer ours to keep
  }
  LoadCursorsLocked(account_id);
  const std::string relay = RelayOriginKey(inbox.relay.origin);
  cursors_[relay] = cursor;
  const Place place = PlaceLocked(relay);
  read_[relay].push_back({.batch = ++batches_, .place = place, .cursor = cursor, .mailbox = place.mailbox});
  return batches_;
}

std::optional<std::string> RelayInboxCoordinator::TakenIn(const std::string& relay, const uint64_t batch) {
  std::lock_guard lock(mutex_);
  const auto kept = read_.find(relay);
  if (kept == read_.end()) {
    return std::nullopt; // the relay is no longer ours, or another account's inboxes are read
  }
  std::deque<Read>& read = kept->second;
  const auto mine = std::find_if(read.begin(), read.end(), [batch](const Read& entry) { return entry.batch == batch; });
  if (mine == read.end()) {
    return std::nullopt;
  }
  mine->taken = true;
  std::optional<Read> last;
  while (!read.empty() && read.front().taken) {
    last = std::move(read.front());
    read.pop_front();
  }
  if (!last) {
    return std::nullopt;
  }
  stored_[relay] = last->place;
  SaveCursorsLocked();
  // A cursor counts in its own mailbox: in a new one it would name what was never read.
  const auto mailbox = mailboxes_.find(relay);
  const bool same = (mailbox == mailboxes_.end() ? std::string() : mailbox->second) == last->mailbox;
  return same ? std::optional<std::string>(last->cursor) : std::nullopt;
}

} // namespace pp::delivery
