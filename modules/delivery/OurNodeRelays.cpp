#include "delivery/OurNodeRelays.h"

#include "core/net/RelayLink.h"

#include "core/base/BoundedRead.h"
#include "core/types/PlatformLimits.h"

#include "common/AtomicFileWrite.h"
#include "common/LogText.h"
#include "common/Logger.h"
#include "common/ValueJson.h"
#include "mesh/types/RelayNames.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <limits>
#include <utility>
#include "delivery/types/Names.h"

namespace pp::delivery {

namespace {

constexpr int64_t kFileVersion = 1;
constexpr char kKeyPrefix[] = "node-relay:";

std::filesystem::path ListPath(const std::string& profile_data_dir) {
  return std::filesystem::path(profile_data_dir) / "our_node_relays.json";
}

// The registration record as our_relays.json writes it (core's OurRelaysStore): the same words, so the page reads both.
const char* StateName(const RelayRegistrationRecord::State state) {
  switch (state) {
    case RelayRegistrationRecord::State::Registered:
      return "registered";
    case RelayRegistrationRecord::State::Failed:
      return "failed";
    case RelayRegistrationRecord::State::NotRegistered:
      return "not_registered";
    case RelayRegistrationRecord::State::Expired:
      return "expired";
    case RelayRegistrationRecord::State::Unknown:
      break;
  }
  return "unknown";
}

RelayRegistrationRecord::State StateFromName(const std::string& name) {
  for (const auto state : {RelayRegistrationRecord::State::Registered, RelayRegistrationRecord::State::Failed,
                           RelayRegistrationRecord::State::NotRegistered, RelayRegistrationRecord::State::Expired}) {
    if (name == StateName(state)) {
      return state;
    }
  }
  return RelayRegistrationRecord::State::Unknown;
}

Object RecordToObject(const RelayRegistrationRecord& record) {
  Object out;
  out.set("state", std::string(StateName(record.state)));
  if (!record.reason.empty()) {
    out.set("reason", record.reason);
  }
  if (!record.expires_at.empty()) {
    out.set("expires_at", record.expires_at);
  }
  if (record.card_issued_at > 0) {
    out.set("card_issued_at", record.card_issued_at);
  }
  if (!record.registration_id.empty()) {
    out.set("registration_id", record.registration_id);
  }
  if (record.at_ms > 0) {
    out.set("at_ms", record.at_ms);
  }
  return out;
}

RelayRegistrationRecord RecordFromObject(const Object& object) {
  return RelayRegistrationRecord{.state = StateFromName(object.getString("state").value_or("")),
                                 .reason = object.getString("reason").value_or(""),
                                 .expires_at = object.getString("expires_at").value_or(""),
                                 .card_issued_at = object.getIf<int64_t>("card_issued_at").value_or(0),
                                 .registration_id = object.getString("registration_id").value_or(""),
                                 .at_ms = object.getIf<int64_t>("at_ms").value_or(0)};
}

Error ListError(const RelayListProblem problem) {
  return Error(RelayListProblemCode(problem));
}

} // namespace

std::string NodeRelayKey(const RelayId& relay_id) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string key = kKeyPrefix;
  for (const uint8_t byte : relay_id.raw()) {
    key += kHex[byte >> 4];
    key += kHex[byte & 0x0f];
  }
  return key;
}

bool IsNodeRelayKey(const std::string& key) {
  return key.rfind(kKeyPrefix, 0) == 0;
}

std::string RelayKeyForLog(const std::string& key) {
  if (!IsNodeRelayKey(key)) {
    return key;
  }
  return logging::LogId(key);
}

const OurNodeRelay* OurNodeRelaysList::Find(const RelayId& relay_id) const {
  const auto it = std::find_if(relays.begin(), relays.end(),
                               [&relay_id](const OurNodeRelay& relay) { return relay.relay_id == relay_id; });
  return it == relays.end() ? nullptr : &*it;
}

const OurNodeRelay* OurNodeRelaysList::FindKey(const std::string& key) const {
  const auto it = std::find_if(relays.begin(), relays.end(),
                               [&key](const OurNodeRelay& relay) { return NodeRelayKey(relay.relay_id) == key; });
  return it == relays.end() ? nullptr : &*it;
}

