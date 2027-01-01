#include "delivery/hub/RelayInvites.h"

#include "common/Logger.h"
#include "common/Utilities.h"
#include "delivery/types/StatedTime.h"

#include <algorithm>
#include <utility>
#include "delivery/types/Names.h"
#include "common/LogText.h"

namespace pp::delivery {

namespace {

auto Log() {
  return logging::getLogger("RelayInvites");
}

NodeRelayLink LinkOf(const OurNodeRelay& relay) {
  return NodeRelayLink{
      .peer_id = relay.peer_id, .relay_id = relay.relay_id, .addrs = relay.addrs, .relays = relay.relays};
}

/** Nobody is known to have joined with it, and it can be joined with no more. */
bool RanOut(const IssuedInvite& issued, const int64_t now) {
  return !issued.joined && issued.expires_at <= now;
}

/**
 * The invite held, issued at `held`, stays when one issued at `came` comes: it is the newer, or the same. One dated
 * further ahead of our clock than the skew holds its owner to nothing: the next one takes its place.
 */
bool HeldStays(const int64_t held, const int64_t came, const int64_t now) {
  return held == came || (held > came && held <= now + kStatedSkewMs);
}

} // namespace

RelayInvites::RelayInvites(OurNodeRelaysStore& store, Ports ports, const std::chrono::milliseconds revoke_wait)
    : store_(store), ports_(std::move(ports)), revoke_wait_(revoke_wait) {}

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
                        const relay_invite::IssuedSpan& issued, const relay_invite::LineState state) const {
  if (ports_.mark) {
    ports_.mark(account, relay_id, invitee, issued, state);
  }
}

int64_t RelayInvites::StampAfter(const std::optional<int64_t> last) const {
  const int64_t now = Now();
  const bool behind = last && *last >= now && *last - now <= kRelayInviteClockSkewMs;
  return behind ? *last + 1 : now;
}

Roe<RelayInvite> RelayInvites::Issue(const RelayId& relay_id, const std::string& invitee, const int64_t at_ms) const {
  const std::string provider = Ours();
  if (provider.empty() || !ports_.sign) {
    return Error("relay invite: no account to sign it");
  }
  return SignRelayInvite(RelayInvite{.relay_id = relay_id,
                                     .provider = provider,
                                     .invitee_account_id = invitee,
                                     .issued_at = at_ms,
                                     .expires_at = at_ms + kMaxRelayInviteLifetimeMs},
                         ports_.sign);
}

Roe<void> RelayInvites::Invite(const std::string& invitee, const RelayId& relay_id) {
  std::unique_lock lock(mu_);
  // A revoke of theirs on its way there ends what was issued before the relay took it: this one comes after.
  const std::pair<std::string, std::string> who{relay_id.ToString(), invitee};
  if (!revoked_.wait_for(lock, revoke_wait_, [&] { return !revoking_.contains(who); })) {
    return Error(kRevokeUnderWay);
  }
  const std::string ours = Ours();
  const OurNodeRelaysList list = store_.List();
  const OurNodeRelay* const relay = list.Find(relay_id);
  if (relay == nullptr || ours.empty() || relay->owner != ours) {
    return Error("relay_not_ours"); // only the owner invites
  }
  if (invitee.empty() || invitee == ours || (ports_.invitable && !ports_.invitable(invitee))) {
    return Error("relay_invitee_not_a_contact");
  }
  // Later than what it replaces: the relay refuses one up to the revoke's time, the invitee keeps the newest.
  std::optional<int64_t> last;
  if (const auto revoked = revoke_signed_at_.find(who); revoked != revoke_signed_at_.end()) {
    last = revoked->second;
  }
  for (const IssuedInvite& i : list.issued) {
    if (i.relay_id == relay_id && i.invitee_account_id == invitee) {
      last = std::max(last.value_or(i.issued_at), i.issued_at);
    }
  }
  auto invite = Issue(relay_id, invitee, StampAfter(last));
  if (!invite) {
    return invite.error();
  }
  auto opening = relay_invite::BuildOpening(*invite, LinkOf(*relay));
  if (!opening) {
    return opening.error();
  }
  const IssuedInvite issued{.relay_id = relay_id,
                            .invitee_account_id = invitee,
                            .issued_at = invite->issued_at,
                            .expires_at = invite->expires_at,
                            .link = LinkOf(*relay)};
  // Kept first, then sent: a removal that comes while it is sent takes it with the relay's others.
  // An app that stops in between keeps one that was not sent, until it runs out or is revoked.
  std::optional<IssuedInvite> before;
  auto kept = store_.Update([&](OurNodeRelaysList& now) -> Roe<bool> {
    const OurNodeRelay* const listed = now.Find(relay_id);
    if (listed == nullptr || listed->owner != ours) {
      return Error("relay_not_ours");
    }
    const auto held = std::find_if(now.issued.begin(), now.issued.end(), [&](const IssuedInvite& i) {
      return i.relay_id == relay_id && i.invitee_account_id == invitee;
    });
    if (held != now.issued.end()) {
      before = std::move(*held);
      now.issued.erase(held);
    }
    now.issued.push_back(issued);
    return true;
  });
  if (!kept) {
    return kept.error();
  }
  if (auto sent = ports_.open ? ports_.open(invitee, *opening) : Roe<void>(Error("relay invite: no chat")); !sent) {
    (void)store_.Update([&](OurNodeRelaysList& now) -> Roe<bool> {
      const auto unsent = std::find(now.issued.begin(), now.issued.end(), issued);
      if (unsent == now.issued.end()) {
        return false; // it went with its relay
      }
      if (before) {
        *unsent = std::move(*before);
      } else {
        now.issued.erase(unsent);
      }
      return true;
    });
    return sent.error();
  }
  Changed();
  return {};
}

