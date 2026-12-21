#include "delivery/hub/RelayInvites.h"

#include "common/Logger.h"
#include "common/Utilities.h"

#include <algorithm>
#include <utility>
#include "delivery/types/Names.h"

namespace pp::delivery {

namespace {

auto Log() {
  return logging::getLogger("RelayInvites");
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

void RelayInvites::Mark(const std::string& account, const RelayId& relay_id, const std::string& invitee,
                        const relay_invite::LineState state) const {
  if (ports_.mark) {
    ports_.mark(account, relay_id, invitee, state);
  }
}

Roe<RelayInvite> RelayInvites::Issue(const RelayId& relay_id, const std::string& invitee) const {
  const std::string provider = Ours();
  if (provider.empty() || !ports_.sign) {
    return Error("relay invite: no account to sign it");
  }
  const int64_t now = Now();
  return SignRelayInvite(RelayInvite{.relay_id = relay_id,
                                     .provider = provider,
                                     .invitee_account_id = invitee,
                                     .issued_at = now,
                                     .expires_at = now + kMaxRelayInviteLifetimeMs},
                         ports_.sign);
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
  auto opening = relay_invite::BuildOpening(*invite, LinkOf(*relay));
  if (!opening) {
    return opening.error();
  }
  if (auto sent = ports_.open ? ports_.open(invitee, *opening) : Roe<void>(Error("relay invite: no chat")); !sent) {
    return sent.error();
  }
  std::erase_if(relay->invites, [&invitee](const IssuedInvite& i) { return i.invitee_account_id == invitee; });
  relay->invites.push_back(
      IssuedInvite{.invitee_account_id = invitee, .issued_at = invite->issued_at, .expires_at = invite->expires_at});
  if (auto kept = store_.Replace(list); !kept) {
    return kept.error();
  }
  Changed();
  return {};
}

Roe<void> RelayInvites::Revoke(const std::string& invitee, const bool delete_mail) {
  std::vector<OurNodeRelay> holding;
  {
    std::lock_guard lock(mu_);
    for (const OurNodeRelay& relay : store_.List().relays) {
      if (std::any_of(relay.invites.begin(), relay.invites.end(),
                      [&invitee](const IssuedInvite& i) { return i.invitee_account_id == invitee; })) {
        holding.push_back(relay);
      }
    }
  }
  Roe<void> result;
  std::vector<RelayId> ended;
  for (const OurNodeRelay& relay : holding) {
    // The relay first: until it knows, the invitee stays a member (the invite is kept, to revoke again).
    auto told = ports_.revoke_at_relay ? ports_.revoke_at_relay(relay, invitee, delete_mail)
                                       : Roe<void>(Error("relay invite: no relay to tell"));
    if (!told) {
      Log().warning << "invite to " << relay.relay_id.ToString() << " not revoked there yet: " << told.error().message;
      result = told.error();
      continue;
    }
    ended.push_back(relay.relay_id);
  }
  if (ended.empty()) {
    return result;
  }
  {
    std::lock_guard lock(mu_);
    OurNodeRelaysList list = store_.List();
    for (OurNodeRelay& relay : list.relays) {
      if (std::find(ended.begin(), ended.end(), relay.relay_id) != ended.end()) {
        std::erase_if(relay.invites, [&invitee](const IssuedInvite& i) { return i.invitee_account_id == invitee; });
      }
    }
    if (auto kept = store_.Replace(list); !kept) {
      return kept.error();
    }
  }
  for (const RelayId& relay_id : ended) {
    Mark(invitee, relay_id, invitee, relay_invite::LineState::Ended);
  }
  Changed();
  return result;
}

void RelayInvites::Check() {
  struct Waiting {
    OurNodeRelay relay;
    IssuedInvite issued;
  };
  std::vector<std::string> uninvitable;
  std::vector<Waiting> waiting;
  {
    std::lock_guard lock(mu_);
    const std::string ours = Ours();
    for (const OurNodeRelay& relay : store_.List().relays) {
      if (ours.empty() || relay.owner != ours) {
        continue;
      }
      for (const IssuedInvite& issued : relay.invites) {
        if (ports_.invitable && !ports_.invitable(issued.invitee_account_id)) {
          uninvitable.push_back(issued.invitee_account_id); // removed or blocked: revoked below
        } else if (!issued.joined) {
          waiting.push_back(Waiting{.relay = relay, .issued = issued});
        }
      }
    }
  }
  std::sort(uninvitable.begin(), uninvitable.end());
  uninvitable.erase(std::unique(uninvitable.begin(), uninvitable.end()), uninvitable.end());
  for (const std::string& invitee : uninvitable) {
    (void)Revoke(invitee, false); // its waiting mail stays fetchable until it expires
  }
  for (const Waiting& w : waiting) {
    auto joined = ports_.joined ? ports_.joined(w.relay, w.issued.invitee_account_id)
                                : Roe<bool>(Error("relay invite: no relay to ask"));
    if (!joined) {
      Log().info << "invite to " << w.relay.relay_id.ToString() << " not read: " << joined.error().message;
      continue; // not known: nothing changes
    }
    if (*joined) {
      Settle(w.relay.relay_id, w.issued.invitee_account_id, w.issued.issued_at, relay_invite::LineState::Joined);
    } else if (w.issued.expires_at <= Now()) {
      Settle(w.relay.relay_id, w.issued.invitee_account_id, w.issued.issued_at, relay_invite::LineState::Ended);
    }
  }
}

void RelayInvites::Settle(const RelayId& relay_id, const std::string& invitee, const int64_t issued_at,
                          const relay_invite::LineState state) {
  {
    std::lock_guard lock(mu_);
    OurNodeRelaysList list = store_.List();
    bool changed = false;
    for (OurNodeRelay& relay : list.relays) {
      if (relay.relay_id != relay_id) {
        continue;
      }
      // The invite read, unless a new one replaced it meanwhile.
      const auto same = [&](const IssuedInvite& i) {
        return i.invitee_account_id == invitee && i.issued_at == issued_at;
      };
      if (state == relay_invite::LineState::Ended) {
        changed |= std::erase_if(relay.invites, same) > 0;
      } else {
        for (IssuedInvite& issued : relay.invites) {
          if (same(issued) && !issued.joined) {
            issued.joined = true;
            changed = true;
          }
        }
      }
    }
    if (!changed) {
      return;
    }
    (void)store_.Replace(list);
  }
  Mark(invitee, relay_id, invitee, state);
  Changed();
}

Roe<RelayInvite> RelayInvites::CheckInvite(const relay_invite::Opening& opening, const std::string& sender) const {
  if (!opening.invite || opening.invite->provider != sender) {
    return Error("relay invite: not the sender's");
  }
  const auto key = ports_.account_key ? ports_.account_key(sender) : std::nullopt;
  if (!key) {
    return Error("relay invite: the sender's key is not known");
  }
  RelayInvite checked;
  if (const SignedReceipt read = ReadSignedRelayInvite(RelayInviteToJson(*opening.invite), *key, &checked);
      !read.accepted()) {
    return read.ToError();
  }
  return checked;
}

Roe<void> RelayInvites::OnOpening(const relay_invite::Opening& opening, const std::string& sender,
                                  ThreadMessage& message) {
  const std::string ours = Ours();
  if (ours.empty()) {
    return Error("relay invite: no account yet");
  }
  if (opening.invitee != ours || sender == ours) {
    return Error("relay invite: not the sender's to send us");
  }
  if (opening.newer_format) {
    return {}; // a newer app's invite: none for this app (its fallback text is the line)
  }
  auto checked = CheckInvite(opening, sender);
  if (!checked) {
    return checked.error();
  }
  relay_invite::TakeIn(message); // the invitee's line: Join / Not now
  {
    std::lock_guard lock(mu_);
    OurNodeRelaysList list = store_.List();
    const ReceivedInvite* held = list.InviteTo(checked->relay_id);
    if (held != nullptr && held->invite.provider == sender && held->invite.issued_at >= checked->issued_at) {
      return {}; // the one kept, or an older one: applied again to the same effect
    }
    std::erase_if(list.received,
                  [&checked](const ReceivedInvite& r) { return r.invite.relay_id == checked->relay_id; });
    list.received.push_back(ReceivedInvite{.invite = *checked, .link = opening.link});
    if (auto replaced = store_.Replace(list); !replaced) {
      return replaced.error();
    }
  }
  Changed();
  return {};
}

void RelayInvites::Ended(const RelayId& relay_id) {
  std::optional<RelayInvite> ended;
  {
    std::lock_guard lock(mu_);
    OurNodeRelaysList list = store_.List();
    const ReceivedInvite* held = list.InviteTo(relay_id);
    if (held == nullptr) {
      return;
    }
    ended = held->invite;
    std::erase_if(list.received, [&relay_id](const ReceivedInvite& r) { return r.invite.relay_id == relay_id; });
    (void)store_.Replace(list);
  }
  Mark(ended->provider, relay_id, ended->invitee_account_id, relay_invite::LineState::Ended);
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
  bool stale = held->invite.expires_at <= Now();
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
  Mark(held->invite.provider, relay_id, held->invite.invitee_account_id, relay_invite::LineState::Joined);
  Changed();
  return {};
}

Roe<void> RelayInvites::NotNow(const RelayId& relay_id) {
  std::optional<RelayInvite> put_off;
  {
    std::lock_guard lock(mu_);
    OurNodeRelaysList list = store_.List();
    const auto held = std::find_if(list.received.begin(), list.received.end(),
                                   [&relay_id](const ReceivedInvite& r) { return r.invite.relay_id == relay_id; });
    if (held == list.received.end() || list.Find(relay_id) != nullptr) {
      return Error(kNoInvite);
    }
    held->not_now = true;
    put_off = held->invite;
    if (auto kept = store_.Replace(list); !kept) {
      return kept.error();
    }
  }
  Mark(put_off->provider, relay_id, put_off->invitee_account_id, relay_invite::LineState::NotNow);
  Changed();
  return {};
}

void RelayInvites::Revoked(const RelayId& relay_id) {
  bool added = false;
  {
    const OurNodeRelaysList list = store_.List();
    const OurNodeRelay* relay = list.Find(relay_id);
    const std::string ours = Ours();
    added = relay != nullptr && (ours.empty() || relay->owner != ours);
  }
  Log().info << "relay " << relay_id.ToString() << " says our membership was revoked";
  if (added && ports_.drop_relay) {
    ports_.drop_relay(relay_id);
  }
  Ended(relay_id);
}

std::vector<ReceivedInvite> RelayInvites::Pending() const {
  const OurNodeRelaysList list = store_.List();
  const int64_t now = Now();
  std::vector<ReceivedInvite> pending;
  for (const ReceivedInvite& received : list.received) {
    if (list.Find(received.invite.relay_id) == nullptr && !received.not_now && received.invite.expires_at > now) {
      pending.push_back(received);
    }
  }
  return pending;
}

std::vector<IssuedInvite> RelayInvites::IssuedTo(const RelayId& relay_id) const {
  const OurNodeRelaysList list = store_.List();
  const OurNodeRelay* relay = list.Find(relay_id);
  return relay != nullptr ? relay->invites : std::vector<IssuedInvite>{};
}

} // namespace pp::delivery
