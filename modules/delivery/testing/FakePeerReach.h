#pragma once

// Reaching peers directly, in memory, for records' tests (never linked into an app or a serving node).

#include "delivery/IPeerReach.h"

#include "core/people/ContactTypes.h"

#include <map>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {

/** Reaches and links what the test says; keeps the chat events and the contacts it was told, in order. */
class FakePeerReach final : public IPeerReach {
public:
  void SetReaches(const std::string& key, bool reaches) {
    std::lock_guard lock(mu_);
    Set(reaches_, key, reaches);
  }
  void SetLinked(const std::string& device, bool linked) {
    std::lock_guard lock(mu_);
    Set(linked_, device, linked);
  }
  void SetLink(const std::string& key, PeerLink link) {
    std::lock_guard lock(mu_);
    links_[key] = std::move(link);
  }
  std::vector<std::pair<std::string, DirectChatEvent>> ChatEvents() const {
    std::lock_guard lock(mu_);
    return chat_events_;
  }
  /** The contacts noted, by their ids. */
  std::vector<std::string> ContactsNoted() const {
    std::lock_guard lock(mu_);
    return contacts_;
  }

  bool Reaches(const std::string& key) const override {
    std::lock_guard lock(mu_);
    return reaches_.count(key) != 0;
  }
  bool Linked(const std::string& device) const override {
    std::lock_guard lock(mu_);
    return linked_.count(device) != 0;
  }
  PeerLink LinkOf(const std::string& key) const override {
    std::lock_guard lock(mu_);
    const auto it = links_.find(key);
    return it == links_.end() ? PeerLink{} : it->second;
  }
  void NoteDirectChat(const std::string& peer_key, DirectChatEvent event) override {
    std::lock_guard lock(mu_);
    chat_events_.emplace_back(peer_key, event);
  }
  void NoteContact(const Contact& contact) override {
    std::lock_guard lock(mu_);
    contacts_.push_back(contact.id);
  }

private:
  static void Set(std::set<std::string>& set, const std::string& key, bool on) {
    if (on) {
      set.insert(key);
    } else {
      set.erase(key);
    }
  }

  mutable std::mutex mu_;
  std::set<std::string> reaches_;
  std::set<std::string> linked_;
  std::map<std::string, PeerLink> links_;
  std::vector<std::pair<std::string, DirectChatEvent>> chat_events_;
  std::vector<std::string> contacts_;
};

} // namespace pp::delivery