Roe<void> RelayInvites::Revoke(const std::string& invitee, const bool delete_mail) {
  std::vector<IssuedInvite> holding;
  {
    std::lock_guard lock(mu_);
    for (const IssuedInvite& issued : store_.List().issued) {
      if (issued.invitee_account_id == invitee) {
        holding.push_back(issued);
        ++revoking_[{issued.relay_id.ToString(), invitee}];
      }
    }
  }
  Roe<void> result;
  for (const IssuedInvite& issued : holding) {
    // The relay first: until it knows, the invitee stays a member (the invite is kept, to revoke again).
    const int64_t at_ms = StampAfter(issued.issued_at); // later than the invite: what the relay ends by
    {
      std::lock_guard lock(mu_);
      int64_t& signed_at = revoke_signed_at_[{issued.relay_id.ToString(), invitee}];
      signed_at = std::max(signed_at, at_ms);
    }
    auto told = ports_.revoke_at_relay ? ports_.revoke_at_relay(issued, delete_mail, at_ms)
                                       : Roe<void>(Error("relay invite: no relay to tell"));
    if (!told) {
      Log().warning << "invite to " << pp::logging::LogId(issued.relay_id.ToString())
                    << " not revoked there yet: " << told.error().message;
      result = told.error();
    }
    if (auto ended = EndRevoked(issued, bool(told)); !ended) {
      result = ended.error();
    }
  }
  return result;
}

Roe<void> RelayInvites::EndRevoked(const IssuedInvite& judged, const bool told) {
  std::vector<int64_t> dropped; // each one's `issued_at`
  Roe<void> result;
  {
    std::lock_guard lock(mu_);
    const auto under_way = revoking_.find({judged.relay_id.ToString(), judged.invitee_account_id});
    if (under_way != revoking_.end() && --under_way->second == 0) {
      revoking_.erase(under_way);
    }
    if (told) {
      auto kept = store_.Update([&](OurNodeRelaysList& list) -> Roe<bool> {
        return std::erase_if(list.issued, [&](const IssuedInvite& i) {
                 if (i.relay_id != judged.relay_id || i.invitee_account_id != judged.invitee_account_id ||
                     i.issued_at > judged.issued_at) {
                   return false; // another's, or a newer one (another device of ours sent it): not what was revoked
                 }
                 dropped.push_back(i.issued_at);
                 return true;
               }) > 0;
      });
      if (!kept) {
        dropped.clear();
        result = kept.error();
      }
    }
  }
  revoked_.notify_all();
  for (const int64_t issued_at : dropped) {
    Mark(judged.invitee_account_id, judged.relay_id, judged.invitee_account_id, {.through = issued_at},
         relay_invite::LineState::Ended);
  }
  if (!dropped.empty()) {
    Changed();
  }
  return result;
}