std::vector<AmpRelay> OurNodeRelaysList::CardEntries() const {
  std::vector<AmpRelay> entries;
  for (const OurNodeRelay& relay : relays) {
    entries.push_back(AmpRelay{.relay_id = relay.relay_id, .hints = relay.addrs});
  }
  return entries;
}

std::vector<RelayId> OurNodeRelaysList::OwnedBy(const std::string& account_id) const {
  std::vector<RelayId> owned;
  for (const OurNodeRelay& relay : relays) {
    if (!account_id.empty() && relay.owner == account_id) {
      owned.push_back(relay.relay_id);
    }
  }
  return owned;
}

const ReceivedInvite* OurNodeRelaysList::InviteTo(const RelayId& relay_id) const {
  const auto it = std::find_if(received.begin(), received.end(),
                               [&relay_id](const ReceivedInvite& r) { return r.invite.relay_id == relay_id; });
  return it == received.end() ? nullptr : &*it;
}

std::optional<int64_t> OurNodeRelaysList::RevokedThrough(const RelayId& relay_id) const {
  const OurNodeRelay* const relay = Find(relay_id);
  if (relay == nullptr || relay->joined_by == 0) {
    return std::nullopt;
  }
  return relay->joined_by.value_or(std::numeric_limits<int64_t>::max());
}

Roe<OurNodeRelaysList> WithNodeRelayAdded(const OurNodeRelaysList& list, OurNodeRelay relay) {
  if (relay.relay_id.empty() || relay.peer_id.empty()) {
    return Error(kRelayLinkUnreadable);
  }
  if (list.Find(relay.relay_id) != nullptr) {
    return ListError(RelayListProblem::AlreadyListed);
  }
  if (list.relays.size() >= kMaxOurNodeRelays) {
    return ListError(RelayListProblem::Full);
  }
  OurNodeRelaysList next = list;
  next.relays.push_back(std::move(relay));
  return next;
}

Roe<OurNodeRelaysList> WithNodeRelayRemoved(const OurNodeRelaysList& list, const RelayId& relay_id) {
  if (list.Find(relay_id) == nullptr) {
    return ListError(RelayListProblem::NotListed);
  }
  OurNodeRelaysList next = list;
  std::erase_if(next.relays, [&relay_id](const OurNodeRelay& relay) { return relay.relay_id == relay_id; });
  std::erase_if(next.issued, [&relay_id](const IssuedInvite& issued) { return issued.relay_id == relay_id; });
  return next;
}

std::string OurNodeRelaysToJson(const OurNodeRelaysList& list) {
  std::vector<Value> relays;
  for (const OurNodeRelay& relay : list.relays) {
    Object entry;
    entry.set("relay_id", relay.relay_id.ToString());
    entry.set("peer_id", relay.peer_id);
    std::vector<Value> addrs;
    for (const std::string& addr : relay.addrs) {
      addrs.push_back(Value(addr));
    }
    entry.set("addrs", ArrayValue(std::move(addrs)));
    if (!relay.relays.empty()) {
      std::vector<Value> named;
      for (const std::string& peer : relay.relays) {
        named.push_back(Value(peer));
      }
      entry.set("relays", ArrayValue(std::move(named)));
    }
    if (!relay.owner.empty()) {
      entry.set("owner", relay.owner);
    }
    if (relay.owner_confirmed) {
      entry.set("owner_confirmed", true); // absent: not said yet
    }
    if (relay.joined_by) {
      entry.set("joined_by", *relay.joined_by); // absent: not noted
    }
    entry.set("certificate_b64", relay.certificate_b64);
    entry.set("registration", RecordToObject(relay.registration));
    relays.push_back(ObjectValue(std::move(entry)));
  }
  Object root;
  root.set("schema_version", kFileVersion);
  root.set("relays", ArrayValue(std::move(relays)));
  if (list.delivery == DeliveryMode::All) {
    root.set("delivery", "all"); // absent: first
  }
  if (!list.received.empty()) {
    std::vector<Value> received;
    for (const ReceivedInvite& invite : list.received) {
      Object entry;
      entry.set("invite", RelayInviteToJson(invite.invite));
      entry.set("link", EncodeRelayLink(invite.link).valueOr(""));
      if (invite.not_now) {
        entry.set("not_now", true);
      }
      if (invite.ends_at > 0) {
        entry.set("ends_at", invite.ends_at);
      }
      received.push_back(ObjectValue(std::move(entry)));
    }
    root.set("received_invites", ArrayValue(std::move(received)));
  }
  if (!list.issued.empty()) {
    std::vector<Value> issued;
    for (const IssuedInvite& invite : list.issued) {
      Object entry;
      entry.set("relay_id", invite.relay_id.ToString());
      entry.set("invitee_account_id", invite.invitee_account_id);
      entry.set("issued_at", invite.issued_at);
      entry.set("expires_at", invite.expires_at);
      entry.set("link", EncodeRelayLink(invite.link).valueOr(""));
      if (invite.joined) {
        entry.set("joined", true);
      }
      issued.push_back(ObjectValue(std::move(entry)));
    }
    root.set("issued_invites", ArrayValue(std::move(issued)));
  }
  return DumpJson(root);
}

