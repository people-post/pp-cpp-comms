#pragma once

#include "delivery/types/PeerLink.h"

#include <string>
#include "delivery/types/Names.h"

namespace pp::core {
struct Contact;
} // namespace pp::core

namespace pp::delivery {

/**
 * Reaching a peer directly, in records' words: whether it can be reached now and over which device's link, what
 * happened in a direct chat, and a contact's listed addresses. Who an account's devices are is records' answer (its
 * kept card), given to the binding when it is built, so there is no devices call here. The network binding implements
 * it and decides what each chat event means for the links.
 */
class IPeerReach {
public:
  virtual ~IPeerReach() = default;
  /** `key` (an account, or a device) can be sent to directly now. */
  virtual bool Reaches(const std::string& key) const = 0;
  /** A link to `device` (or, for an account, to one of its devices) is up. */
  virtual bool Linked(const std::string& device) const = 0;
  /** `key`'s link as the chat shows it: the device with a link up, else one that may be reached, else its first. */
  virtual PeerLink LinkOf(const std::string& key) const = 0;
  /** `event` in a direct chat with `peer_key`: the chat's peer (an account), or the device a copy went over. */
  virtual void NoteDirectChat(const std::string& peer_key, DirectChatEvent event) = 0;
  /** Everything `contact` lists about where it listens (keyed by its account). */
  virtual void NoteContact(const Contact& contact) = 0;
};

} // namespace pp::delivery
