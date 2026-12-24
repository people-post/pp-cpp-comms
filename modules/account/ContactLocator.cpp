#include "account/ContactLocator.h"

#include "common/ValueJson.h"
#include "core/crypto/CryptoUtil.h"
#include "core/crypto/PeerIdForm.h"
#include "core/people/AccountCard.h"
#include "core/people/CardMessaging.h"
#include "core/people/ContactIdentity.h"
#include "core/people/card/Card.h"
#include "common/Utilities.h"

#include <algorithm>
#include <cctype>
#include <utility>
#include <variant>
#include "account/types/Names.h"
#include "core/directory/DirectoryWords.h"

namespace pp::account {

namespace {

constexpr size_t kMaxLocatorDevices = 16;

/** A locator's relay as the card bounds it, with its relay id (a relay address carries it). */
bool IsLocatorRelay(const RelayAddress& relay) {
  return IsCardRelayOrigin(relay.origin) && !relay.relay_id.empty();
}

bool IsBase64UrlChar(const char c) {
  return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_';
}

/** The card's name: the nickname when it is one, else the Account ID. */
std::string CardNameFor(const ContactLocator& locator) {
  if (IsCardName(locator.nickname)) {
    return locator.nickname;
  }
  if (IsCardName(locator.account_id)) {
    return locator.account_id;
  }
  return {};
}

/** One `messaging` entry: the relay hint, then up to five devices of PeerId form. */
Card CardFor(const ContactLocator& locator, const Object* account_card) {
  Card card;
  card.name = CardNameFor(locator);
  CardMessaging messaging{.account_id = locator.account_id};
  if (IsLocatorRelay(locator.relay)) {
    messaging.reach.push_back({.relay = locator.relay});
  }
  for (const std::string& peer_id : locator.devices) {
    if (messaging.reach.size() == kMaxCardReachHints ||
        std::count_if(messaging.reach.begin(), messaging.reach.end(), [](const CardReach& hint) {
          return hint.device.has_value();
        }) == static_cast<std::ptrdiff_t>(kMaxCardDeviceHints)) {
      break;
    }
    if (IsMlDsaPeerIdForm(peer_id)) {
      messaging.reach.push_back({.device = peer_id});
    }
  }
  if (account_card != nullptr) {
    messaging.account_card = *account_card;
  }
  card.entries.push_back(std::move(messaging));
  return card;
}

ContactLocator LocatorOf(const std::string& name, const CardMessaging& messaging) {
  // A card must have a name: one with no nickname is named by its Account ID (CardNameFor), which is no nickname.
  ContactLocator locator{.account_id = messaging.account_id,
                         .nickname = name == messaging.account_id ? std::string() : name};
  if (messaging.account_card) {
    if (auto held = AccountCardFromJson(*messaging.account_card); held && !held->nickname.empty()) {
      locator.nickname = held->nickname; // the verified account card's, once ReadCardFileChecked has checked it
    }
  }
  for (const CardReach& hint : messaging.reach) {
    if (hint.device && locator.devices.size() < kMaxLocatorDevices) {
      locator.devices.push_back(*hint.device);
    } else if (hint.relay && locator.relay.origin.empty() && IsLocatorRelay(*hint.relay)) {
      locator.relay = *hint.relay;
    }
  }
  return locator;
}

Roe<ContactLocator> LocatorFromCard(const CardRead& read) {
  for (const CardEntry& entry : read.card.entries) {
    const auto* messaging = std::get_if<CardMessaging>(&entry);
    if (!messaging) {
      continue;
    }
    return LocatorOf(read.card.name, *messaging);
  }
  return Error("The card names no one to message");
}

Roe<ContactLocator> LocatorFromCardText(const std::string& text) {
  auto read = FindCardText(text);
  if (!read) {
    return Error("Card does not read: " + read.error().message);
  }
  return LocatorFromCard(*read);
}

Roe<ContactLocator> LocatorFromCardFile(const std::string& text) {
  auto read = ReadCardFileChecked(text, pp::util::NowUnixMs());
  if (!read) {
    return Error("Card file does not read: " + read.error().message);
  }
  return LocatorFromCard(*read);
}

} // namespace

std::string EncodeContactLocator(const ContactLocator& locator) {
  Object json;
  json.set("account_id", locator.account_id);
  if (!locator.nickname.empty()) {
    json.set("nickname", locator.nickname);
  }
  std::vector<Value> devices;
  for (const std::string& peer_id : locator.devices) {
    devices.emplace_back(peer_id);
  }
  json.set("devices", ArrayValue(std::move(devices)));
  if (IsLocatorRelay(locator.relay)) {
    Object relay;
    relay.set("origin", locator.relay.origin);
    relay.set("relay_id", locator.relay.relay_id.ToString());
    json.set("relay", ObjectValue(std::move(relay)));
  }
  const std::string text = DumpJson(json);
  return std::string(kContactLocatorPrefix) + Base64UrlEncode(ByteVector(text.begin(), text.end()));
}

std::string CardFileNameFor(const std::string& name) {
  std::string out;
  for (const char c : name) {
    const auto byte = static_cast<unsigned char>(c);
    const bool keep = byte >= 0x80 || std::isalnum(byte) || c == ' ' || c == '-' || c == '_' || c == '.' || c == '\'';
    if (keep && !(out.empty() && (c == ' ' || c == '.'))) {
      out += c;
    }
  }
  while (!out.empty() && (out.back() == ' ' || out.back() == '.')) {
    out.pop_back();
  }
  constexpr size_t kMaxStemBytes = 120;
  if (out.size() > kMaxStemBytes) {
    size_t cut = kMaxStemBytes;
    while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80) {
      --cut; // never inside a UTF-8 character
    }
    out.resize(cut);
  }
  return (out.empty() ? std::string("contact") : out) + kCardFileExtension;
}