std::optional<OurNodeRelaysList> OurNodeRelaysFromJson(const std::string& text) {
  const auto root = TryParseObject(text);
  if (!root || root->getIf<int64_t>("schema_version").value_or(0) != kFileVersion) {
    return std::nullopt;
  }
  OurNodeRelaysList list;
  list.delivery = root->getString("delivery").value_or("") == "all" ? DeliveryMode::All : DeliveryMode::First;
  if (const Array* relays = root->getArray("relays")) {
    for (const Value& item : relays->elements) {
      const Object* entry = asObject(item);
      if (entry == nullptr || list.relays.size() == kMaxOurNodeRelays) {
        continue;
      }
      const auto relay_id = RelayId::Parse(entry->getString("relay_id").value_or(""));
      OurNodeRelay relay;
      relay.peer_id = entry->getString("peer_id").value_or("");
      if (!relay_id || relay_id->empty() || relay.peer_id.empty() || list.Find(*relay_id) != nullptr) {
        continue; // unreadable or twice: left out
      }
      relay.relay_id = *relay_id;
      std::vector<std::string> hints;
      if (const Array* addrs = entry->getArray("addrs")) {
        for (const Value& addr : addrs->elements) {
          if (auto text_addr = asString(addr)) {
            hints.push_back(*text_addr);
          }
        }
      }
      relay.addrs = RelayDialHints(relay.peer_id, hints);
      std::vector<std::string> named;
      if (const Array* relays_named = entry->getArray("relays")) {
        for (const Value& value : relays_named->elements) {
          if (auto text_relay = asString(value)) {
            named.push_back(*text_relay);
          }
        }
      }
      relay.relays = mesh::NamedRelays(named, relay.peer_id);
      relay.owner = entry->getString("owner").value_or("");
      relay.owner_confirmed = !relay.owner.empty() && entry->getIf<bool>("owner_confirmed").value_or(false);
      relay.joined_by = entry->getIf<int64_t>("joined_by");
      relay.certificate_b64 = entry->getString("certificate_b64").value_or("");
      if (const Object* record = entry->getObject("registration")) {
        relay.registration = RecordFromObject(*record);
      }
      list.relays.push_back(std::move(relay));
    }
  }
  if (const Array* received = root->getArray("received_invites")) {
    for (const Value& value : received->elements) {
      const Object* entry = asObject(value);
      const Object* invite_json = entry ? entry->getObject("invite") : nullptr;
      auto invite = invite_json ? RelayInviteFromJson(*invite_json) : Roe<RelayInvite>(Error("no invite"));
      auto link = FindRelayLink(entry ? entry->getString("link").value_or("") : std::string());
      if (invite && link && link->relay_id == invite->relay_id && list.InviteTo(invite->relay_id) == nullptr) {
        list.received.push_back(ReceivedInvite{.invite = std::move(*invite),
                                               .link = std::move(*link),
                                               .not_now = entry->getIf<bool>("not_now").value_or(false),
                                               .ends_at = entry->getIf<int64_t>("ends_at").value_or(0)});
      }
    }
  }
  if (const Array* issued = root->getArray("issued_invites")) {
    for (const Value& value : issued->elements) {
      const Object* entry = asObject(value);
      const auto relay_id = RelayId::Parse(entry ? entry->getString("relay_id").value_or("") : std::string());
      auto link = FindRelayLink(entry ? entry->getString("link").value_or("") : std::string());
      const std::string invitee = entry ? entry->getString("invitee_account_id").value_or("") : std::string();
      if (!relay_id || relay_id->empty() || !link || link->relay_id != *relay_id || invitee.empty()) {
        continue;
      }
      list.issued.push_back(IssuedInvite{.relay_id = *relay_id,
                                         .invitee_account_id = invitee,
                                         .issued_at = entry->getIf<int64_t>("issued_at").value_or(0),
                                         .expires_at = entry->getIf<int64_t>("expires_at").value_or(0),
                                         .link = std::move(*link),
                                         .joined = entry->getIf<bool>("joined").value_or(false)});
    }
  }
  return list;
}

