#pragma once

#include "calls/ICallChats.h"

#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls {

/** The chats a test puts here. */
class FakeCallChats final : public ICallChats {
public:
  void Put(const CallChat& chat) {
    std::lock_guard lock(mutex_);
    chats_[chat.id] = chat;
  }
  /** The user deleted the chat: ChatOf finds none. */
  void Forget(const std::string& chat_id) {
    std::lock_guard lock(mutex_);
    chats_.erase(chat_id);
  }
  Roe<std::optional<CallChat>> ChatOf(const std::string& chat_id) const override {
    std::lock_guard lock(mutex_);
    const auto found = chats_.find(chat_id);
    return found == chats_.end() ? std::optional<CallChat>() : std::optional<CallChat>(found->second);
  }
  /** The chat of `group_id`; none: none was put here. */
  std::optional<std::string> GroupChat(const std::string& group_id) const {
    std::lock_guard lock(mutex_);
    for (const auto& [id, chat] : chats_) {
      if (chat.Group() && *chat.Group() == group_id) {
        return id;
      }
    }
    return std::nullopt;
  }

private:
  mutable std::mutex mutex_;
  std::map<std::string, CallChat> chats_;
};

/**
 * The conversation of a call for tests: the pair's chat is "dm:" + the peer; a group's chat, its members, its standings and
 * its copies are what the test answers.
 */
class FakeCallConversation final : public ICallConversation {
public:
  /** A group's chat here; unset or none: none. */
  std::function<std::optional<std::string>(const std::string& group_id)> group_chat;
  /** Who is in a group now; unset: no roster held. */
  std::function<std::optional<std::set<std::string>>(const std::string& group_id)> group_members;
  /** Where an account stands in a group's call; unset or none: unknown, as with no roster for the group. */
  std::function<std::optional<CallGroupStanding>(const std::string& group_id, const std::string& account)> standing;
  /** This device's copy of a group; unset or none: no roster held. */
  std::function<std::optional<CallGroupCopy>(const std::string& group_id)> copy;
  /** A peer's copy against ours; unset: Unknown. Each call is kept (Noted). */
  std::function<CallGroupCopyOrder(const std::string& group_id, const CallGroupCopy& theirs, const std::string& peer)>
      compare;
  struct NotedCopy {
    std::string group_id;
    CallGroupCopy theirs;
    std::string peer;
  };
  /** The copies noted so far (any thread). */
  std::vector<NotedCopy> Noted() const {
    std::lock_guard lock(mutex_);
    return noted_;
  }

  Roe<std::optional<std::string>> ChatFor(const std::string& peer,
                                          const std::optional<std::string>& group_id) override {
    if (group_id && !group_id->empty()) {
      return group_chat ? group_chat(*group_id) : std::nullopt;
    }
    if (peer.empty()) {
      return Error("Peer identity required");
    }
    return std::optional<std::string>("dm:" + peer);
  }
  std::optional<std::set<std::string>> GroupMembers(const std::string& group_id) const override {
    return group_members ? group_members(group_id) : std::nullopt;
  }
  std::optional<CallGroupStanding> StandingIn(const std::string& group_id, const std::string& account) const override {
    return standing ? standing(group_id, account) : std::nullopt;
  }
  std::optional<CallGroupCopy> CopyOf(const std::string& group_id) const override {
    return copy ? copy(group_id) : std::nullopt;
  }
  CallGroupCopyOrder NoteCopy(const std::string& group_id, const CallGroupCopy& theirs,
                              const std::string& peer) override {
    {
      std::lock_guard lock(mutex_);
      noted_.push_back({group_id, theirs, peer});
    }
    return compare ? compare(group_id, theirs, peer) : CallGroupCopyOrder::Unknown;
  }

private:
  mutable std::mutex mutex_;
  std::vector<NotedCopy> noted_;
};

} // namespace pp::calls
