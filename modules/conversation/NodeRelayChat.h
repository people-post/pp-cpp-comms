#pragma once

#include "conversation/types/IThreadStore.h"
#include "core/net/RelayPayment.h"
#include "core/people/IContactBook.h"
#include "delivery/RelayInviteFact.h"
#include "delivery/types/SendRelayOptions.h"

#include "common/Error.h"

#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include "conversation/types/Names.h"

namespace pp::conversation {

/**
 * A node relay in the 1:1 chat between its owner and an invitee (node_invite, docs/contracts/NODE_INVITE.md): the
 * invite's opening goes there as a line, which each device marks with what it learns of the invite (joined, not now,
 * ended), and the invitee's chat with the owner keeps Local lines of what paying for the relay came to
 * (RelayPayLines.h). Every row holds data, never words (ReadNodeRelayLine): the app words them.
 *
 * The chat with an account is the one its live sessions use (ResolveSessionThread): the private E2E DM when there is
 * one, else the public one, made when missing. Any thread; the stores are.
 */
class NodeRelayChat {
public:
  struct Ports {
    /** Sends a system message into `thread_id` (messaging's SendUserMessage: held and retried as any message). */
    std::function<Roe<ThreadMessage>(const std::string& thread_id, const std::string& text,
                                     const SendRelayOptions& options)>
        send;
    /** The account that owns the relay `relay_id` and invited us to it; none: ours, or not known. */
    std::function<std::optional<std::string>(const RelayId& relay_id)> owner_of;
    /** A chat's rows changed outside a send (a line marked, a Local line written): the app reads it again. */
    std::function<void(const std::string& thread_id)> changed;
    /** Unix ms; none: the wall clock. */
    std::function<int64_t()> now_ms;
  };

  /** `store` and `contacts` outlive this. */
  NodeRelayChat(IThreadStore& store, const IContactBook& contacts, Ports ports);

  /** Sends an invite's opening into the chat with `account`: news there (a preview, a wake). */
  Roe<void> Open(const std::string& account, const ThreadMessage& message);
  /**
   * The openings of `relay_id` to `invitee` in the chat with `account`, of the invites in `issued`, read `state`
   * (relay_invite::Mark).
   */
  void Mark(const std::string& account, const RelayId& relay_id, const std::string& invitee,
            const relay_invite::IssuedSpan& issued, relay_invite::LineState state);

  /**
   * A pay status or quote read for another account's relay `relay_id` (`payable`: a payment request came with it): the
   * lines it says that the chat does not hold yet are written, a card that shows something else is updated in place.
   */
  void NotePayment(const RelayId& relay_id, const RelayPayQuote& quote, bool payable);
  /** An offers read for `relay_id`: the owner's end notice, when the chat has no line of it yet. */
  void NoteOffers(const RelayId& relay_id, const RelayOffersAnswer& answer);

private:
  int64_t Now() const;
  /** The chat with the owner of `relay_id` (another account's relay), and the owner. */
  std::optional<std::pair<std::string, std::string>> ChatFor(const RelayId& relay_id) const;
  /** Keeps `line` (its id is its fact's): new, or a card that shows something else. Whether it wrote. */
  bool Keep(ThreadMessage line);
  void Changed(const std::string& thread_id) const;

  IThreadStore& store_;
  const IContactBook& contacts_;
  Ports ports_;
  std::mutex mu_; // one line written at a time
};

} // namespace pp::conversation
