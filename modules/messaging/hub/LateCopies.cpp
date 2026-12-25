#include "messaging/hub/LateCopies.h"

#include "common/LogText.h"
#include "conversation/GroupRosterSync.h"
#include "messaging/hub/QueuedResend.h"

#include <algorithm>
#include <utility>
#include "messaging/types/Names.h"

namespace pp::messaging {

LateTakes LateShare(const size_t members) {
  const size_t senders = members > 1 ? members - 1 : 1;
  return {.bytes = kMaxLateBytesToMember / senders, .records = kMaxLateRecordsToMember / senders};
}

LateCopies::LateCopies(IGroupMissedStore* kept, IGroupRosterStore& roster, const IThreadStore& threads, Ports ports)
    : rows_(kept ? *kept : memory_), roster_(roster), threads_(threads), ports_(std::move(ports)) {
  redirectLogger("LateCopies");
}

LateCopies::~LateCopies() {
  Stop();
}

void LateCopies::Post(std::function<void()> job) {
  lifetime_.Post(ports_.post, std::move(job));
}

void LateCopies::Start() {
  Post([this]() {
    std::vector<std::string> members;
    {
      std::lock_guard lock(mutex_);
      (void)rows_.ForgetBefore(ports_.now_ms() - kMissedCopyKeptMs);
      auto listed = rows_.ListMembers();
      if (!listed) {
        log().warning << "what members missed is not read: " << listed.error().message;
        return;
      }
      members = std::move(*listed);
      std::lock_guard waiting(waiting_mutex_);
      waiting_.insert(members.begin(), members.end());
    }
    for (const std::string& member : members) {
      GoTo(member);
    }
  });
}

void LateCopies::Missed(const std::string& group_id, const std::string& member, const ThreadMessage& message) {
  {
    std::lock_guard lock(mutex_);
    if (auto put = rows_.Put(
            {.group_id = group_id, .member_identity = member, .message_id = message.id, .sent_at = message.timestamp});
        !put) {
      log().warning << "a missed copy is not kept message_id=" << message.id << ": " << put.error().message;
      return;
    }
    std::lock_guard waiting(waiting_mutex_);
    waiting_.insert(member);
  }
  GoTo(member); // their card may have come while the message was sealed, before anything waited for it
}

bool LateCopies::WaitsFor(const std::string& account_id) const {
  std::lock_guard lock(waiting_mutex_);
  return waiting_.contains(account_id);
}

void LateCopies::GoTo(const std::string& account_id) {
  if (!WaitsFor(account_id) || !ports_.known(account_id)) {
    return;
  }
  {
    std::lock_guard lock(mutex_);
    const auto [run, made] = runs_.try_emplace(account_id);
    if (!made) {
      run->second.again = true;
      return;
    }
  }
  Post([this, account_id]() { HandOver(account_id); });
}

std::vector<LateCopies::Sendable> LateCopies::Batch(const std::string& member) {
  std::vector<Sendable> batch;
  std::lock_guard lock(mutex_);
  (void)rows_.ForgetBefore(ports_.now_ms() - kMissedCopyKeptMs);
  auto rows = rows_.ListFor(member);
  if (!rows) {
    log().warning << "what a member missed is not read: " << rows.error().message;
    return batch;
  }
  std::map<std::string, std::vector<GroupMissedCopy>> groups;
  for (GroupMissedCopy& row : *rows) {
    groups[row.group_id].push_back(std::move(row));
  }
  const bool card_shown = !runs_[member].card_at.empty();
  for (const auto& [group_id, missed] : groups) {
    for (Sendable& late : OfGroupLocked(member, missed, card_shown)) {
      batch.push_back(std::move(late));
    }
  }
  std::stable_sort(batch.begin(), batch.end(),
                   [](const Sendable& a, const Sendable& b) { return a.row.sent_at < b.row.sent_at; });
  const size_t most = card_shown ? kLateAtOnce : 1;
  if (batch.size() > most) {
    batch.erase(batch.begin() + static_cast<std::ptrdiff_t>(most), batch.end());
  }
  for (Sendable& next : batch) {
    next.late.with_card = !card_shown;
  }
  RefreshWaitingLocked(member);
  return batch;
}

std::vector<LateCopies::Sendable> LateCopies::OfGroupLocked(const std::string& member,
                                                            const std::vector<GroupMissedCopy>& rows,
                                                            const bool card_shown) {
  const std::string& group_id = rows.front().group_id;
  auto metadata = roster_.LoadMetadata(group_id);
  auto thread = threads_.FindGroupThread(group_id);
  auto listed = roster_.FindMember(group_id, member);
  auto members = roster_.ListMembers(group_id);
  if (!metadata || !thread || !listed || !members) {
    return {}; // not read: another time
  }
  if (!*metadata || !*thread || (*metadata)->sync_state == GroupSyncState::Removed ||
      (*metadata)->sync_state == GroupSyncState::Dissolved) {
    (void)rows_.ForgetGroup(group_id);
    return {};
  }
  if (!*listed) {
    (void)rows_.ForgetMember(group_id, member);
    return {};
  }
  if (!group_roster_sync::MaySend(**metadata)) {
    return {}; // they wait until the group's check has settled
  }
  const LateTakes share = LateShare(members->size());
  std::vector<Sendable> go;
  LateTakes takes = spent_[{member, group_id}]; // and those that go, without our card
  bool full = false;
  for (auto row = rows.rbegin(); row != rows.rend(); ++row) {
    auto message = threads_.GetMessage((*thread)->id, row->message_id);
    if (!message) {
      continue;
    }
    // One that failed is the sender's to send again, to everyone.
    if (full || !*message || (*message)->delivery == MessageDelivery::Failed ||
        !StoredResendAllowed(**thread, **message)) {
      (void)rows_.Forget(*row);
      continue;
    }
    (*message)->thread_id = (*thread)->id;
    Sendable next{.row = *row, .late = {.thread = **thread, .message = std::move(**message), .member = **listed}};
    // The oldest carries our card: this one, if none older goes.
    next.late.with_card = !card_shown;
    if (!(takes + ports_.takes(next.late)).Within(share)) {
      full = true; // an older one that fits would leave a gap
      (void)rows_.Forget(*row);
      continue;
    }
    next.late.with_card = false;
    takes = takes + ports_.takes(next.late);
    go.push_back(std::move(next));
  }
  std::reverse(go.begin(), go.end());
  return go;
}

void LateCopies::HandOver(const std::string& member) {
  const std::vector<Sendable> batch = Batch(member);
  size_t handed = 0;
  for (const Sendable& next : batch) {
    {
      std::lock_guard lock(mutex_);
      runs_[member].flying[KeyOf(next.row)] = Flight{.row = next.row,
                                                     .thread_id = next.late.thread.id,
                                                     .with_card = next.late.with_card,
                                                     .takes = ports_.takes(next.late)};
    }
    auto sends = ports_.send(next.late);
    std::lock_guard lock(mutex_);
    Run& run = runs_[member];
    const auto flight = run.flying.find(KeyOf(next.row));
    if (flight == run.flying.end()) {
      continue; // called off meanwhile
    }
    if (sends && *sends > 0) {
      flight->second.sends = *sends;
      ++handed;
      continue;
    }
    if (!sends) {
      log().info << "a late copy not handed over message_id=" << next.row.message_id << ": " << sends.error().message;
    }
    run.flying.erase(flight);
    run.stopped = true; // the row stays; the rest would fare the same
    break;
  }
  if (handed > 0) {
    log().info << "late copies handed over count=" << handed << " to " << pp::logging::LogId(member);
  }
  std::lock_guard lock(mutex_);
  Run& run = runs_[member];
  run.handing_over = false;
  run.stopped = run.stopped || batch.empty();
  SettleLocked(member);
}

bool LateCopies::Ended(const std::string& group_id, const std::string& member, const std::string& message_id,
                       const End end) {
  const GroupMissedCopy row{.group_id = group_id, .member_identity = member, .message_id = message_id};
  std::lock_guard lock(mutex_);
  if (const auto run = runs_.find(member); run != runs_.end()) {
    if (const auto flight = run->second.flying.find(KeyOf(row)); flight != run->second.flying.end()) {
      if (end != End::Trying) {
        ++flight->second.ended;
        if (end == End::OutDirect) {
          ++flight->second.taken_by[kDirect];
        }
        flight->second.refused = flight->second.refused || end == End::Refused;
        flight->second.not_now = flight->second.not_now || end == End::NotNow;
        SettleLocked(member);
      }
      return true;
    }
  }
  if ((end == End::Out || end == End::OutDirect) && WaitsFor(member)) {
    // Sent again by the sender's hand, or asked for by the member's device: they have it.
    (void)rows_.Forget(row);
    RefreshWaitingLocked(member);
  }
  return false;
}

void LateCopies::SettleLocked(const std::string& member) {
  const auto found = runs_.find(member);
  if (found == runs_.end()) {
    return;
  }
  Run& run = found->second;
  for (auto flight = run.flying.begin(); flight != run.flying.end();) {
    const Flight& now = flight->second;
    if (!now.sends || now.ended < *now.sends) {
      ++flight;
      continue;
    }
    if (now.not_now) {
      run.stopped = true; // what a relay did take of it is not counted: it goes again whole
    } else if (OverLocked(run, now) && !rows_.Forget(now.row)) {
      run.stopped = true; // a row that does not go must not bring the message again at once
    }
    flight = run.flying.erase(flight);
  }
  RefreshWaitingLocked(member);
  if (run.handing_over || !run.flying.empty()) {
    return;
  }
  if (run.stopped && !run.again) {
    runs_.erase(found);
    return;
  }
  run = Run{.card_at = run.stopped || run.card_lost ? std::set<std::string>{} : std::move(run.card_at)};
  Post([this, member]() { HandOver(member); });
}

bool LateCopies::OverLocked(Run& run, const Flight& flight) {
  if (flight.refused) {
    return true;
  }
  LateTakes& spent = spent_[{flight.row.member_identity, flight.row.group_id}];
  spent = spent + flight.takes;
  std::set<std::string> whole; // the relays that took every part
  for (const auto& [relay, sends] : flight.taken_by) {
    if (sends >= *flight.sends) {
      whole.insert(relay);
    }
  }
  if (flight.with_card) {
    run.card_at = std::move(whole);
    return true;
  }
  if (std::any_of(whole.begin(), whole.end(), [&](const std::string& relay) { return run.card_at.contains(relay); })) {
    return true;
  }
  // Their device may read it before our card, and drops it then: it goes again, with the card.
  log().info << "a late copy went another way than our card message_id=" << flight.row.message_id;
  run.card_lost = true;
  return false;
}

void LateCopies::Accepted(const std::string& member, const std::string& message_id, const std::string& relay_key) {
  std::lock_guard lock(mutex_);
  const auto run = runs_.find(member);
  if (run == runs_.end()) {
    return;
  }
  for (auto& [key, flight] : run->second.flying) {
    if (flight.row.message_id == message_id) {
      ++flight.taken_by[relay_key];
    }
  }
}

void LateCopies::Gone(const std::string& group_id, const std::string& member) {
  Post([this, group_id, member]() {
    std::lock_guard lock(mutex_);
    if (member.empty()) {
      (void)rows_.ForgetGroup(group_id);
      auto left = rows_.ListMembers();
      if (left) {
        std::lock_guard waiting(waiting_mutex_);
        waiting_ = {left->begin(), left->end()};
      }
      return;
    }
    if (auto back = roster_.IsMember(group_id, member); back && *back) {
      return; // in again since
    }
    (void)rows_.ForgetMember(group_id, member);
    RefreshWaitingLocked(member);
  });
}

void LateCopies::Cancelled(const std::string& message_id) {
  CutFlights([&](const Flight& flight) { return flight.row.message_id == message_id; });
}

void LateCopies::ThreadDropped(const std::string& thread_id) {
  CutFlights([&](const Flight& flight) { return flight.thread_id == thread_id; });
}

void LateCopies::CutFlights(const std::function<bool(const Flight& flight)>& cut) {
  std::lock_guard lock(mutex_);
  std::vector<std::string> members;
  for (auto& [member, run] : runs_) {
    // The row stays for a later Batch to judge: it goes there when the message or the chat is gone.
    if (std::erase_if(run.flying, [&](const auto& entry) { return cut(entry.second); }) > 0) {
      run.stopped = true;
      members.push_back(member);
    }
  }
  for (const std::string& member : members) {
    SettleLocked(member);
  }
}

void LateCopies::RefreshWaitingLocked(const std::string& member) {
  auto rows = rows_.ListFor(member);
  if (rows && rows->empty()) {
    std::lock_guard waiting(waiting_mutex_);
    waiting_.erase(member);
  }
}

} // namespace pp::messaging
