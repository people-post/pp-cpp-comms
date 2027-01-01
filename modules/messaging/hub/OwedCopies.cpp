#include "messaging/hub/OwedCopies.h"

#include "common/LogText.h"
#include "messaging/hub/QueuedResend.h"

#include <algorithm>
#include <utility>
#include "messaging/types/Names.h"

namespace pp::messaging {

OwedCopies::OwedCopies(IOwedCopyStore* kept, const IThreadStore& threads, Ports ports)
    : rows_(kept ? *kept : memory_), threads_(threads), ports_(std::move(ports)) {
  redirectLogger("OwedCopies");
}

OwedCopies::~OwedCopies() {
  Stop();
}

void OwedCopies::ReadWaiting() {
  std::lock_guard lock(mutex_);
  if (waiting_read_) {
    return;
  }
  const auto accounts = rows_.ListAccounts();
  if (!accounts) {
    log().warning << "what devices are owed is not read: " << accounts.error().message;
    return;
  }
  waiting_read_ = true;
  std::lock_guard waiting(waiting_mutex_);
  waiting_.insert(accounts->begin(), accounts->end());
}

void OwedCopies::Unreached(const Thread& thread, const std::string& account_id, const std::string& message_id,
                           const std::vector<std::string>& devices) {
  const auto message = threads_.GetMessage(thread.id, message_id);
  if (!message || !*message || (*message)->delivery == MessageDelivery::Failed ||
      !StoredResendAllowed(thread, **message)) {
    return; // one that failed is the sender's to send again, to everyone
  }
  std::lock_guard lock(mutex_);
  for (const std::string& device : devices) {
    if (auto put = rows_.Put({.account_id = account_id,
                              .device = device,
                              .group_id = thread.group_id.value_or(std::string()),
                              .message_id = message_id,
                              .sent_at = (*message)->timestamp});
        !put) {
      log().warning << "an owed copy is not kept message_id=" << message_id << ": " << put.error().message;
      continue;
    }
    std::lock_guard waiting(waiting_mutex_);
    waiting_.insert(account_id);
  }
}

bool OwedCopies::Any() const {
  std::lock_guard lock(waiting_mutex_);
  return !waiting_.empty();
}

void OwedCopies::LinksUp() {
  lifetime_.Post(ports_.post, [this]() {
    ReadWaiting();
    std::set<std::string> accounts;
    {
      std::lock_guard lock(waiting_mutex_);
      accounts = waiting_;
    }
    for (const std::string& account_id : accounts) {
      GoTo(account_id, Way::Link);
    }
  });
}

void OwedCopies::GoTo(const std::string& account_id, const Way way) {
  {
    std::lock_guard waiting(waiting_mutex_);
    if (!waiting_.contains(account_id)) {
      return;
    }
  }
  {
    std::lock_guard lock(mutex_);
    const auto [run, made] = runs_.try_emplace(account_id, Run{.way = way});
    if (!made) {
      if (way == Way::Relay || !run->second.again) {
        run->second.again = way; // by relay reaches every device, and those with a link over it
      }
      return;
    }
  }
  lifetime_.Post(ports_.post, [this, account_id, way]() { HandOver(account_id, way); });
}

OwedCopies::Chat OwedCopies::ChatOf(const OwedCopy& row) const {
  const auto thread = row.group_id.empty()
                          ? threads_.FindDirectThread(DirectChatTarget{.peer_identity_kind = "account",
                                                                       .peer_identity_value = row.account_id,
                                                                       .channel = ThreadChannel::E2ePublic})
                          : threads_.FindGroupThread(row.group_id);
  if (!thread) {
    return {}; // not read: another time
  }
  if (!*thread) {
    return {.may = May::Never};
  }
  return {.may = ports_.may_send(**thread, row.account_id), .thread = **thread};
}

std::vector<std::pair<OwedCopy, OwedCopies::Owed>> OwedCopies::Batch(const std::string& account_id, const Way way) {
  std::vector<std::pair<OwedCopy, Owed>> batch;
  const std::vector<AccountCardDevice> devices = ports_.devices(account_id);
  std::lock_guard lock(mutex_);
  (void)rows_.ForgetBefore(ports_.now_ms() - kOwedCopyKeptMs);
  if (devices.empty()) {
    RefreshWaitingLocked(account_id);
    return batch;
  }
  const auto rows = rows_.ListFor(account_id);
  if (!rows) {
    log().warning << "what an account's devices are owed is not read: " << rows.error().message;
    return batch;
  }
  std::map<std::string, Chat> chats; // by group id
  for (const OwedCopy& row : *rows) {
    const auto device = std::find_if(devices.begin(), devices.end(),
                                     [&row](const AccountCardDevice& listed) { return listed.peer_id == row.device; });
    auto chat = chats.find(row.group_id);
    if (chat == chats.end()) {
      chat = chats.emplace(row.group_id, ChatOf(row)).first;
    }
    if (device == devices.end() || chat->second.may == May::Never) {
      (void)rows_.Forget(row);
      continue;
    }
    if (chat->second.may == May::NotNow) {
      continue;
    }
    const Thread& thread = chat->second.thread;
    auto message = threads_.GetMessage(thread.id, row.message_id);
    if (!message) {
      continue;
    }
    if (!*message || (*message)->delivery == MessageDelivery::Failed || !StoredResendAllowed(thread, **message)) {
      (void)rows_.Forget(row);
      continue;
    }
    if ((*message)->delivery == MessageDelivery::Pending || (way == Way::Link && !ports_.linked(row.device)) ||
        batch.size() == kOwedAtOnce) {
      continue;
    }
    (*message)->thread_id = thread.id;
    batch.emplace_back(
        row, Owed{.thread = thread, .message = std::move(**message), .account_id = account_id, .device = *device});
  }
  RefreshWaitingLocked(account_id);
  return batch;
}

void OwedCopies::HandOver(const std::string& account_id, const Way way) {
  const auto batch = Batch(account_id, way);
  size_t handed = 0;
  bool failed = false;
  for (const auto& [row, owed] : batch) {
    const Key key{row.device, row.message_id};
    {
      std::lock_guard lock(mutex_);
      runs_[account_id].flying[key] = Flight{.row = row, .thread_id = owed.thread.id};
    }
    if (auto sent = ports_.send(owed, way); !sent) {
      log().info << "an owed copy not handed over message_id=" << row.message_id << ": " << sent.error().message;
      std::lock_guard lock(mutex_);
      runs_[account_id].flying.erase(key);
      failed = true; // the row stays; the rest would fare the same
      break;
    }
    ++handed;
  }
  if (handed > 0) {
    log().info << "owed copies handed over count=" << handed << " to " << pp::logging::LogId(account_id)
               << (way == Way::Link ? " over links" : " by relay");
  }
  std::lock_guard lock(mutex_);
  Run& run = runs_[account_id];
  run.handing_over = false;
  run.stopped = run.stopped || failed || batch.empty();
  SettleLocked(account_id);
}

void OwedCopies::Ended(const std::string& device, const std::string& message_id, const End end) {
  std::lock_guard lock(mutex_);
  for (auto& [account_id, run] : runs_) {
    const auto flight = run.flying.find({device, message_id});
    if (flight == run.flying.end()) {
      continue;
    }
    if (end == End::NotNow || !rows_.Forget(flight->second.row)) {
      run.stopped = true; // a row that does not go must not bring the message again at once
    }
    run.flying.erase(flight);
    const std::string account = account_id; // SettleLocked may end the run
    RefreshWaitingLocked(account);
    SettleLocked(account);
    return;
  }
}

void OwedCopies::Reached(const std::string& account_id, const std::string& device, const std::string& message_id) {
  std::lock_guard lock(mutex_);
  (void)rows_.Forget({.account_id = account_id, .device = device, .message_id = message_id});
  RefreshWaitingLocked(account_id);
}

void OwedCopies::SettleLocked(const std::string& account_id) {
  const auto found = runs_.find(account_id);
  if (found == runs_.end() || found->second.handing_over || !found->second.flying.empty()) {
    return;
  }
  const Run& run = found->second;
  if (run.stopped && !run.again) {
    runs_.erase(found);
    return;
  }
  const Way way = run.again.value_or(run.way);
  found->second = Run{.way = way};
  lifetime_.Post(ports_.post, [this, account_id, way]() { HandOver(account_id, way); });
}

void OwedCopies::Cancelled(const std::string& message_id) {
  CutFlights([&](const Flight& flight) { return flight.row.message_id == message_id; });
}

void OwedCopies::ThreadDropped(const std::string& thread_id) {
  CutFlights([&](const Flight& flight) { return flight.thread_id == thread_id; });
}

void OwedCopies::CutFlights(const std::function<bool(const Flight& flight)>& cut) {
  std::lock_guard lock(mutex_);
  std::vector<std::string> accounts;
  for (auto& [account_id, run] : runs_) {
    // The row stays for a later Batch to judge: it goes there when the message or the chat is gone.
    if (std::erase_if(run.flying, [&](const auto& entry) { return cut(entry.second); }) > 0) {
      run.stopped = true;
      accounts.push_back(account_id);
    }
  }
  for (const std::string& account_id : accounts) {
    SettleLocked(account_id);
  }
}

void OwedCopies::RefreshWaitingLocked(const std::string& account_id) {
  const auto rows = rows_.ListFor(account_id);
  if (rows && rows->empty()) {
    std::lock_guard waiting(waiting_mutex_);
    waiting_.erase(account_id);
  }
}

} // namespace pp::messaging