void RelayInvites::Check() {
  std::vector<std::string> uninvitable;
  {
    std::lock_guard lock(mu_);
    for (const IssuedInvite& issued : store_.List().issued) {
      if (ports_.invitable && !ports_.invitable(issued.invitee_account_id)) {
        uninvitable.push_back(issued.invitee_account_id); // removed or blocked: revoked below
      }
    }
  }
  std::sort(uninvitable.begin(), uninvitable.end());
  uninvitable.erase(std::unique(uninvitable.begin(), uninvitable.end()), uninvitable.end());
  for (const std::string& invitee : uninvitable) {
    (void)Revoke(invitee, false); // its waiting mail stays fetchable until it expires
  }
  ReadAt([](const IssuedInvite&) { return true; }, false);
}

void RelayInvites::Read(const std::optional<RelayId>& relay_id, const std::optional<std::string>& invitee) {
  ReadAt(
      [&](const IssuedInvite& issued) {
        return (!relay_id || issued.relay_id == *relay_id) && (!invitee || issued.invitee_account_id == *invitee);
      },
      true);
}

void RelayInvites::ReadAt(const std::function<bool(const IssuedInvite&)>& which, const bool throttled) {
  std::vector<std::pair<RelayId, NodeRelayLink>> relays; // each once, with the link of an invite there
  const int64_t now = Now();
  {
    std::lock_guard lock(mu_);
    for (const IssuedInvite& issued : store_.List().issued) {
      const bool listed = std::any_of(relays.begin(), relays.end(),
                                      [&issued](const auto& relay) { return relay.first == issued.relay_id; });
      if (listed || !which(issued)) {
        continue;
      }
      int64_t& last = read_at_[issued.relay_id.ToString()];
      if (throttled && last != 0 && now - last < kReadAgainMs) {
        continue; // read a moment ago
      }
      last = now;
      relays.emplace_back(issued.relay_id, issued.link);
    }
  }
  for (const auto& [relay_id, link] : relays) {
    auto members =
        ports_.members ? ports_.members(relay_id, link) : Roe<NodeRelayMembers>(Error("relay invite: no relay to ask"));
    if (!members) {
      Log().info << "relay " << pp::logging::LogId(relay_id.ToString()) << " not read: " << members.error().message;
      EndLinesRunOut(relay_id);
      continue; // who joined is not known: the invites are kept as they are
    }
    Apply(relay_id, *members);
  }
}

void RelayInvites::EndLinesRunOut(const RelayId& relay_id) {
  std::vector<IssuedInvite> ran_out;
  {
    std::lock_guard lock(mu_);
    const int64_t now = Now();
    for (const IssuedInvite& issued : store_.List().issued) {
      if (issued.relay_id == relay_id && RanOut(issued, now)) {
        ran_out.push_back(issued);
      }
    }
  }
  for (const IssuedInvite& issued : ran_out) {
    Mark(issued.invitee_account_id, relay_id, issued.invitee_account_id, {.through = issued.issued_at},
         relay_invite::LineState::Ended);
  }
}

namespace {

/** What our relay's row `member` (none: not listed) says of our invite `issued`: joined, ended, or nothing new. */
std::optional<relay_invite::LineState> LineOf(const IssuedInvite& issued, const RelayOwnerMember* member,
                                              const int64_t now) {
  using relay_invite::LineState;
  const bool ran_out = RanOut(issued, now);
  if (member == nullptr) {
    return ran_out ? std::optional(LineState::Ended) : std::nullopt;
  }
  switch (member->standing) {
    case RelayMemberStanding::kOwner:
    case RelayMemberStanding::kMember:
      return issued.joined ? std::nullopt : std::optional(LineState::Joined);
    case RelayMemberStanding::kRevoked:
      // The registration this invite made was revoked. One issued since is a new invite: it waits for its own.
      if (member->registered_at ? issued.issued_at <= *member->registered_at : issued.joined) {
        return LineState::Ended;
      }
      return ran_out ? std::optional(LineState::Ended) : std::nullopt;
    case RelayMemberStanding::kNotKnown:
      return std::nullopt;
  }
  return std::nullopt;
}

} // namespace

