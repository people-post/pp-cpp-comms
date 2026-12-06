#pragma once

#include "common/Error.h"
#include "core/people/AccountCard.h"
#include "core/people/ContactTypes.h"

#include <string>
#include <vector>
#include "account/types/Names.h"

namespace pp::account {

inline constexpr const char* kContactLocatorPrefix = "pp-browser-contact-v1:";
/** A card file's extension (pp-specs contracts/sharing/FILES.md). */
inline constexpr const char* kCardFileExtension = ".ppcard";

/**
 * Who to look for and where (docs/contracts/ACCOUNT_CARD.md#locator-qr-code-invite-link): what fits in a QR
 * code or an invite line. Unsigned — the Account ID is what the person showed; the card fetched for it
 * decides everything else, and the devices are hints.
 */
struct ContactLocator {
  std::string account_id;
  std::string nickname;
  std::vector<std::string> devices;
  /**
   * The account's preferred relay (multi-relay R4, MR008 as SIGNED_FORMATS § 3.3 amends it): its address, an
   * `https://` origin of at most 128 bytes (the card's bound) and the relay id its certificate proves, so a contact
   * added this way can write before it has the card; empty: none. JSON `relay: {"origin", "relay_id": "relay:…"}`.
   * Optional: a locator without it reads as before, and an app that does not know it ignores it.
   */
  RelayAddress relay;

  bool operator==(const ContactLocator&) const = default;
};

/**
 * `pp-browser-contact-v1:<base64url-unpadded(JSON)>`; a `relay` outside MR004's bounds, or naming no relay id, is left
 * out. What an older app wrote: this one reads it and no longer writes it.
 */
std::string EncodeContactLocator(const ContactLocator& locator);
/**
 * The card's text form (`pp-card-v1:`, pp-specs contracts/sharing/CARD.md) for `locator`: its name (the nickname, or
 * the Account ID when the nickname is not a card name), one `messaging` entry, the relay hint and up to five device
 * hints of PeerId form. Refused when the Account ID is not one, or no card name is left.
 */
Roe<std::string> ContactCardText(const ContactLocator& locator);
/**
 * The card's file (`.ppcard`) for `locator`, the same entry as ContactCardText. `account_card`, when given, is that
 * entry's account card (the file carries it; the text form does not).
 */
Roe<std::string> ContactCardFile(const ContactLocator& locator, const Object* account_card = nullptr);
/**
 * The file name a shared card goes by: `name` with what a file name should not hold left out (path separators,
 * control characters, leading dots), at most 120 bytes, and `.ppcard`; "contact.ppcard" when nothing is left.
 */
std::string CardFileNameFor(const std::string& name);
/**
 * What a user hands to someone else to find this contact: a card's text form (ContactCardText) of their Account ID,
 * their OWN nickname (`remote.nickname`, never the private remark `local.display_name`) and their devices. Empty when
 * the contact has no Account ID, or it is not one a card can name.
 */
std::string ContactShareLocator(const Contact& contact);
/** `text` holds a locator's or a card's prefix (`pp-browser-contact-v1:`, `pp-card-v1:`): what FindContactLocator reads. */
bool HoldsContactLocator(const std::string& text);
/**
 * The first locator in `text` (an invite line may wrap it in words); an error when there is none. A `relay` outside
 * MR004's bounds, or without a relay id of the `relay:` form (MR008; a `peer_id` is not read), is dropped (the locator
 * still holds).
 *
 * A card's text form (`pp-card-v1:`, pp-specs contracts/sharing/CARD.md) is read first when `text` holds one: its first
 * `messaging` entry, the card's name as the nickname (a hint, as a locator's), its `device` hints and its first `relay`
 * hint; a `node_relay` hint is not kept. A `.ppcard` file's text is read the same way, and when its `messaging` entry
 * carries an account card that checks out, the nickname is that card's. A card with no `messaging` entry names no one
 * to message. When the card does not read or names no one, a locator in the same text is read instead.
 */
Roe<ContactLocator> FindContactLocator(const std::string& text);

} // namespace pp::account
