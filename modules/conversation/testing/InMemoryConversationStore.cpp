#include "conversation/testing/InMemoryConversationStore.h"

#include "common/Utilities.h"
#include "delivery/ChatPayloadCodec.h"
#include "delivery/DeliveryNotice.h"
#include "delivery/types/ReactionTypes.h"
#include "delivery/types/ThreadChannel.h"

#include <algorithm>
#include <tuple>
#include <utility>
#include "conversation/types/Names.h"

namespace pp::conversation {

namespace {

ThreadChannel ThreadChannelOf(const CryptoChannel channel) {
  return channel == CryptoChannel::E2ePublic ? ThreadChannel::E2ePublic : ThreadChannel::E2e;
}

DirectChatTarget TargetOf(const PeerSessionKey& key) {
  DirectChatTarget target;
  target.peer_identity_kind = key.peer_identity_kind;
  target.peer_identity_value = key.peer_identity_value;
  target.channel = ThreadChannelOf(key.channel);
  return target;
}

auto DeviceKeyOf(const PeerSessionKey& key) {
  return std::make_tuple(key.peer_identity_kind, key.peer_identity_value, key.channel, key.peer_device);
}

bool HasKeyMaterial(const PeerSessionRecord& record) {
  return record.master_psk_b64.has_value() || !record.retired_psks.empty();
}

} // namespace

InMemoryConversationStore::ChatTargetRow* InMemoryConversationStore::TargetLocked(const DirectChatTarget& target) {
  for (ChatTargetRow& row : targets_) {
    if (row.target == target) {
      return &row;
    }
  }
  return nullptr;
}

InMemoryConversationStore::ChatTargetRow* InMemoryConversationStore::TargetForThreadLocked(
    const std::string& thread_id) {
  for (ChatTargetRow& row : targets_) {
    if (row.thread_id == thread_id) {
      return &row;
    }
  }
  return nullptr;
}

const InMemoryConversationStore::ChatTargetRow* InMemoryConversationStore::TargetForThreadLocked(
    const std::string& thread_id) const {
  return const_cast<InMemoryConversationStore*>(this)->TargetForThreadLocked(thread_id);
}

InMemoryConversationStore::Numbering* InMemoryConversationStore::NumberingLocked(const std::string& thread_id) {
  auto thread = threads_.find(thread_id);
  if (thread == threads_.end()) {
    return nullptr;
  }
  if (thread->second.kind == ThreadKind::Group && thread->second.group_id) {
    auto group = groups_.find(*thread->second.group_id);
    return group == groups_.end() ? nullptr : &group->second.numbering;
  }
  ChatTargetRow* row = TargetForThreadLocked(thread_id);
  return row ? &row->numbering : nullptr;
}

const InMemoryConversationStore::Numbering* InMemoryConversationStore::NumberingLocked(
    const std::string& thread_id) const {
  return const_cast<InMemoryConversationStore*>(this)->NumberingLocked(thread_id);
}

InMemoryConversationStore::Numbering* InMemoryConversationStore::PrivateNumberingLocked(const std::string& thread_id) {
  const auto thread = threads_.find(thread_id);
  const bool is_private = thread != threads_.end() && thread->second.kind == ThreadKind::Direct &&
                          thread->second.channel == ThreadChannel::E2e;
  return is_private ? NumberingLocked(thread_id) : nullptr;
}

void InMemoryConversationStore::MoveToEpoch(Numbering& numbering, const uint32_t session_epoch) {
  if (numbering.session_epoch != session_epoch) {
    numbering.history_floor_seq = 0;
    numbering.closed_seq = 0;
    numbering.removed_digests.clear();
  }
  numbering.session_epoch = session_epoch;
}

void InMemoryConversationStore::RaiseFloorLocked(const std::string& thread_id) {
  Numbering* numbering = PrivateNumberingLocked(thread_id);
  if (!numbering) {
    return;
  }
  uint64_t& floor = numbering->history_floor_seq;
  for (auto& [key, state] : sync_) {
    if (std::get<0>(key) == thread_id && std::get<1>(key) == numbering->session_epoch) {
      floor = std::max({floor, state.history_floor_seq, state.contiguous_peer_seq, state.loaded_max_seq});
      state = PeerSyncState{};
    }
  }
  if (const auto rows = messages_.find(thread_id); rows != messages_.end()) {
    for (const ThreadMessage& row : rows->second) {
      if (row.sender_contact_id != kLocalSelfContactId && row.session_epoch == numbering->session_epoch) {
        floor = std::max(floor, row.sender_seq.value_or(0));
        if (row.sender_seq.value_or(0) > 0) {
          numbering->removed_digests.try_emplace(*row.sender_seq, RemovedMessageDigest(row.id));
        }
      }
    }
  }
}

std::optional<Thread> InMemoryConversationStore::FindDirectThreadLocked(const DirectChatTarget& target) const {
  for (const ChatTargetRow& row : targets_) {
    if (row.target == target && !row.thread_id.empty()) {
      auto thread = threads_.find(row.thread_id);
      if (thread != threads_.end()) {
        return thread->second;
      }
    }
  }
  return std::nullopt;
}

Thread InMemoryConversationStore::UpsertThreadLocked(const Thread& thread) {
  Thread stored = thread;
  if (auto existing = threads_.find(thread.id); existing != threads_.end()) {
    const Thread& held = existing->second;
    stored.listed = held.listed || thread.listed; // as SQLite: listed stays once set
    if (held.listed &&
        std::tie(thread.updated_at, thread.last_sent_at) < std::tie(held.updated_at, held.last_sent_at)) {
      stored.updated_at = held.updated_at;
      stored.last_sent_at = held.last_sent_at;
      stored.preview = held.preview;
    }
  }
  threads_[stored.id] = stored;
  return stored;
}

Roe<ThreadMessage> InMemoryConversationStore::AppendMessageLocked(const ThreadMessage& message,
                                                                  const std::string& before_id) {
  const auto chat = threads_.find(message.thread_id);
  const std::string sender = chat != threads_.end() ? RemovedMessageSenderOfRow(chat->second, message.sender_contact_id)
                                                    : message.sender_contact_id;
  if (removed_.count({sender, message.id}) > 0) {
    return Error("Message was removed here with its chat");
  }
  std::vector<ThreadMessage>& rows = messages_[message.thread_id];
  for (const ThreadMessage& row : rows) {
    if (row.id == message.id) {
      return Error("Message id already in thread: " + message.id);
    }
  }
  ThreadMessage stored = message;
  const auto next = before_id.empty()
                        ? rows.end()
                        : std::find_if(rows.begin(), rows.end(), [&](const auto& row) { return row.id == before_id; });
  const bool in_place = next != rows.end();
  if (in_place) {
    stored.display_order = next->display_order;
    for (ThreadMessage& row : rows) {
      row.display_order += row.display_order >= stored.display_order ? 1 : 0;
    }
    if (auto memory = memory_.find(stored.thread_id); memory != memory_.end()) {
      const auto& through = memory->second.compacted_through_display_order;
      if (through && *through >= stored.display_order) {
        memory_.erase(memory);
      }
    }
  } else if (stored.display_order <= 0) {
    stored.display_order = rows.empty() ? 1 : rows.back().display_order + 1;
  }
  auto at = std::upper_bound(rows.begin(), rows.end(), stored.display_order,
                             [](int64_t order, const ThreadMessage& row) { return order < row.display_order; });
  rows.insert(at, stored);
  // The thread's catalog row, as SQLite's: it moves up, shows this message, and is listed — unless the message is
  // not one to read in a direct chat.
  if (auto thread = threads_.find(stored.thread_id); thread != threads_.end()) {
    // An edit is not a new message either (SQLite's skips it the same way).
    auto annotation = stored.content_type == ChatContentType::Annotation
                          ? ChatPayloadCodec::DecodeAnnotationJson(stored.payload_json)
                          : Roe<ChatAnnotationFields>(Error("not an annotation"));
    const bool edit = annotation && annotation->annotation_type == kAnnotationTypeEdit;
    const bool hidden = edit || IsHiddenNewsMessage(stored) ||
                        (thread->second.kind == ThreadKind::Direct && hidden_in_direct_ && hidden_in_direct_(stored));
    if (!hidden && !(in_place && thread->second.listed)) {
      Thread& listing = thread->second;
      const int64_t now = util::NowUnixMs();
      const std::pair<int64_t, int64_t> times{MessageGotMs(stored, now), MessageShownMs(stored, now)};
      // A chat not listed yet has nothing that placed it: this message does.
      if (!listing.listed || times > std::pair{listing.updated_at, listing.last_sent_at}) {
        std::tie(listing.updated_at, listing.last_sent_at) = times;
      }
      listing.preview = stored.text;
      listing.listed = true;
    }
  }
  if (stored.delivery == MessageDelivery::Pending && stored.relay_visible) {
    outbox_.emplace_back(stored.id, stored.thread_id);
  }
  return stored;
}

Roe<std::vector<Thread>> InMemoryConversationStore::ListThreads() const {
  std::lock_guard lock(mutex_);
  std::vector<Thread> out;
  for (const auto& [id, thread] : threads_) {
    out.push_back(thread);
  }
  std::sort(out.begin(), out.end(), [](const Thread& a, const Thread& b) {
    return std::tie(a.updated_at, a.last_sent_at) > std::tie(b.updated_at, b.last_sent_at);
  });
  return out;
}

Roe<std::optional<Thread>> InMemoryConversationStore::GetThread(const std::string& thread_id) const {
  std::lock_guard lock(mutex_);
  auto thread = threads_.find(thread_id);
  if (thread == threads_.end()) {
    return std::optional<Thread>();
  }
  return std::optional<Thread>(thread->second);
}

Roe<Thread> InMemoryConversationStore::UpsertThread(const Thread& thread) {
  std::lock_guard lock(mutex_);
  return UpsertThreadLocked(thread);
}

Roe<bool> InMemoryConversationStore::DeleteThread(const std::string& thread_id) {
  std::lock_guard lock(mutex_);
  RememberRemovedLocked(thread_id);
  RaiseFloorLocked(thread_id);
  const bool existed = threads_.erase(thread_id) > 0;
  messages_.erase(thread_id);
  std::erase_if(outbox_, [&](const auto& entry) { return entry.second == thread_id; });
  memory_.erase(thread_id);
  return existed;
}

Roe<std::optional<Thread>> InMemoryConversationStore::FindDirectThread(const DirectChatTarget& target) const {
  std::lock_guard lock(mutex_);
  return FindDirectThreadLocked(target);
}

Roe<Thread> InMemoryConversationStore::FindOrCreateDirectThread(const DirectChatTarget& target,
                                                                const std::string& participant_contact_id,
                                                                const std::string& title) {
  std::lock_guard lock(mutex_);
  if (std::optional<Thread> existing = FindDirectThreadLocked(target)) {
    Thread thread = *existing;
    if (!participant_contact_id.empty() && thread.participant_contact_ids.empty()) {
      thread.participant_contact_ids = {participant_contact_id};
      if (!title.empty()) {
        thread.title = title;
      }
      thread.updated_at = util::NowUnixMs();
      thread = UpsertThreadLocked(thread);
    }
    if (!participant_contact_id.empty()) {
      if (ChatTargetRow* row = TargetForThreadLocked(thread.id)) {
        row->participant_contact_id = participant_contact_id;
      }
    }
    return thread;
  }
  Thread thread;
  thread.id = util::GenerateUuid();
  thread.kind = ThreadKind::Direct;
  thread.channel = target.channel;
  thread.peer_identity_kind = target.peer_identity_kind;
  thread.peer_identity_value = target.peer_identity_value;
  if (!participant_contact_id.empty()) {
    thread.participant_contact_ids = {participant_contact_id};
  }
  thread.title = title;
  thread.encrypted = ThreadChannelIsE2e(target.channel);
  thread.updated_at = util::NowUnixMs();
  thread.listed = false; // listed once something readable is in it, or the user opens it
  Thread saved = UpsertThreadLocked(thread);
  // The session with this peer may have come first (its row, its epoch): the thread joins that row.
  ChatTargetRow* row = TargetLocked(target);
  if (!row) {
    targets_.push_back(ChatTargetRow{});
    row = &targets_.back();
    row->target = target;
  }
  row->participant_contact_id = participant_contact_id;
  row->thread_id = saved.id;
  return saved;
}

Roe<std::optional<Thread>> InMemoryConversationStore::FindGroupThread(const std::string& group_id) const {
  std::lock_guard lock(mutex_);
  // The group's target first, as the SQLite store reads `group_targets`: where its messages are filed.
  if (auto group = groups_.find(group_id); group != groups_.end()) {
    auto filed = threads_.find(group->second.thread_id);
    return filed == threads_.end() ? std::optional<Thread>() : std::optional<Thread>(filed->second);
  }
  for (const auto& [id, thread] : threads_) {
    if (thread.kind == ThreadKind::Group && thread.group_id == group_id) {
      return std::optional<Thread>(thread);
    }
  }
  return std::optional<Thread>();
}

Roe<Thread> InMemoryConversationStore::FindOrCreateGroupThread(
    const std::string& group_id, const std::string& title, const std::vector<std::string>& participant_contact_ids) {
  if (auto existing = FindGroupThread(group_id); existing && *existing) {
    return **existing;
  }
  std::lock_guard lock(mutex_);
  Thread thread;
  thread.id = util::GenerateUuid();
  thread.kind = ThreadKind::Group;
  thread.channel = ThreadChannel::None;
  thread.group_id = group_id;
  thread.participant_contact_ids = participant_contact_ids;
  thread.title = title;
  thread.encrypted = true;
  thread.updated_at = util::NowUnixMs();
  Thread saved = UpsertThreadLocked(thread);
  groups_[group_id] = GroupTargetRow{saved.id, Numbering{}};
  return saved;
}

Roe<std::vector<ThreadMessage>> InMemoryConversationStore::GetMessages(const std::string& thread_id) const {
  std::lock_guard lock(mutex_);
  auto rows = messages_.find(thread_id);
  return rows == messages_.end() ? std::vector<ThreadMessage>{} : rows->second;
}

Roe<std::vector<ThreadMessage>> InMemoryConversationStore::GetMessagesPage(const std::string& thread_id,
                                                                           std::optional<int64_t> before_display_order,
                                                                           size_t limit) const {
  std::lock_guard lock(mutex_);
  std::vector<ThreadMessage> page;
  auto rows = messages_.find(thread_id);
  if (rows == messages_.end()) {
    return page;
  }
  // The newest `limit` (below `before_display_order`), in ascending order — as SQLite's DESC + reverse.
  for (auto it = rows->second.rbegin(); it != rows->second.rend() && page.size() < limit; ++it) {
    if (!before_display_order || it->display_order < *before_display_order) {
      page.push_back(*it);
    }
  }
  std::reverse(page.begin(), page.end());
  return page;
}

Roe<std::vector<ThreadMessage>> InMemoryConversationStore::GetMessagesForContext(
    const std::string& thread_id, const ContextBudget& /*budget*/) const {
  return GetMessages(thread_id);
}

Roe<int64_t> InMemoryConversationStore::CountContextEligibleMessagesAfter(const std::string& thread_id,
                                                                          int64_t after_display_order) const {
  auto after = GetContextEligibleMessagesAfter(thread_id, after_display_order);
  if (!after) {
    return after.error();
  }
  return static_cast<int64_t>(after->size());
}

Roe<int64_t> InMemoryConversationStore::CountAnnotationsForTarget(const std::string& thread_id,
                                                                  const std::string& target_message_id) const {
  auto annotations = GetAnnotationsForTarget(thread_id, target_message_id);
  if (!annotations) {
    return annotations.error();
  }
  return static_cast<int64_t>(annotations->size());
}

Roe<std::vector<ThreadMessage>> InMemoryConversationStore::GetContextEligibleMessagesAfter(
    const std::string& thread_id, int64_t after_display_order) const {
  std::lock_guard lock(mutex_);
  std::vector<ThreadMessage> out;
  if (auto rows = messages_.find(thread_id); rows != messages_.end()) {
    for (const ThreadMessage& row : rows->second) {
      if (row.display_order > after_display_order) {
        out.push_back(row);
      }
    }
  }
  return out;
}

Roe<ThreadMessage> InMemoryConversationStore::AppendMessage(const ThreadMessage& message) {
  std::lock_guard lock(mutex_);
  return AppendMessageLocked(message);
}

Roe<ThreadMessage> InMemoryConversationStore::InsertMessageBefore(const ThreadMessage& message,
                                                                  const std::string& next_id) {
  std::lock_guard lock(mutex_);
  return AppendMessageLocked(message, next_id);
}

Roe<bool> InMemoryConversationStore::UpdateMessage(const ThreadMessage& message) {
  std::lock_guard lock(mutex_);
  return UpdateMessageLocked(message);
}

Roe<ThreadMessage> InMemoryConversationStore::UpsertMessage(const ThreadMessage& message) {
  std::lock_guard lock(mutex_);
  if (UpdateMessageLocked(message)) {
    return message;
  }
  return AppendMessageLocked(message);
}

bool InMemoryConversationStore::UpdateMessageLocked(const ThreadMessage& message) {
  auto rows = messages_.find(message.thread_id);
  if (rows == messages_.end()) {
    return false;
  }
  for (ThreadMessage& row : rows->second) {
    if (row.id == message.id) {
      const int64_t order = row.display_order; // keeps its place in the thread
      const int64_t received_at = row.received_at;
      const bool queued_again =
          row.delivery != MessageDelivery::Pending && message.delivery == MessageDelivery::Pending;
      row = message;
      row.display_order = order;
      row.received_at = received_at;
      if (message.delivery != MessageDelivery::Pending) {
        std::erase_if(outbox_, [&](const auto& entry) { return entry.first == message.id; });
      } else if (queued_again && message.relay_visible &&
                 std::none_of(outbox_.begin(), outbox_.end(),
                              [&](const auto& entry) { return entry.first == message.id; })) {
        outbox_.emplace_back(message.id, message.thread_id); // as SQLite's UpdateMessageDelivery
      }
      return true;
    }
  }
  return false;
}

Roe<bool> InMemoryConversationStore::HasMessageId(const std::string& thread_id, const std::string& message_id) const {
  std::lock_guard lock(mutex_);
  if (auto rows = messages_.find(thread_id); rows != messages_.end()) {
    for (const ThreadMessage& row : rows->second) {
      if (row.id == message_id) {
        return true;
      }
    }
  }
  return false;
}

Roe<bool> InMemoryConversationStore::WasMessageRemoved(const std::string& sender, const std::string& message_id) const {
  std::lock_guard lock(mutex_);
  return removed_.count({sender, message_id}) > 0;
}

void InMemoryConversationStore::ForgetRemovedIds() {
  std::lock_guard lock(mutex_);
  removed_.clear();
}

void InMemoryConversationStore::RememberRemovedLocked(const std::string& thread_id) {
  const auto thread = threads_.find(thread_id);
  if (thread == threads_.end()) {
    return;
  }
  const bool from_others = thread->second.kind == ThreadKind::Group ||
                           (thread->second.kind == ThreadKind::Direct && ThreadChannelIsE2e(thread->second.channel));
  if (!from_others) {
    return;
  }
  if (auto rows = messages_.find(thread_id); rows != messages_.end()) {
    for (const ThreadMessage& row : rows->second) {
      const std::string sender = RemovedMessageSenderOfRow(thread->second, row.sender_contact_id);
      removed_.insert({sender, row.id});
      if (const auto withdrawn = WithdrawnBy(row)) {
        removed_.insert({sender, *withdrawn});
      }
      if (const auto edited = EditedBy(row); edited && PrivateNumberingLocked(thread_id)) {
        removed_.insert({sender, *edited});
      }
    }
  }
}

Roe<void> InMemoryConversationStore::ClearMessages(const std::string& thread_id, const ClearMessagesOptions& options) {
  std::lock_guard lock(mutex_);
  RememberRemovedLocked(thread_id);
  RaiseFloorLocked(thread_id);
  messages_.erase(thread_id);
  std::erase_if(outbox_, [&](const auto& entry) { return entry.second == thread_id; });
  if (options.forget_memory) {
    memory_.erase(thread_id);
  }
  return {};
}

Roe<std::vector<ThreadMessage>> InMemoryConversationStore::ExportMessagesUpTo(
    const std::string& thread_id, const std::optional<std::string>& max_message_id) const {
  auto messages = GetMessages(thread_id);
  if (!messages) {
    return messages.error();
  }
  std::vector<ThreadMessage> exported;
  for (const ThreadMessage& message : *messages) {
    if (message.content_type != ChatContentType::Deleted) {
      exported.push_back(message);
    }
    if (max_message_id && message.id == *max_message_id) {
      break;
    }
  }
  return exported;
}

Roe<std::optional<ConversationSummary>> InMemoryConversationStore::GetThreadMemory(const std::string& thread_id) const {
  std::lock_guard lock(mutex_);
  auto summary = memory_.find(thread_id);
  if (summary == memory_.end()) {
    return std::optional<ConversationSummary>();
  }
  return std::optional<ConversationSummary>(summary->second);
}

Roe<void> InMemoryConversationStore::SetThreadMemory(const std::string& thread_id, const ConversationSummary& summary) {
  std::lock_guard lock(mutex_);
  memory_[thread_id] = summary;
  return {};
}

Roe<void> InMemoryConversationStore::ClearThreadMemory(const std::string& thread_id) {
  std::lock_guard lock(mutex_);
  memory_.erase(thread_id);
  return {};
}

Roe<uint64_t> InMemoryConversationStore::AllocateSenderSeq(const std::string& thread_id) {
  std::lock_guard lock(mutex_);
  if (threads_.find(thread_id) == threads_.end()) {
    return Error("Thread not found");
  }
  Numbering* numbering = NumberingLocked(thread_id);
  if (!numbering) {
    return Error("No chat target for thread");
  }
  return numbering->next_outgoing_seq++;
}

Roe<uint32_t> InMemoryConversationStore::GetChatTargetSessionEpoch(const std::string& thread_id) const {
  std::lock_guard lock(mutex_);
  if (threads_.find(thread_id) == threads_.end()) {
    return Error("Thread not found");
  }
  const Numbering* numbering = NumberingLocked(thread_id);
  if (!numbering) {
    return Error("No chat target for thread");
  }
  return numbering->session_epoch;
}

Roe<std::vector<ThreadMessage>> InMemoryConversationStore::GetMessagesBySeqRange(const std::string& thread_id,
                                                                                 const SeqRangeQuery& query) const {
  auto messages = GetMessages(thread_id);
  if (!messages) {
    return messages.error();
  }
  std::vector<ThreadMessage> out;
  for (const ThreadMessage& message : *messages) {
    // As SQLite's: the owner's relay-visible rows in that epoch, by the device (none: rows with none).
    if (!message.relay_visible || !message.sender_seq || message.session_epoch != query.session_epoch ||
        message.sender_contact_id != query.seq_owner_contact_id ||
        message.sender_device.value_or(std::string()) != query.sender_device) {
      continue;
    }
    if ((query.min_sender_seq && *message.sender_seq < *query.min_sender_seq) ||
        (query.max_sender_seq && *message.sender_seq > *query.max_sender_seq)) {
      continue;
    }
    out.push_back(message);
  }
  std::sort(out.begin(), out.end(), [&](const ThreadMessage& a, const ThreadMessage& b) {
    return query.ascending ? *a.sender_seq < *b.sender_seq : *a.sender_seq > *b.sender_seq;
  });
  if (out.size() > query.limit) {
    out.resize(query.limit);
  }
  return out;
}

Roe<PeerSyncState> InMemoryConversationStore::GetPeerSyncState(const std::string& thread_id, uint32_t session_epoch,
                                                               const std::string& sender_device) const {
  std::lock_guard lock(mutex_);
  auto state = sync_.find({thread_id, session_epoch, sender_device});
  PeerSyncState out = state == sync_.end() ? PeerSyncState{} : state->second;
  const Numbering* numbering = const_cast<InMemoryConversationStore*>(this)->PrivateNumberingLocked(thread_id);
  if (numbering && numbering->session_epoch == session_epoch) {
    out.history_floor_seq = numbering->history_floor_seq;
  }
  return out;
}

Roe<void> InMemoryConversationStore::SetPeerSyncState(const std::string& thread_id, uint32_t session_epoch,
                                                      const PeerSyncState& state, const std::string& sender_device) {
  std::lock_guard lock(mutex_);
  sync_[{thread_id, session_epoch, sender_device}] = state;
  if (Numbering* numbering = PrivateNumberingLocked(thread_id);
      numbering && numbering->session_epoch == session_epoch) {
    if (state.history_floor_seq > numbering->history_floor_seq) {
      numbering->history_floor_seq = numbering->closed_seq = state.history_floor_seq;
    }
  }
  return {};
}

Roe<RemovedAtSeq> InMemoryConversationStore::GetRemovedAtSeq(const std::string& thread_id, const uint32_t session_epoch,
                                                             const uint64_t sender_seq) const {
  std::lock_guard lock(mutex_);
  const Numbering* numbering = const_cast<InMemoryConversationStore*>(this)->PrivateNumberingLocked(thread_id);
  if (!numbering || numbering->session_epoch != session_epoch || sender_seq > numbering->history_floor_seq ||
      sender_seq <= numbering->closed_seq) {
    return RemovedAtSeq{};
  }
  const auto digest = numbering->removed_digests.find(sender_seq);
  return RemovedAtSeq{
      .closed = false,
      .digest = digest == numbering->removed_digests.end() ? std::nullopt : std::optional<uint64_t>(digest->second)};
}

Roe<void> InMemoryConversationStore::CancelOldEpochPending(const std::string& thread_id, uint32_t old_session_epoch) {
  std::lock_guard lock(mutex_);
  CancelOldEpochPendingLocked(thread_id, old_session_epoch);
  return {};
}

void InMemoryConversationStore::CancelOldEpochPendingLocked(const std::string& thread_id, uint32_t old_session_epoch) {
  auto rows = messages_.find(thread_id);
  if (rows == messages_.end()) {
    return;
  }
  std::erase_if(rows->second, [&](const ThreadMessage& row) {
    const bool cancelled = row.relay_visible && row.session_epoch == old_session_epoch &&
                           (row.delivery == MessageDelivery::Pending || row.delivery == MessageDelivery::Failed);
    if (cancelled) {
      std::erase_if(outbox_, [&](const auto& entry) { return entry.first == row.id; });
    }
    return cancelled;
  });
}

Roe<bool> InMemoryConversationStore::RemoveUnsentMessage(const std::string& thread_id, const std::string& message_id) {
  std::lock_guard lock(mutex_);
  auto rows = messages_.find(thread_id);
  if (rows == messages_.end()) {
    return false;
  }
  const auto unsent = std::find_if(rows->second.begin(), rows->second.end(), [&](const ThreadMessage& row) {
    return row.id == message_id && row.sender_contact_id == kLocalSelfContactId && row.relay_visible &&
           (row.delivery == MessageDelivery::Pending || row.delivery == MessageDelivery::Failed);
  });
  if (unsent == rows->second.end()) {
    return false;
  }
  const std::string notice = SendFailureRowId(message_id, "");
  const std::string group_notice = SendFailureRowId(message_id, kGroupMembersMissedWire);
  std::erase_if(rows->second, [&](const ThreadMessage& row) {
    return row.id == message_id || row.id == notice || row.id == group_notice;
  });
  std::erase_if(outbox_, [&](const auto& entry) { return entry.first == message_id; });
  return true;
}

Roe<void> InMemoryConversationStore::AdoptChatTargetEpoch(const std::string& thread_id, uint32_t new_session_epoch) {
  std::lock_guard lock(mutex_);
  Numbering* numbering = NumberingLocked(thread_id);
  if (!numbering) {
    return Error("No chat target for thread");
  }
  MoveToEpoch(*numbering, new_session_epoch);
  numbering->next_outgoing_seq = 1;
  return {};
}

Roe<ThreadMessage> InMemoryConversationStore::AppendMessageWithPassiveEpochAdopt(const ThreadMessage& message,
                                                                                 uint32_t old_session_epoch,
                                                                                 uint32_t new_session_epoch,
                                                                                 const PeerSyncState& new_sync_state) {
  std::lock_guard lock(mutex_);
  if (Numbering* numbering = NumberingLocked(message.thread_id)) {
    MoveToEpoch(*numbering, new_session_epoch);
    numbering->next_outgoing_seq = 1;
  }
  CancelOldEpochPendingLocked(message.thread_id, old_session_epoch);
  sync_[{message.thread_id, new_session_epoch, message.sender_device.value_or(std::string())}] = new_sync_state;
  return AppendMessageLocked(message);
}

Roe<uint32_t> InMemoryConversationStore::BumpLocalChatTargetEpoch(const std::string& thread_id) {
  std::lock_guard lock(mutex_);
  Numbering* numbering = NumberingLocked(thread_id);
  if (!numbering) {
    return Error("No chat target for thread");
  }
  CancelOldEpochPendingLocked(thread_id, numbering->session_epoch);
  numbering->next_outgoing_seq = 1;
  MoveToEpoch(*numbering, numbering->session_epoch + 1);
  return numbering->session_epoch;
}

Roe<void> InMemoryConversationStore::ReconcileOutbox() {
  std::lock_guard lock(mutex_);
  // As SQLite's: a row whose message is gone or no longer pending leaves; a pending direct or group message missing one
  // gets it.
  std::erase_if(outbox_, [&](const auto& entry) {
    auto rows = messages_.find(entry.second);
    if (rows == messages_.end()) {
      return true;
    }
    auto message = std::find_if(rows->second.begin(), rows->second.end(),
                                [&](const ThreadMessage& row) { return row.id == entry.first; });
    return message == rows->second.end() || message->delivery != MessageDelivery::Pending;
  });
  for (const auto& [thread_id, thread] : threads_) {
    if (thread.kind != ThreadKind::Direct && thread.kind != ThreadKind::Group) {
      continue;
    }
    if (auto rows = messages_.find(thread_id); rows != messages_.end()) {
      for (const ThreadMessage& message : rows->second) {
        const bool queued =
            std::any_of(outbox_.begin(), outbox_.end(), [&](const auto& entry) { return entry.first == message.id; });
        if (message.delivery == MessageDelivery::Pending && message.relay_visible && !queued) {
          outbox_.emplace_back(message.id, thread_id);
        }
      }
    }
  }
  return {};
}

Roe<std::vector<std::pair<std::string, std::string>>> InMemoryConversationStore::ListPendingOutbox() const {
  std::lock_guard lock(mutex_);
  return outbox_;
}

Roe<std::optional<PeerSessionRecord>> InMemoryConversationStore::Load(const PeerSessionKey& key) const {
  std::lock_guard lock(mutex_);
  if (!key.peer_device.empty()) {
    auto device = devices_.find(DeviceKeyOf(key));
    if (device == devices_.end()) {
      return std::optional<PeerSessionRecord>();
    }
    return std::optional<PeerSessionRecord>(device->second.session);
  }
  const ChatTargetRow* row = const_cast<InMemoryConversationStore*>(this)->TargetLocked(TargetOf(key));
  if (!row) {
    return std::optional<PeerSessionRecord>();
  }
  // A thread's row without a session yet still answers, with no key (as SQLite's chat_targets row does).
  PeerSessionRecord record = row->session.value_or(PeerSessionRecord{});
  record.key = key;
  record.session_epoch = row->numbering.session_epoch;
  return std::optional<PeerSessionRecord>(record);
}

Roe<std::vector<PeerSessionRecord>> InMemoryConversationStore::List() const {
  std::lock_guard lock(mutex_);
  std::vector<PeerSessionRecord> out;
  for (const ChatTargetRow& row : targets_) {
    if (row.session && HasKeyMaterial(*row.session)) {
      PeerSessionRecord record = *row.session;
      record.session_epoch = row.numbering.session_epoch;
      out.push_back(record);
    }
  }
  for (const auto& [key, device] : devices_) {
    if (HasKeyMaterial(device.session)) {
      out.push_back(device.session);
    }
  }
  return out;
}

Roe<void> InMemoryConversationStore::Save(const PeerSessionRecord& record) {
  std::lock_guard lock(mutex_);
  if (!record.key.peer_device.empty()) {
    DeviceSessionRow& device = devices_[DeviceKeyOf(record.key)];
    if (device.session.session_epoch != record.session_epoch) {
      device.next_outgoing_seq = 1; // a new epoch numbers from 1
    }
    device.session = record;
    return {};
  }
  const DirectChatTarget target = TargetOf(record.key);
  ChatTargetRow* row = TargetLocked(target);
  if (!row) {
    targets_.push_back(ChatTargetRow{});
    row = &targets_.back();
    row->target = target;
  }
  row->session = record;
  MoveToEpoch(row->numbering, record.session_epoch);
  return {};
}

Roe<uint64_t> InMemoryConversationStore::AllocateSenderSeq(const PeerSessionKey& key) {
  if (key.peer_device.empty()) {
    return Error("AllocateSenderSeq: a device-pair session only (the account's numbering is the thread's)");
  }
  std::lock_guard lock(mutex_);
  auto device = devices_.find(DeviceKeyOf(key));
  if (device == devices_.end()) {
    return Error("No device session to number in");
  }
  return device->second.next_outgoing_seq++;
}

void InMemoryConversationStore::SetGroupTarget(const std::string& group_id, const std::string& thread_id,
                                               uint32_t session_epoch, uint64_t next_outgoing_seq) {
  std::lock_guard lock(mutex_);
  groups_[group_id] = GroupTargetRow{thread_id, Numbering{session_epoch, next_outgoing_seq}};
}

void InMemoryConversationStore::ClearGroupTarget(const std::string& group_id) {
  std::lock_guard lock(mutex_);
  groups_.erase(group_id);
}

void InMemoryConversationStore::ClearGroupTargetsOfThread(const std::string& thread_id) {
  std::lock_guard lock(mutex_);
  std::erase_if(groups_, [&](const auto& entry) { return entry.second.thread_id == thread_id; });
}

std::optional<std::string> InMemoryConversationStore::GroupTargetThread(const std::string& group_id) const {
  std::lock_guard lock(mutex_);
  auto group = groups_.find(group_id);
  return group == groups_.end() ? std::nullopt : std::optional<std::string>(group->second.thread_id);
}

Roe<uint64_t> InMemoryConversationStore::AllocateGroupSeq(const std::string& group_id) {
  std::lock_guard lock(mutex_);
  auto group = groups_.find(group_id);
  if (group == groups_.end()) {
    return Error("No group target for group_id");
  }
  return group->second.numbering.next_outgoing_seq++;
}

Roe<uint32_t> InMemoryConversationStore::GroupEpoch(const std::string& group_id) const {
  std::lock_guard lock(mutex_);
  auto group = groups_.find(group_id);
  if (group == groups_.end()) {
    return Error("No group target");
  }
  return group->second.numbering.session_epoch;
}

Roe<void> InMemoryConversationStore::SetGroupEpoch(const std::string& group_id, uint32_t session_epoch) {
  std::lock_guard lock(mutex_);
  auto group = groups_.find(group_id);
  if (group != groups_.end()) {
    group->second.numbering = Numbering{session_epoch, 1};
  }
  return {};
}

} // namespace pp::conversation