void RelayInvites::Apply(const RelayId& relay_id, const NodeRelayMembers& members) {
  struct Line {
    std::string invitee;
    int64_t issued_at = 0;
    relay_invite::LineState state;
  };
  std::vector<Line> marks;
  {
    std::lock_guard lock(mu_);
    const int64_t now = Now();
    read_at_[relay_id.ToString()] = now;
    auto applied = store_.Update([&](OurNodeRelaysList& list) -> Roe<bool> {
      std::vector<IssuedInvite> kept;
      for (IssuedInvite& issued : list.issued) {
        const auto line =
            issued.relay_id == relay_id ? LineOf(issued, members.Find(issued.invitee_account_id), now) : std::nullopt;
        if (line) {
          marks.push_back({.invitee = issued.invitee_account_id, .issued_at = issued.issued_at, .state = *line});
        }
        if (line == relay_invite::LineState::Ended) {
          continue; // the relay holds the membership: an ended invite is not kept
        }
        issued.joined = issued.joined || line == relay_invite::LineState::Joined;
        kept.push_back(std::move(issued));
      }
      list.issued = std::move(kept);
      return !marks.empty();
    });
    if (!applied || !*applied) {
      return;
    }
  }
  for (const Line& line : marks) {
    Mark(line.invitee, relay_id, line.invitee, {.through = line.issued_at}, line.state);
  }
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
    const int64_t now = Now();
    auto kept = store_.Update([&](OurNodeRelaysList& list) -> Roe<bool> {
      const ReceivedInvite* held = list.InviteTo(checked->relay_id);
      if (held != nullptr && held->invite.provider == sender &&
          HeldStays(held->invite.issued_at, checked->issued_at, now)) {
        return false; // the one kept, or an older one: applied again to the same effect
      }
      std::erase_if(list.received,
                    [&checked](const ReceivedInvite& r) { return r.invite.relay_id == checked->relay_id; });
      list.received.push_back(
          ReceivedInvite{.invite = *checked,
                         .link = opening.link,
                         .ends_at = HeldEndMs(checked->expires_at, now, kMaxRelayInviteLifetimeMs)});
      return true;
    });
    if (!kept) {
      return kept.error();
    }
    if (!*kept) {
      return {};
    }
  }
  Changed();
  return {};
}

void RelayInvites::Ended(const RelayId& relay_id, const std::string& provider, const relay_invite::IssuedSpan& issued) {
  relay_invite::IssuedSpan ended = issued;
  {
    std::lock_guard lock(mu_);
    (void)store_.Update([&](OurNodeRelaysList& list) -> Roe<bool> {
      const ReceivedInvite* kept = list.InviteTo(relay_id);
      if (kept == nullptr) {
        return false;
      }
      if (kept->invite.issued_at > issued.through) {
        return false;
      }
      ended.through = kept->invite.issued_at;
      std::erase_if(list.received, [&relay_id](const ReceivedInvite& r) { return r.invite.relay_id == relay_id; });
      return true;
    });
  }
  Mark(provider, relay_id, Ours(), ended, relay_invite::LineState::Ended);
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
  bool stale = !held->LiveAt(Now());
  if (!stale && ports_.still_admitted) {
    auto admitted = ports_.still_admitted(relay_id);
    stale = admitted && !*admitted; // not reached: the Join goes on, and meets the relay there
  }
  if (stale) {
    Log().info << "invite to " << pp::logging::LogId(relay_id.ToString()) << " ended: the Join is refused";
    relay_invite::IssuedSpan ended{.through = held->invite.issued_at};
    const OurNodeRelaysList list = store_.List(); // as it is now: what the relay said was applied meanwhile
    if (const OurNodeRelay* const in = list.Find(relay_id); in != nullptr && in->owner == held->invite.provider) {
      // We are in by an earlier one of theirs, and stay so: only what came after it ended.
      if (const auto by = list.RevokedThrough(relay_id)) {
        if (in->joined_by) {
          ended.after = *by;
        } else {
          ended.only = true; // not noted which: not this one
        }
      }
    }
    Ended(relay_id, held->invite.provider, ended);
    return Error(kInviteEnded);
  }
  if (auto joined = ports_.join ? ports_.join(relay_id) : Roe<void>(Error("relay invite: no list")); !joined) {
    return joined;
  }
  Mark(held->invite.provider, relay_id, held->invite.invitee_account_id, {.through = held->invite.issued_at},
       relay_invite::LineState::Joined);
  Changed();
  return {};
}