Roe<std::string> ContactCardText(const ContactLocator& locator) {
  return CardText(CardFor(locator, nullptr));
}

Roe<std::string> ContactCardFile(const ContactLocator& locator, const Object* account_card) {
  return CardFileJson(CardFor(locator, account_card));
}

std::string ContactShareLocator(const Contact& contact) {
  const std::optional<std::string> account = ContactAccountId(contact);
  if (!account || account->empty()) {
    return {};
  }
  ContactLocator locator{.account_id = *account, .nickname = contact.remote.nickname};
  for (const core::ContactId& id : contact.ids) {
    if (id.kind == core::ContactIdKind::PeerId && !id.value.empty() && locator.devices.size() < kMaxLocatorDevices &&
        std::find(locator.devices.begin(), locator.devices.end(), id.value) == locator.devices.end()) {
      locator.devices.push_back(id.value);
    }
  }
  auto text = ContactCardText(locator);
  return text ? *text : std::string{};
}

bool HoldsContactLocator(const std::string& text) {
  return text.find(kContactLocatorPrefix) != std::string::npos || text.find(kCardTextPrefix) != std::string::npos;
}

Roe<ContactLocator> FindContactLocator(const std::string& text) {
  const size_t first = text.find_first_not_of(" \t\r\n");
  if (first != std::string::npos && text[first] == '{') {
    auto from_file = LocatorFromCardFile(text);
    if (from_file ||
        (text.find(kCardTextPrefix) == std::string::npos && text.find(kContactLocatorPrefix) == std::string::npos)) {
      return from_file;
    }
  }
  const size_t at = text.find(kContactLocatorPrefix);
  if (text.find(kCardTextPrefix) != std::string::npos) {
    auto from_card = LocatorFromCardText(text);
    // A card that names someone wins; one that does not (it does not read, or names no one to message) leaves the
    // locator beside it, if any, to be read: a forwarded line may carry both.
    if (from_card || at == std::string::npos) {
      return from_card;
    }
  }
  if (at == std::string::npos) {
    return Error("No contact locator");
  }
  size_t end = at + std::string(kContactLocatorPrefix).size();
  const size_t start = end;
  while (end < text.size() && IsBase64UrlChar(text[end])) {
    ++end;
  }
  auto bytes = Base64UrlDecode(text.substr(start, end - start));
  if (!bytes) {
    return Error("Contact locator does not decode");
  }
  auto json = TryParseObject(std::string(bytes.value().begin(), bytes.value().end()));
  if (!json) {
    return Error("Contact locator is not JSON");
  }
  ContactLocator locator;
  locator.account_id = json->getString("account_id").value_or("");
  if (locator.account_id.rfind("account:", 0) != 0) {
    return Error("Contact locator names no account");
  }
  locator.nickname = json->getString("nickname").value_or("");
  if (const Array* devices = json->getArray("devices")) {
    for (const Value& item : devices->elements) {
      if (auto peer_id = asString(item); peer_id && !peer_id->empty() && locator.devices.size() < kMaxLocatorDevices) {
        locator.devices.push_back(*peer_id);
      }
    }
  }
  if (const Object* relay = json->getObject("relay")) {
    const RelayAddress named{.origin = relay->getString("origin").value_or(""),
                             .relay_id = RelayId::Parse(relay->getString("relay_id").value_or("")).value_or(RelayId{})};
    if (IsLocatorRelay(named)) {
      locator.relay = named; // the preferred relay's address; one out of bounds, or unnamed, is no hint
    }
  }
  return locator;
}

} // namespace pp::account