OurNodeRelaysStore::OurNodeRelaysStore(std::string profile_data_dir) : profile_data_dir_(std::move(profile_data_dir)) {}

OurNodeRelaysList OurNodeRelaysStore::Load() {
  std::lock_guard lock(mutex_);
  list_ = {};
  newer_file_ = false;
  std::ifstream in(ListPath(profile_data_dir_), std::ios::binary);
  if (!in) {
    return list_; // none kept: no node relay
  }
  auto text = ReadBounded(in, kMaxProfileJsonFileBytes);
  if (!text) {
    logging::getLogger("OurNodeRelays").warning << "our_node_relays.json not read: " << text.error().message;
    return list_;
  }
  if (const auto root = TryParseObject(*text);
      root && root->getIf<int64_t>("schema_version").value_or(0) > kFileVersion) {
    newer_file_ = true; // a newer app's: kept as it is
    logging::getLogger("OurNodeRelays").warning << "our_node_relays.json is a newer app's: not read";
    return list_;
  }
  if (auto list = OurNodeRelaysFromJson(*text)) {
    list_ = std::move(*list);
  }
  for (OurNodeRelay& relay : list_.relays) {
    // Kept before `joined_by` was noted: the invite held now is the newest that can have brought us in.
    if (const ReceivedInvite* const held = list_.InviteTo(relay.relay_id); held && !relay.joined_by) {
      relay.joined_by = held->invite.issued_at;
    }
  }
  return list_;
}

OurNodeRelaysList OurNodeRelaysStore::List() const {
  std::lock_guard lock(mutex_);
  return list_;
}

Roe<bool> OurNodeRelaysStore::Update(const std::function<Roe<bool>(OurNodeRelaysList& list)>& change) {
  std::lock_guard lock(mutex_);
  OurNodeRelaysList next = list_;
  if (auto changed = change(next); !changed || !*changed) {
    return changed;
  }
  std::swap(list_, next);
  if (auto saved = SaveLocked(); !saved) {
    list_ = std::move(next);
    return saved.error();
  }
  return true;
}

Roe<void> OurNodeRelaysStore::Replace(const OurNodeRelaysList& list) {
  auto set = Update([&list](OurNodeRelaysList& now) -> Roe<bool> {
    now = list;
    return true;
  });
  return set ? Roe<void>() : Roe<void>(set.error());
}

void OurNodeRelaysStore::NoteJoinedBy(const RelayId& relay_id, const int64_t issued_at) {
  auto noted = Update([&](OurNodeRelaysList& list) -> Roe<bool> {
    const auto relay = std::find_if(list.relays.begin(), list.relays.end(),
                                    [&relay_id](const OurNodeRelay& r) { return r.relay_id == relay_id; });
    if (relay == list.relays.end() || relay->joined_by.value_or(0) >= issued_at) {
      return false;
    }
    relay->joined_by = issued_at;
    return true;
  });
  if (!noted) {
    logging::getLogger("OurNodeRelays").warning << "the invite we are in by not kept: " << noted.error().message;
  }
}

void OurNodeRelaysStore::Record(const std::string& key, const RelayRegistrationRecord& record) {
  std::lock_guard lock(mutex_);
  for (OurNodeRelay& relay : list_.relays) {
    if (NodeRelayKey(relay.relay_id) == key) {
      relay.registration = record;
      if (auto saved = SaveLocked(); !saved) {
        logging::getLogger("OurNodeRelays").warning << "registration not kept: " << saved.error().message;
      }
      return;
    }
  }
}

Roe<void> OurNodeRelaysStore::SaveLocked() const {
  if (newer_file_) {
    return Error(kNodeRelaysNewerApp);
  }
  if (profile_data_dir_.empty()) {
    return {};
  }
  std::error_code ec;
  std::filesystem::create_directories(profile_data_dir_, ec);
  return AtomicFileWrite::Write(ListPath(profile_data_dir_).string(), OurNodeRelaysToJson(list_));
}

} // namespace pp::delivery