Roe<void> RelayInvites::NotNow(const RelayId& relay_id) {
  std::optional<RelayInvite> put_off;
  {
    std::lock_guard lock(mu_);
    auto kept = store_.Update([&](OurNodeRelaysList& list) -> Roe<bool> {
      const auto held = std::find_if(list.received.begin(), list.received.end(),
                                     [&relay_id](const ReceivedInvite& r) { return r.invite.relay_id == relay_id; });
      if (held == list.received.end() || list.Find(relay_id) != nullptr) {
        return Error(kNoInvite);
      }
      held->not_now = true;
      put_off = held->invite;
      return true;
    });
    if (!kept) {
      return kept.error();
    }
  }
  Mark(put_off->provider, relay_id, put_off->invitee_account_id, {.through = put_off->issued_at},
       relay_invite::LineState::NotNow);
  Changed();
  return {};
}

void RelayInvites::Revoked(const RelayId& relay_id, const std::optional<int64_t> through) {
  std::lock_guard one(revoked_mu_);
  const OurNodeRelaysList list = store_.List();
  const OurNodeRelay* const relay = list.Find(relay_id);
  const std::string ours = Ours();
  if (!through || list.RevokedThrough(relay_id) != through || (!ours.empty() && relay->owner == ours)) {
    return; // not of the registration we use: the invite stands
  }
  Log().info << "relay " << pp::logging::LogId(relay_id.ToString()) << " says our membership was revoked";
  if (ports_.drop_relay) {
    ports_.drop_relay(relay_id);
  }
  Ended(relay_id, relay->owner, {.through = *through});
}

std::vector<ReceivedInvite> RelayInvites::Pending() const {
  const OurNodeRelaysList list = store_.List();
  const int64_t now = Now();
  std::vector<ReceivedInvite> pending;
  for (const ReceivedInvite& received : list.received) {
    if (list.Find(received.invite.relay_id) == nullptr && !received.not_now && received.LiveAt(now)) {
      pending.push_back(received);
    }
  }
  return pending;
}

std::vector<IssuedInvite> RelayInvites::IssuedTo(const RelayId& relay_id) const {
  const int64_t now = Now();
  std::vector<IssuedInvite> issued;
  const OurNodeRelaysList list = store_.List();
  for (const IssuedInvite& invite : list.issued) {
    if (invite.relay_id == relay_id && !RanOut(invite, now)) {
      issued.push_back(invite);
    }
  }
  return issued;
}

void RelayInvites::OnOwnOpening(const relay_invite::Opening& opening) {
  const std::string ours = Ours();
  if (ours.empty() || !opening.invite || opening.invite->provider != ours || opening.invitee == ours ||
      opening.link.relay_id != opening.relay_id) {
    return; // not an invite of ours (the opening's own checks: Parse)
  }
  const RelayInvite& invite = *opening.invite;
  const int64_t now = Now();
  if (invite.expires_at <= now) {
    return; // ran out: an ended invite is not kept
  }
  {
    std::lock_guard lock(mu_);
    auto filed = store_.Update([&](OurNodeRelaysList& list) -> Roe<bool> {
      const auto same = [&](const IssuedInvite& i) {
        return i.relay_id == invite.relay_id && i.invitee_account_id == invite.invitee_account_id;
      };
      const auto kept = std::find_if(list.issued.begin(), list.issued.end(), same);
      if (kept != list.issued.end() && HeldStays(kept->issued_at, invite.issued_at, now)) {
        return false; // the one kept, or a newer one
      }
      std::erase_if(list.issued, same);
      list.issued.push_back(IssuedInvite{.relay_id = invite.relay_id,
                                         .invitee_account_id = invite.invitee_account_id,
                                         .issued_at = invite.issued_at,
                                         .expires_at = HeldEndMs(invite.expires_at, now, kMaxRelayInviteLifetimeMs),
                                         .link = opening.link});
      return true;
    });
    if (!filed || !*filed) {
      return;
    }
  }
  Changed();
}

} // namespace pp::delivery
