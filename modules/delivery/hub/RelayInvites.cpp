#include "delivery/hub/RelayInvites.h"

#include "common/Logger.h"
#include "common/Utilities.h"

#include <algorithm>
#include <iterator>
#include <utility>
#include "delivery/types/Names.h"

namespace pp::delivery {

namespace {

auto Log() {
  return logging::getLogger("RelayInvites");
}

/** The invite's times as RelayInviteDueForRenewal reads them. */
RelayInvite Times(const IssuedInvite& issued) {
  RelayInvite invite;
  invite.issued_at = issued.issued_at;
  invite.expires_at = issued.expires_at;
  return invite;
}

NodeRelayLink LinkOf(const OurNodeRelay& relay) {
  return NodeRelayLink{
      .peer_id = relay.peer_id, .relay_id = relay.relay_id, .addrs = relay.addrs, .relays = relay.relays};
}

} // namespace

RelayInvites::RelayInvites(OurNodeRelaysStore& store, Ports ports) : store_(store), ports_(std::move(ports)) {}

int64_t RelayInvites::Now() const {
  return ports_.now_ms ? ports_.now_ms() : util::NowUnixMs();
}

std::string RelayInvites::Ours() const {
  return ports_.account_id ? ports_.account_id() : std::string();
}

void RelayInvites::Changed() const {
  if (ports_.changed) {
    ports_.changed();
  }
}

Roe<RelayInvite> RelayInvites::Issue(const RelayId& relay_id, const std::string& invitee) const {
  const int64_t now = Now();
  return Sign(relay_id, invitee, now, now + kMaxRelayInviteLifetimeMs);
}

Roe<RelayInvite> RelayInvites::Sign(const RelayId& relay_id, const std::string& invitee, const int64_t issued_at,
                                    const int64_t expires_at) const {
  const std::string provider = Ours();
  if (provider.empty() || !ports_.sign) {
    return Error("relay invite: no account to sign it");
  }
  return SignRelayInvite(RelayInvite{.relay_id = relay_id,
                                     .provider = provider,
                                     .invitee_account_id = invitee,
                                     .issued_at = issued_at,
                                     .expires_at = expires_at},
                         ports_.sign);
}

Roe<void> RelayInvites::SendLater(const LaterState& state) {
  if (!ports_.send) {
    return Error("relay invite: no lane");
  }
  // Two copies (the other account's devices, our own): handed over once both are; given up at either's failure.
  struct Both {
    std::mutex mu;
    int left = 2;
    bool failed = false;
  };
  auto both = std::make_shared<Both>();
  const HandOff handoff = state.handoff;
  auto handed = [this, both, handoff](const bool ok) {
    bool done = false;
    {
      std::lock_guard lock(both->mu);
      both->failed |= !ok;
      done = --both->left == 0 && !both->failed;
    }
    if (done) {
      Handed(handoff);
    }
  };
  if (auto sent = ports_.send(state.to, state.message, handed); !sent) {
    return sent;
  }
  auto own = ports_.notify_own ? ports_.notify_own(state.message, handed)
                               : Roe<void>(Error("relay invite: no lane to our devices"));
  if (!own) {
    Log().info << "invite state for " << handoff.relay_id.ToString()
               << " not sent to our other devices: " << own.error().message;
    handed(false); // a start sends it again, to both
  }
  return {};
}

void RelayInvites::Handed(const HandOff& handoff) {
  std::lock_guard lock(mu_);
  OurNodeRelaysList list = store_.List();
  bool changed = false;
  if (handoff.owner) {
    for (OurNodeRelay& relay : list.relays) {
      if (relay.relay_id != handoff.relay_id) {
        continue;
      }
      for (IssuedInvite& issued : relay.invites) {
        if (issued.invitee_account_id == handoff.invitee && issued.owner_handed.version < handoff.version) {
          issued.owner_handed.Handed(handoff.version);
          changed = true;
        }
      }
      // A revoke handed over: the relay and the invitee both know; nothing of it is kept.
      changed |= std::erase_if(relay.invites, [](const IssuedInvite& issued) {
                   return !issued.Live() && !issued.owner_handed.Behind(issued.owner);
                 }) > 0;
    }
  } else {
    for (ReceivedInvite& received : list.received) {
      if (received.invite.relay_id == handoff.relay_id && received.answer_handed.version < handoff.version) {
        received.answer_handed.Handed(handoff.version);
        changed = true;
      }
    }
  }
  if (changed) {
    (void)store_.Replace(list);
  }
}

Roe<void> RelayInvites::Invite(const std::string& invitee, const RelayId& relay_id) {
  std::lock_guard lock(mu_);
  const std::string ours = Ours();
  OurNodeRelaysList list = store_.List();
  const auto relay = std::find_if(list.relays.begin(), list.relays.end(), [&](const OurNodeRelay& r) {
    return r.relay_id == relay_id && !ours.empty() && r.owner == ours;
  });
  if (relay == list.relays.end()) {
    return Error("relay_not_ours"); // only the owner invites
  }
  if (invitee.empty() || invitee == ours || (ports_.invitable && !ports_.invitable(invitee))) {
    return Error("relay_invitee_not_a_contact");
  }
  auto invite = Issue(relay_id, invitee);
  if (!invite) {
    return invite.error();
  }
  const auto held = std::find_if(relay->invites.begin(), relay->invites.end(),
                                 [&invitee](const IssuedInvite& i) { return i.invitee_account_id == invitee; });
  const FactField owner = NextFactField(
      held != relay->invites.end() ? std::optional<FactField>(held->owner) : std::nullopt, relay_invite::kIssued);
  auto opening = relay_invite::BuildOwner(*invite, LinkOf(*relay), owner);
  if (!opening) {
    return opening.error();
  }
  if (auto sent = ports_.open ? ports_.open(invitee, *opening) : Roe<void>(Error("relay invite: no chat")); !sent) {
    return sent.error();
  }
  std::erase_if(relay->invites, [&invitee](const IssuedInvite& i) { return i.invitee_account_id == invitee; });
  // The opening rides the stream, which holds and resends it: handed over once it is sent.
  relay->invites.push_back(IssuedInvite{.invitee_account_id = invitee,
                                        .issued_at = invite->issued_at,
                                        .expires_at = invite->expires_at,
                                        .owner = owner,
                                        .owner_handed = HandOverMark{.version = owner.version}});
  if (auto kept = store_.Replace(list); !kept) {
    return kept.error();
  }
  Changed();
  return {};
}

Roe<void> RelayInvites::Revoke(const std::string& invitee, const bool delete_mail) {
  std::vector<LaterState> sends;
  std::vector<relay_invite::Fact> ends;
  Roe<void> result;
  {
    std::lock_guard lock(mu_);
    OurNodeRelaysList list = store_.List();
    for (OurNodeRelay& relay : list.relays) {
      const auto issued = std::find_if(relay.invites.begin(), relay.invites.end(), [&invitee](const IssuedInvite& i) {
        return i.invitee_account_id == invitee && i.Live();
      });
      if (issued == relay.invites.end()) {
        continue;
      }
      // The relay first: until it knows, the invite admits the invitee (the sweep tries again).
      auto told = ports_.revoke_at_relay ? ports_.revoke_at_relay(relay, invitee, delete_mail)
                                         : Roe<void>(Error("relay invite: no relay to tell"));
      if (!told) {
        Log().warning << "invite to " << relay.relay_id.ToString()
                      << " not revoked there yet: " << told.error().message;
        result = told.error();
        continue;
      }
      // Kept, revoked, until the invitee's copy is handed over (Handed); a start sends it again until then.
      issued->owner = NextFactField(issued->owner, relay_invite::kRevoked);
      relay_invite::Fact end{.relay_id = relay.relay_id, .invitee = invitee, .owner = issued->owner};
      if (auto message = relay_invite::BuildOwnerEnd(end.relay_id, invitee, *end.owner)) {
        sends.push_back(
            LaterState{.to = invitee,
                       .message = std::move(*message),
                       .handoff = {.relay_id = relay.relay_id, .invitee = invitee, .version = issued->owner.version}});
      }
      ends.push_back(std::move(end));
    }
    if (ends.empty()) {
      return result;
    }
    if (auto kept = store_.Replace(list); !kept) {
      return kept.error();
    }
  }
  for (const LaterState& send : sends) {
    if (auto sent = SendLater(send); !sent) {
      // Stale-safe: the relay refuses the invite now; the invitee's app learns it there. A start tries again.
      Log().info << "revoke of " << send.handoff.relay_id.ToString() << " not sent: " << sent.error().message;
    }
  }
  if (ports_.mark) {
    for (const relay_invite::Fact& end : ends) {
      ports_.mark(invitee, end); // our line reads ended
    }
  }
  Changed();
  return result;
}

void RelayInvites::Sweep() {
  struct Renewal {
    LaterState state;
    RelayInvite invite;
    FactField owner;
  };
  std::vector<std::string> ended;
  std::vector<Renewal> renewals;
  {
    std::lock_guard lock(mu_);
    const OurNodeRelaysList list = store_.List();
    const std::string ours = Ours();
    const int64_t now = Now();
    for (const OurNodeRelay& relay : list.relays) {
      if (ours.empty() || relay.owner != ours) {
        continue;
      }
      for (const IssuedInvite& issued : relay.invites) {
        if (!issued.Live()) {
          continue; // a revoke not handed over yet: a start sends it again
        }
        if (ports_.invitable && !ports_.invitable(issued.invitee_account_id)) {
          ended.push_back(issued.invitee_account_id); // removed or blocked: revoked below
          continue;
        }
        if (!RelayInviteDueForRenewal(Times(issued), now)) {
          continue;
        }
        auto invite = Issue(relay.relay_id, issued.invitee_account_id);
        if (!invite) {
          continue;
        }
        const FactField owner = NextFactField(issued.owner, relay_invite::kRenewed);
        auto renewal = relay_invite::BuildOwner(*invite, LinkOf(relay), owner);
        if (!renewal) {
          continue;
        }
        renewals.push_back(Renewal{.state = {.to = issued.invitee_account_id,
                                             .message = std::move(*renewal),
                                             .handoff = {.relay_id = relay.relay_id,
                                                         .invitee = issued.invitee_account_id,
                                                         .version = owner.version}},
                                   .invite = std::move(*invite),
                                   .owner = owner});
      }
    }
  }
  for (const Renewal& renewal : renewals) {
    if (auto sent = SendLater(renewal.state); !sent) {
      Log().info << "renewal of " << renewal.state.handoff.relay_id.ToString() << " not sent: " << sent.error().message;
      continue; // tried again at the next sweep
    }
    std::lock_guard lock(mu_);
    OurNodeRelaysList list = store_.List();
    for (OurNodeRelay& relay : list.relays) {
      for (IssuedInvite& issued : relay.invites) {
        // The renewal's field, unless the invite changed meanwhile (a new invite, a revoke: a newer version).
        if (relay.relay_id == renewal.state.handoff.relay_id && issued.invitee_account_id == renewal.state.to &&
            issued.owner.version < renewal.owner.version) {
          issued.issued_at = renewal.invite.issued_at;
          issued.expires_at = renewal.invite.expires_at;
          issued.owner = renewal.owner;
        }
      }
    }
    (void)store_.Replace(list);
  }
  std::sort(ended.begin(), ended.end());
  ended.erase(std::unique(ended.begin(), ended.end()), ended.end());
  for (const std::string& invitee : ended) {
    (void)Revoke(invitee, false); // its waiting mail stays fetchable until it expires
  }
}

Roe<void> RelayInvites::OnFact(const relay_invite::Fact& fact, const std::string& sender, ThreadMessage& message) {
  const std::string ours = Ours();
  if (ours.empty()) {
    return Error("relay invite: no account yet");
  }
  if (fact.owner && fact.invitee == ours) {
    return OnOwnersField(fact, sender, message);
  }
  if (fact.owner && sender == ours) {
    return OnOwnOwnersField(fact); // another device of ours, the owner, told the invitee
  }
  if (fact.answer && fact.invitee == sender && sender != ours) {
    return OnAnswer(fact, sender);
  }
  if (fact.answer && fact.invitee == ours && sender == ours) {
    return OnOwnAnswer(fact); // another device of ours answered
  }
  return Error("relay invite: not the sender's to send us");
}

Roe<RelayInvite> RelayInvites::CheckInvite(const relay_invite::Fact& fact, const std::string& sender) const {
  if (!fact.invite || fact.invite->provider != sender) {
    return Error("relay invite: not the sender's");
  }
  const auto key = ports_.account_key ? ports_.account_key(sender) : std::nullopt;
  if (!key) {
    return Error("relay invite: the sender's key is not known");
  }
  RelayInvite checked;
  if (const SignedReceipt read = ReadSignedRelayInvite(RelayInviteToJson(*fact.invite), *key, &checked);
      !read.accepted()) {
    return read.ToError();
  }
  return checked;
}

Roe<void> RelayInvites::OnOwnersField(const relay_invite::Fact& fact, const std::string& sender,
                                      ThreadMessage& message) {
  if (fact.newer_format) {
    return {}; // a newer app's invite: none for this app (its fallback text is the line)
  }
  const relay_invite::Fact news{.relay_id = fact.relay_id, .invitee = fact.invitee, .owner = fact.owner};
  if (fact.Live()) {
    auto checked = CheckInvite(fact, sender);
    if (!checked) {
      return checked.error();
    }
    if (fact.Opening()) {
      relay_invite::TakeIn(message); // the invitee's line: Join / Not now
    }
    bool kept = false;
    {
      std::lock_guard lock(mu_);
      OurNodeRelaysList list = store_.List();
      const ReceivedInvite* held = list.InviteTo(checked->relay_id);
      if (held != nullptr && held->invite.provider == sender && !IsNewer(held->owner, *fact.owner)) {
        return {}; // as old as the one kept, or older: applied again to the same effect
      }
      ReceivedInvite next{.invite = *checked, .link = fact.link, .owner = *fact.owner};
      if (held != nullptr && held->invite.provider == sender && !fact.Opening()) {
        next.answer = held->answer; // a renewal keeps our answer; a new invite asks again
      }
      std::erase_if(list.received,
                    [&checked](const ReceivedInvite& r) { return r.invite.relay_id == checked->relay_id; });
      list.received.push_back(std::move(next));
      if (auto replaced = store_.Replace(list); !replaced) {
        return replaced.error();
      }
      kept = true;
    }
    if (kept && !fact.Opening() && ports_.mark) {
      ports_.mark(sender, news);
    }
    Changed();
    return {};
  }
  // Ended or revoked: only the invite's owner says so.
  bool added = false;
  {
    std::lock_guard lock(mu_);
    OurNodeRelaysList list = store_.List();
    const ReceivedInvite* held = list.InviteTo(fact.relay_id);
    if (held == nullptr || held->invite.provider != sender || !IsNewer(held->owner, *fact.owner)) {
      return {};
    }
    std::erase_if(list.received, [&fact](const ReceivedInvite& r) { return r.invite.relay_id == fact.relay_id; });
    added = list.Find(fact.relay_id) != nullptr;
    if (auto replaced = store_.Replace(list); !replaced) {
      return replaced.error();
    }
  }
  if (added && ports_.drop_relay) {
    ports_.drop_relay(fact.relay_id);
  }
  if (ports_.mark) {
    ports_.mark(sender, news);
  }
  Changed();
  return {};
}

Roe<void> RelayInvites::OnAnswer(const relay_invite::Fact& fact, const std::string& sender) {
  {
    std::lock_guard lock(mu_);
    OurNodeRelaysList list = store_.List();
    const std::string ours = Ours();
    bool changed = false;
    for (OurNodeRelay& relay : list.relays) {
      if (relay.relay_id != fact.relay_id || relay.owner != ours) {
        continue;
      }
      for (IssuedInvite& issued : relay.invites) {
        if (issued.invitee_account_id == sender && KeepNewer(issued.answer, *fact.answer)) {
          changed = true;
        }
      }
    }
    if (changed) {
      if (auto replaced = store_.Replace(list); !replaced) {
        return replaced.error();
      }
    }
  }
  // Our line, on this device too when another of ours sent the invite (the line merges only a newer answer).
  if (ports_.mark) {
    ports_.mark(sender, relay_invite::Fact{.relay_id = fact.relay_id, .invitee = sender, .answer = fact.answer});
  }
  Changed();
  return {};
}

Roe<void> RelayInvites::OnOwnOwnersField(const relay_invite::Fact& fact) {
  {
    std::lock_guard lock(mu_);
    OurNodeRelaysList list = store_.List();
    const std::string ours = Ours();
    bool changed = false;
    for (OurNodeRelay& relay : list.relays) {
      if (relay.relay_id != fact.relay_id || relay.owner != ours) {
        continue;
      }
      for (IssuedInvite& issued : relay.invites) {
        if (issued.invitee_account_id != fact.invitee || !IsNewer(issued.owner, *fact.owner)) {
          continue;
        }
        issued.owner = *fact.owner;
        issued.owner_handed.Handed(fact.owner->version); // the device that sent it hands it over, not this one
        if (fact.invite) {
          issued.issued_at = fact.invite->issued_at;
          issued.expires_at = fact.invite->expires_at;
        }
        changed = true;
      }
      std::erase_if(relay.invites, [](const IssuedInvite& issued) { return !issued.Live(); });
    }
    if (changed) {
      if (auto replaced = store_.Replace(list); !replaced) {
        return replaced.error();
      }
    }
  }
  if (ports_.mark) {
    ports_.mark(fact.invitee,
                relay_invite::Fact{.relay_id = fact.relay_id, .invitee = fact.invitee, .owner = fact.owner});
  }
  Changed();
  return {};
}

Roe<void> RelayInvites::OnOwnAnswer(const relay_invite::Fact& fact) {
  std::string owner;
  {
    std::lock_guard lock(mu_);
    OurNodeRelaysList list = store_.List();
    const auto held = std::find_if(list.received.begin(), list.received.end(),
                                   [&fact](const ReceivedInvite& r) { return r.invite.relay_id == fact.relay_id; });
    if (held == list.received.end()) {
      return {}; // no invite here to answer: nothing to show
    }
    owner = held->invite.provider;
    if (!KeepNewer(held->answer, *fact.answer)) {
      return {};
    }
    held->answer_handed.Handed(fact.answer->version); // the device that answered hands it over
    if (auto replaced = store_.Replace(list); !replaced) {
      return replaced.error();
    }
  }
  if (ports_.mark) {
    ports_.mark(owner, relay_invite::Fact{.relay_id = fact.relay_id, .invitee = fact.invitee, .answer = fact.answer});
  }
  Changed();
  return {};
}

void RelayInvites::Ended(const RelayId& relay_id) {
  std::optional<relay_invite::Fact> end;
  std::string owner;
  {
    std::lock_guard lock(mu_);
    OurNodeRelaysList list = store_.List();
    const ReceivedInvite* held = list.InviteTo(relay_id);
    if (held == nullptr) {
      return;
    }
    owner = held->invite.provider;
    // Our line only: the owner's field as the relay showed it to be (never sent).
    end = relay_invite::Fact{.relay_id = relay_id,
                             .invitee = held->invite.invitee_account_id,
                             .owner = NextFactField(held->owner, relay_invite::kEnded)};
    std::erase_if(list.received, [&relay_id](const ReceivedInvite& r) { return r.invite.relay_id == relay_id; });
    (void)store_.Replace(list);
  }
  if (ports_.mark) {
    ports_.mark(owner, *end);
  }
  Changed();
}

Roe<void> RelayInvites::Join(const RelayId& relay_id) {
  std::optional<ReceivedInvite> held;
  {
    const OurNodeRelaysList list = store_.List();
    if (const ReceivedInvite* kept = list.InviteTo(relay_id)) {
      held = *kept;
    }
  }
  if (!held) {
    return Error(kNoInvite);
  }
  bool stale = !relay_invite::Fact{.owner = held->owner}.Live() || held->invite.expires_at <= Now();
  if (!stale && ports_.still_admitted) {
    auto admitted = ports_.still_admitted(relay_id);
    stale = admitted && !*admitted; // not reached: the Join goes on, and meets the relay there
  }
  if (stale) {
    Log().info << "invite to " << relay_id.ToString() << " ended: the Join is refused";
    Ended(relay_id);
    return Error(kInviteEnded);
  }
  if (auto joined = ports_.join ? ports_.join(relay_id) : Roe<void>(Error("relay invite: no list")); !joined) {
    return joined;
  }
  return Answer(relay_id, relay_invite::kAccepted);
}

Roe<void> RelayInvites::Decline(const RelayId& relay_id) {
  {
    const OurNodeRelaysList list = store_.List();
    if (list.InviteTo(relay_id) == nullptr || list.Find(relay_id) != nullptr) {
      return Error(kNoInvite);
    }
  }
  return Answer(relay_id, relay_invite::kDeclined);
}

Roe<void> RelayInvites::Answer(const RelayId& relay_id, const char* state) {
  relay_invite::Fact answer;
  std::string owner;
  {
    std::lock_guard lock(mu_);
    OurNodeRelaysList list = store_.List();
    const auto held = std::find_if(list.received.begin(), list.received.end(),
                                   [&relay_id](const ReceivedInvite& r) { return r.invite.relay_id == relay_id; });
    if (held == list.received.end()) {
      return Error(kNoInvite);
    }
    held->answer = NextFactField(held->answer, state);
    owner = held->invite.provider;
    answer =
        relay_invite::Fact{.relay_id = relay_id, .invitee = held->invite.invitee_account_id, .answer = held->answer};
    if (auto kept = store_.Replace(list); !kept) {
      return kept.error();
    }
  }
  if (ports_.mark) {
    ports_.mark(owner, answer); // our line reads joined / declined
  }
  if (auto message = relay_invite::BuildAnswer(relay_id, answer.invitee, *answer.answer)) {
    const LaterState state{
        .to = owner,
        .message = std::move(*message),
        .handoff = {
            .relay_id = relay_id, .invitee = answer.invitee, .owner = false, .version = answer.answer->version}};
    if (auto sent = SendLater(state); !sent) {
      Log().info << "answer to " << relay_id.ToString() << " not sent: " << sent.error().message;
    }
  }
  Changed();
  return {};
}

std::vector<ReceivedInvite> RelayInvites::Pending() const {
  const OurNodeRelaysList list = store_.List();
  std::vector<ReceivedInvite> pending;
  for (const ReceivedInvite& received : list.received) {
    if (list.Find(received.invite.relay_id) == nullptr && !received.answer &&
        relay_invite::Fact{.owner = received.owner}.Live()) {
      pending.push_back(received);
    }
  }
  return pending;
}

std::vector<IssuedInvite> RelayInvites::IssuedTo(const RelayId& relay_id) const {
  const OurNodeRelaysList list = store_.List();
  const OurNodeRelay* relay = list.Find(relay_id);
  std::vector<IssuedInvite> live;
  if (relay != nullptr) {
    std::copy_if(relay->invites.begin(), relay->invites.end(), std::back_inserter(live),
                 [](const IssuedInvite& issued) { return issued.Live(); });
  }
  return live;
}

void RelayInvites::Resume() {
  std::vector<LaterState> sends;
  {
    std::lock_guard lock(mu_);
    const OurNodeRelaysList list = store_.List();
    const std::string ours = Ours();
    for (const OurNodeRelay& relay : list.relays) {
      if (ours.empty() || relay.owner != ours) {
        continue;
      }
      for (const IssuedInvite& issued : relay.invites) {
        // The opening rides the stream (resent there); a later state of ours, not handed over, is sent once more.
        if (!issued.owner_handed.Behind(issued.owner) || issued.owner.state == relay_invite::kIssued) {
          continue;
        }
        Roe<ThreadMessage> message = Error("relay invite: not a later state");
        if (issued.Live()) {
          auto invite = Sign(relay.relay_id, issued.invitee_account_id, issued.issued_at, issued.expires_at);
          message = invite ? relay_invite::BuildOwner(*invite, LinkOf(relay), issued.owner)
                           : Roe<ThreadMessage>(invite.error());
        } else {
          message = relay_invite::BuildOwnerEnd(relay.relay_id, issued.invitee_account_id, issued.owner);
        }
        if (!message) {
          Log().warning << "invite to " << relay.relay_id.ToString() << " not sent again: " << message.error().message;
          continue;
        }
        sends.push_back(LaterState{
            .to = issued.invitee_account_id,
            .message = std::move(*message),
            .handoff = {
                .relay_id = relay.relay_id, .invitee = issued.invitee_account_id, .version = issued.owner.version}});
      }
    }
    for (const ReceivedInvite& received : list.received) {
      if (!received.answer || !received.answer_handed.Behind(*received.answer)) {
        continue;
      }
      auto message =
          relay_invite::BuildAnswer(received.invite.relay_id, received.invite.invitee_account_id, *received.answer);
      if (!message) {
        continue;
      }
      sends.push_back(LaterState{.to = received.invite.provider,
                                 .message = std::move(*message),
                                 .handoff = {.relay_id = received.invite.relay_id,
                                             .invitee = received.invite.invitee_account_id,
                                             .owner = false,
                                             .version = received.answer->version}});
    }
  }
  for (const LaterState& send : sends) {
    if (auto sent = SendLater(send); !sent) {
      Log().info << "invite state for " << send.handoff.relay_id.ToString()
                 << " not sent again: " << sent.error().message;
    }
  }
}

} // namespace pp::delivery
