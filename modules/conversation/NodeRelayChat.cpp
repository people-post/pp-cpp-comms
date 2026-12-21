#include "conversation/NodeRelayChat.h"

#include "conversation/LiveSessionConversation.h"
#include "core/people/types/DirectoryJson.h"
#include "delivery/RelayPayLines.h"
#include "delivery/types/ThreadChannel.h"

#include "common/Logger.h"
#include "common/Utilities.h"

#include <utility>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {

namespace {

auto Log() {
  return logging::getLogger("NodeRelayChat");
}

/** How many of a chat's newest rows are searched for an invite's lines. */
constexpr size_t kSearchedRows = 500;

} // namespace

NodeRelayChat::NodeRelayChat(IThreadStore& store, const IContactBook& contacts, Ports ports)
    : store_(store), contacts_(contacts), ports_(std::move(ports)) {}

int64_t NodeRelayChat::Now() const {
  return ports_.now_ms ? ports_.now_ms() : util::NowUnixMs();
}

void NodeRelayChat::Changed(const std::string& thread_id) const {
  if (ports_.changed) {
    ports_.changed(thread_id);
  }
}

Roe<void> NodeRelayChat::Open(const std::string& account, const ThreadMessage& message) {
  if (!ports_.send) {
    return Error("relay invite: messaging is not up");
  }
  auto thread = ResolveSessionThread(store_, contacts_, account, std::nullopt);
  if (!thread) {
    return thread.error();
  }
  if (!*thread) {
    return Error("relay invite: no chat with the account");
  }
  SendRelayOptions options;
  options.generation = "system";
  options.content_type = ChatContentType::System;
  options.payload_json = message.payload_json;
  options.update_preview = true;
  options.wake = true; // the opening is news for its invitee
  auto sent = ports_.send(**thread, message.text, options);
  if (!sent) {
    return sent.error();
  }
  return {};
}

void NodeRelayChat::Mark(const std::string& account, const RelayId& relay_id, const std::string& invitee,
                         const relay_invite::LineState state) {
  std::vector<std::string> changed;
  for (const ThreadChannel channel : {ThreadChannel::E2e, ThreadChannel::E2ePublic}) {
    DirectChatTarget target;
    target.peer_identity_kind = ContactIdKindToString(mesh::ContactIdKind::Account);
    target.peer_identity_value = account;
    target.channel = channel;
    auto thread = store_.FindDirectThread(target);
    if (!thread || !*thread) {
      continue;
    }
    auto messages = store_.GetMessagesPage((*thread)->id, std::nullopt, kSearchedRows);
    if (!messages) {
      continue;
    }
    bool any = false;
    for (ThreadMessage& message : *messages) {
      if (!relay_invite::Mark(message, relay_id, invitee, state)) {
        continue;
      }
      if (auto updated = store_.UpdateMessage(message); !updated) {
        Log().warning << "invite line not marked: " << updated.error().message;
        continue;
      }
      any = true;
    }
    if (any) {
      changed.push_back((*thread)->id);
    }
  }
  for (const std::string& thread_id : changed) {
    Changed(thread_id);
  }
}

std::optional<std::pair<std::string, std::string>> NodeRelayChat::ChatFor(const RelayId& relay_id) const {
  const auto owner = ports_.owner_of ? ports_.owner_of(relay_id) : std::nullopt;
  if (!owner || owner->empty()) {
    return std::nullopt; // ours, or not known: no chat to write in
  }
  auto thread = ResolveSessionThread(store_, contacts_, *owner, std::nullopt);
  if (!thread || !*thread) {
    return std::nullopt;
  }
  return std::make_pair(**thread, *owner);
}

bool NodeRelayChat::Keep(ThreadMessage line, const std::string& owner) {
  line.text = relay_pay_line::Line(line, owner).value_or(std::string()); // the stored text names the account
  auto kept = store_.GetMessage(line.thread_id, line.id);
  if (kept && *kept) {
    if (relay_pay_line::ShowsTheSame(**kept, line)) {
      return false; // a fact the chat holds: nothing written
    }
    ThreadMessage updated = **kept; // a card whose quote moved: in place, where it stands
    updated.payload_json = line.payload_json;
    updated.chat_actions = line.chat_actions;
    updated.text = line.text;
    if (auto done = store_.UpdateMessage(updated); !done) {
      Log().warning << "relay pay line not updated: " << done.error().message;
      return false;
    }
    return true;
  }
  if (auto appended = store_.AppendMessage(line); !appended) {
    Log().warning << "relay pay line not kept: " << appended.error().message;
    return false;
  }
  return true;
}

void NodeRelayChat::NotePayment(const RelayId& relay_id, const RelayPayQuote& quote, const bool payable) {
  const auto chat = ChatFor(relay_id);
  if (!chat) {
    return;
  }
  bool wrote = false;
  {
    std::lock_guard lock(mu_);
    for (ThreadMessage& line : relay_pay_line::PayLines(chat->first, relay_id, chat->second, quote, payable, Now())) {
      wrote = Keep(std::move(line), chat->second) || wrote;
    }
  }
  if (wrote) {
    Changed(chat->first);
  }
}

void NodeRelayChat::NoteOffers(const RelayId& relay_id, const RelayOffersAnswer& answer) {
  const auto chat = ChatFor(relay_id);
  if (!chat) {
    return;
  }
  bool wrote = false;
  {
    std::lock_guard lock(mu_);
    if (auto line = relay_pay_line::StopsLine(chat->first, relay_id, chat->second, answer.end, Now())) {
      wrote = Keep(std::move(*line), chat->second);
    }
  }
  if (wrote) {
    Changed(chat->first);
  }
}

} // namespace pp::conversation
