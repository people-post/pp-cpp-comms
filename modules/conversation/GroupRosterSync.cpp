#include "conversation/GroupRosterSync.h"

#include "conversation/GroupChangesLost.h"

#include "conversation/GroupChangePlaces.h"
#include "conversation/GroupMembershipApply.h"
#include "conversation/GroupPermissions.h"
#include "conversation/GroupTitle.h"
#include "conversation/GroupRosterSyncCodec.h"
#include "delivery/types/MessagingLimits.h"

#include "common/Utilities.h"
#include "common/ValueJson.h"

#include <algorithm>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <unordered_map>
#include "conversation/types/Names.h"

namespace pp::conversation {
namespace group_roster_sync {
namespace {

Roe<GroupMetadata> MetadataOf(IGroupRosterStore& roster, const std::string& group_id) {
  auto metadata = roster.LoadMetadata(group_id);
  if (!metadata) {
    return metadata.error();
  }
  if (!metadata->has_value()) {
    return Error("Group metadata not found: " + group_id);
  }
  return **metadata;
}

std::string ToJsonText(const GroupRosterStatement& statement) {
  return DumpJson(group_roster_statement::ToJson(statement));
}

/** The statement among held and `candidate` that wins (candidate is valid; held was when kept). */
bool CandidateWins(const std::optional<GroupRosterStatement>& held, const GroupRosterStatement& candidate) {
  if (!held) {
    return true;
  }
  auto picked = group_roster_statement::Pick({*held, candidate});
  return picked && picked->owner_signature_b64 == candidate.owner_signature_b64 &&
         picked->roster_epoch == candidate.roster_epoch;
}

std::optional<GroupChange> ParseChange(const StoredGroupChange& stored) {
  auto json = TryParseObject(stored.change_json);
  if (!json) {
    return std::nullopt;
  }
  auto change = group_change::FromJson(*json);
  if (!change || change->group_id != stored.group_id) {
    return std::nullopt;
  }
  change->taken_at = stored.received_at;
  return std::move(*change);
}

/** What is asked of every change held at once, without reading them all. */
struct ChangeFacts {
  uint64_t base_epoch = 0;
  std::string signer;
  GroupChangeKind kind = GroupChangeKind::Add;
  std::string member;
};

/**
 * The facts of a stored change, read from its JSON once: its id is the hash of every byte signed, so those under an id
 * never change. A group copy sent or received asks for them of every change held. Thread-safe.
 */
class KnownFacts {
public:
  static constexpr size_t kMost = 16'384;

  /** None for a row that no longer reads as a change. */
  std::optional<ChangeFacts> Of(const StoredGroupChange& stored) {
    {
      std::lock_guard lock(mutex_);
      if (const auto known = facts_.find(stored.change_id); known != facts_.end()) {
        return known->second;
      }
    }
    const std::optional<GroupChange> change = ParseChange(stored);
    if (!change) {
      return std::nullopt;
    }
    return Note(stored.change_id, *change);
  }

  /** Those of `change`, whose id is `id`, known from the start: it was at hand. */
  ChangeFacts Note(const std::string& id, const GroupChange& change) {
    std::lock_guard lock(mutex_);
    if (facts_.size() >= kMost) {
      facts_.clear(); // all of them are read again once
    }
    return facts_[id] = ChangeFacts{
               .base_epoch = change.base_epoch, .signer = change.signer, .kind = change.kind, .member = change.member};
  }

private:
  std::mutex mutex_;
  std::unordered_map<std::string, ChangeFacts> facts_;
};

KnownFacts& Facts() {
  static KnownFacts facts;
  return facts;
}

/** The members the statement lists, and the accounts on the roster now; none with no statement. */
std::optional<std::set<std::string>> Listed(IGroupRosterStore& roster, const GroupMetadata& metadata) {
  const std::optional<GroupRosterStatement> held = Held(metadata);
  const auto members = roster.ListMembers(metadata.group_id);
  if (!held || !members) {
    return std::nullopt;
  }
  std::set<std::string> listed;
  for (const GroupRosterStatementMember& m : held->members) {
    listed.insert(m.identity);
  }
  for (const GroupRosterMember& m : *members) {
    listed.insert(m.member_identity);
  }
  return listed;
}

/** TitleHeld, with `view` computed over `held`; `gone`: what the kept one stood on is. */
GroupTitleHeld TitleOver(const GroupMetadata& metadata, const GroupRosterStatement& held, const GroupRosterView& view,
                         const bool gone = false) {
  const bool counts = !gone && group_title::Counts(metadata.title_version, held.title_version);
  if (counts && (view.title.empty() || view.title_version < metadata.title_version)) {
    return {.title = metadata.title, .version = metadata.title_version};
  }
  return {.title = view.title.empty() ? kDefaultGroupTitle : view.title, .version = view.title_version};
}

/** The roster rows become the view's members; the contact ids we had stay. */
Roe<void> WriteRows(IGroupRosterStore& roster, const std::string& group_id, const GroupRosterView& view,
                    GroupViewApplied& applied) {
  auto current = roster.ListMembers(group_id);
  if (!current) {
    return current.error();
  }
  for (const GroupRosterMember& m : *current) {
    if (!view.Lists(m.member_identity)) {
      if (auto removed = roster.RemoveMember(group_id, m.member_identity); !removed) {
        return removed.error();
      }
      applied.gone.push_back(m.member_identity);
    }
  }
  for (const GroupRosterViewMember& m : view.members) {
    const auto had = std::find_if(current->begin(), current->end(),
                                  [&](const GroupRosterMember& r) { return r.member_identity == m.identity; });
    GroupRosterMember row{.member_identity = m.identity,
                          .contact_id = had == current->end() ? std::string() : had->contact_id,
                          .role = m.role,
                          .joined_at = m.joined_at,
                          .added_by = m.added_by};
    if (had == current->end()) {
      applied.joined.push_back(m.identity);
    } else if (had->role == row.role && had->joined_at == row.joined_at && had->added_by == row.added_by) {
      continue; // unchanged
    }
    if (auto upserted = roster.UpsertMember(group_id, row); !upserted) {
      return upserted.error();
    }
  }
  return {};
}

/**
 * Drop what the view drops; mark (and return) the changes that count now and have no line yet. `kept` is the title so
 * far: a rename older than it, and one that carries an entry and only repeats it (a group never renamed), is no news.
 */
Roe<void> SettleHeld(IGroupRosterStore& roster, const std::string& group_id, std::vector<StoredGroupChange>& stored,
                     const std::vector<std::string>& unreadable, const GroupRosterView& view,
                     const GroupTitleHeld& kept, GroupViewApplied& applied) {
  std::vector<std::string> drop = unreadable;
  for (const GroupChangeVerdict& v : view.verdicts) {
    const bool dropped = v.status == GroupChangeStatus::Dropped && !view.KeptForAnEntry(v.id);
    if (dropped || !view.known.contains(v.signer)) {
      drop.push_back(v.id);
    }
  }
  if (auto dropped = roster.DeleteGroupChanges(group_id, drop); !dropped) {
    return dropped.error();
  }
  for (StoredGroupChange& row : stored) {
    const GroupChangeVerdict* verdict = view.Verdict(row.change_id);
    const bool sets_picture = row.change_id == view.EntryChange(group_entries::kPicture);
    const bool applied_now = verdict && verdict->status == GroupChangeStatus::Applied;
    if (row.line_shown || (!applied_now && !sets_picture)) {
      continue;
    }
    auto change = ParseChange(row);
    if (!change) {
      continue;
    }
    row.line_shown = true;
    if (auto marked = roster.UpsertGroupChange(row); !marked) {
      return marked.error();
    }
    if (sets_picture) {
      applied.picture_change = *change;
    }
    const bool rename = change->kind == GroupChangeKind::Rename;
    const bool no_news = rename && (change->title_version < kept.version ||
                                    (!group_entries::Of(*change).empty() && change->title == kept.title));
    if (applied_now && !no_news) {
      applied.newly_applied.push_back(std::move(*change));
    }
  }
  return {};
}

/** Ids of held adds naming `member` (a leave or remove names them). */
std::vector<std::string> AddsOf(const std::vector<GroupChange>& held, const std::string& member) {
  std::vector<std::string> ids;
  for (const GroupChange& c : held) {
    if (c.kind == GroupChangeKind::Add && c.member == member) {
      ids.push_back(group_change::Id(c));
    }
  }
  return ids;
}

/**
 * The adds a leave or a removal names: the held adds of `member`, then every id the held statement folded, newest
 * fold first (an add of `member` may be among them: a receiver that missed that statement still holds the add, and
 * R1 / R2 undo only an add the change names; ids of other changes are ignored there). At most kMaxNamedChanges: the
 * held adds go in first, then the folded ids by descending base epoch (ties by id). Sorted.
 */
std::vector<std::string> NamedAdds(const std::vector<GroupChange>& held, const std::string& member,
                                   const std::optional<GroupRosterStatement>& statement) {
  std::vector<std::string> ids = AddsOf(held, member);
  std::sort(ids.begin(), ids.end());
  ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
  std::set<std::string> named(ids.begin(), ids.end());
  std::vector<GroupFoldedChange> folded = statement ? statement->folded : std::vector<GroupFoldedChange>{};
  std::sort(folded.begin(), folded.end(), [](const GroupFoldedChange& a, const GroupFoldedChange& b) {
    return a.base_epoch != b.base_epoch ? a.base_epoch > b.base_epoch : a.id < b.id;
  });
  for (const GroupFoldedChange& f : folded) {
    if (ids.size() >= group_change::kMaxNamedChanges) {
      break;
    }
    if (!f.id.empty() && named.insert(f.id).second) {
      ids.push_back(f.id);
    }
  }
  if (ids.size() > group_change::kMaxNamedChanges) {
    ids.resize(group_change::kMaxNamedChanges); // more held adds of one member than a change may name
  }
  std::sort(ids.begin(), ids.end());
  return ids;
}

/** The kept bound (kMaxNamedChanges) on a list a change names. */
void Bound(std::vector<std::string>& ids) {
  std::sort(ids.begin(), ids.end());
  ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
  if (ids.size() > group_change::kMaxNamedChanges) {
    ids.resize(group_change::kMaxNamedChanges);
  }
}

Roe<GroupChange> DraftOn(IGroupRosterStore& roster, const std::string& group_id, const std::string& local_identity,
                         const std::string& local_device, const GroupChangeKind kind, const int64_t now_ms) {
  auto metadata = MetadataOf(roster, group_id);
  if (!metadata) {
    return metadata.error();
  }
  if (metadata->sync_state != GroupSyncState::Active) {
    return Error(metadata->sync_state == GroupSyncState::Dissolved ? kGroupDissolvedError
                 : metadata->sync_state == GroupSyncState::Removed ? kGroupRemovedError
                                                                   : kGroupCheckingError);
  }
  GroupChange change;
  change.group_id = group_id;
  const std::optional<GroupRosterStatement> held = Held(*metadata);
  change.base_epoch = held ? held->roster_epoch : metadata->roster_epoch;
  change.signer = local_identity;
  change.signer_device = local_device;
  change.at = now_ms;
  change.kind = kind;
  return change;
}

} // namespace

std::optional<GroupRosterStatement> Held(const GroupMetadata& metadata) {
  if (metadata.roster_statement_json.empty()) {
    return std::nullopt;
  }
  auto json = TryParseObject(metadata.roster_statement_json);
  if (!json) {
    return std::nullopt;
  }
  auto statement = group_roster_statement::FromJson(*json);
  if (!statement) {
    return std::nullopt;
  }
  return std::move(*statement);
}

bool Lists(IGroupRosterStore& roster, const std::string& group_id, const std::string& account) {
  const auto metadata = roster.LoadMetadata(group_id);
  const auto listed = metadata && *metadata ? Listed(roster, **metadata) : std::nullopt;
  return !listed || listed->contains(account);
}

bool TakesAMemberOut(IGroupRosterStore& roster, const GroupChange& change, const GroupCardLookup& cards,
                     const int64_t now_ms) {
  const bool leave = change.kind == GroupChangeKind::Leave;
  if (!leave && change.kind != GroupChangeKind::Remove) {
    return false;
  }
  const std::string& out = leave ? change.signer : change.member;
  const auto metadata = roster.LoadMetadata(change.group_id);
  const auto signer_in = roster.IsMember(change.group_id, change.signer);
  const auto member_in = roster.IsMember(change.group_id, out);
  if (!metadata || !*metadata || !signer_in || !*signer_in || !member_in || !*member_in) {
    return false;
  }
  const auto statement = Held(**metadata);
  if (!statement || Settles(*statement, group_change::Id(change), change.base_epoch)) {
    return false;
  }
  const auto role = [&statement](const std::string& account) { // R3: the statement's
    const auto row = std::find_if(statement->members.begin(), statement->members.end(),
                                  [&account](const auto& m) { return m.identity == account; });
    return row == statement->members.end() ? MemberRole::Member : row->role;
  };
  if (!GroupAllows(leave ? GroupAction::Leave : GroupAction::Remove, role(change.signer), statement->preset,
                   role(out))) {
    return false;
  }
  const auto stored = roster.ListGroupChanges(change.group_id);
  if (!stored) {
    return false;
  }
  for (const StoredGroupChange& row : *stored) {
    const std::optional<ChangeFacts> facts = Facts().Of(row);
    if (!facts || facts->kind != GroupChangeKind::Add || facts->member != out ||
        std::find(change.adds.begin(), change.adds.end(), row.change_id) != change.adds.end()) {
      continue;
    }
    if (leave || role(facts->signer) != MemberRole::Member) {
      return false; // an add it does not undo keeps them in (R1, R2)
    }
  }
  const std::vector<CheckedGroupChange> checked = CheckChanges({change}, cards, now_ms);
  return !checked.empty() && checked.front().proof == GroupChangeProof::Proved && checked.front().device_current;
}

std::vector<GroupChange> HeldChanges(IGroupRosterStore& roster, const std::string& group_id) {
  std::vector<GroupChange> changes;
  auto stored = roster.ListGroupChanges(group_id);
  if (!stored) {
    return changes;
  }
  for (const StoredGroupChange& row : *stored) {
    if (auto change = ParseChange(row)) {
      changes.push_back(std::move(*change));
    }
  }
  return changes;
}

Roe<GroupViewApplied> ApplyView(IGroupRosterStore& roster, const std::string& group_id, const GroupCardLookup& cards,
                                const int64_t now_ms) {
  auto lock = IGroupRosterStore::LockForUpdate();
  GroupViewApplied applied;
  auto metadata = MetadataOf(roster, group_id);
  if (!metadata) {
    return metadata.error();
  }
  auto stored = roster.ListGroupChanges(group_id);
  if (!stored) {
    return stored.error();
  }
  if (metadata->sync_state == GroupSyncState::Dissolved) {
    std::vector<std::string> all;
    for (const StoredGroupChange& row : *stored) {
      all.push_back(row.change_id);
    }
    if (auto dropped = roster.DeleteGroupChanges(group_id, all); !dropped) {
      return dropped.error();
    }
    return applied; // an ended group holds no roster and no changes
  }
  const std::optional<GroupRosterStatement> held = Held(*metadata);
  if (!held || held->roster_epoch < metadata->roster_epoch) {
    return applied;
  }
  std::vector<GroupChange> changes;
  std::vector<std::string> unreadable;
  for (const StoredGroupChange& row : *stored) {
    if (auto change = ParseChange(row)) {
      changes.push_back(std::move(*change));
    } else {
      unreadable.push_back(row.change_id);
    }
  }
  GroupRosterView view = ComputeRosterChecked(*held, CheckChanges(changes, cards, now_ms), now_ms);
  // The title kept here stands on a rename held, a statement or the owner's message. It gives way when it is out of the
  // statement's reach, and when its rename is dropped as too old: no other device shows it, or none will for long.
  const bool gone = std::any_of(changes.begin(), changes.end(), [&view, &metadata](const GroupChange& c) {
    if (c.kind != GroupChangeKind::Rename || c.title_version != metadata->title_version || c.title != metadata->title) {
      return false;
    }
    const GroupChangeVerdict* verdict = view.Verdict(group_change::Id(c));
    return verdict && verdict->reason == GroupChangeReason::TooOld;
  });
  const bool stands = !gone && group_title::Counts(metadata->title_version, held->title_version);
  const GroupTitleHeld kept{.title = metadata->title, .version = stands ? metadata->title_version : 0};
  if (auto settled = SettleHeld(roster, group_id, *stored, unreadable, view, kept, applied); !settled) {
    return settled.error();
  }
  if (auto written = WriteRows(roster, group_id, view, applied); !written) {
    return written.error();
  }
  auto now = MetadataOf(roster, group_id);
  if (!now) {
    return now.error();
  }
  GroupMetadata updated = *now;
  updated.owner_identity = held->owner_identity;
  updated.roster_epoch = held->roster_epoch;
  updated.policy.preset = held->preset;
  GroupTitleHeld title = TitleOver(updated, *held, view, gone);
  updated.title = std::move(title.title);
  updated.title_version = title.version;
  if (updated.title != now->title) {
    applied.new_title = updated.title;
  }
  const bool same = updated.owner_identity == now->owner_identity && updated.roster_epoch == now->roster_epoch &&
                    updated.policy.preset == now->policy.preset && updated.title == now->title &&
                    updated.title_version == now->title_version;
  if (!same) { // an unchanged roster writes nothing (each write republishes the account locker)
    if (auto saved = roster.UpsertMetadata(updated); !saved) {
      return saved.error();
    }
  }
  applied.view = std::move(view);
  return applied;
}

namespace {

/** Keeps `change`, whose id is `id`, over the row it `had`. */
Roe<void> Keep(IGroupRosterStore& roster, const GroupChange& change, const std::string& id,
               const StoredGroupChange* had, const int64_t now_ms, const bool line_shown) {
  if (had) {
    const auto existing = ParseChange(*had);
    if (existing && existing->signer_card && !change.signer_card) { // the copy we hold proves at least as much
      if (!line_shown || had->line_shown) {
        return {};
      }
      StoredGroupChange row = *had;
      row.line_shown = true;
      return roster.UpsertGroupChange(row);
    }
  }
  StoredGroupChange row{.group_id = change.group_id,
                        .change_id = id,
                        .change_json = DumpJson(group_change::ToJson(change)),
                        .received_at = had && had->received_at > 0 ? had->received_at : now_ms,
                        .line_shown = line_shown || (had && had->line_shown)};
  if (auto kept = roster.UpsertGroupChange(row); !kept) {
    return kept.error();
  }
  Facts().Note(id, change);
  return {};
}

bool Proves(const CheckedGroupChange& one) {
  return one.proof == GroupChangeProof::Proved || one.proof == GroupChangeProof::NoCard;
}

/** The ids of `fresh` (not held yet, each proved or with no card here) there is a place for, beside `held`. */
std::set<std::string> WithAPlace(const GroupMetadata& metadata, const std::vector<GroupChange>& held,
                                 const std::vector<const CheckedGroupChange*>& fresh, const GroupCardLookup& cards,
                                 const int64_t now_ms, const bool handed_on) {
  std::set<std::string> with;
  const std::optional<GroupRosterStatement> statement = Held(metadata);
  const bool later = statement && std::any_of(fresh.begin(), fresh.end(), [&statement](const CheckedGroupChange* one) {
                       return one->change.base_epoch > statement->roster_epoch;
                     });
  if (!statement || (!later && held.size() + fresh.size() <= std::min(kPlacesUnsettled, kPlacesOfOutsiders))) {
    for (const CheckedGroupChange* one : fresh) {
      if (held.size() + with.size() < kPlacesForAny) {
        with.insert(one->id);
      }
    }
    return with;
  }
  std::vector<GroupChange> all = held;
  for (const CheckedGroupChange* one : fresh) {
    all.push_back(one->change);
  }
  const GroupRosterView view = ComputeRosterChecked(*statement, CheckChanges(all, cards, now_ms), now_ms);
  GroupChangePlaces places(*statement, view, !handed_on);
  for (const GroupChange& change : held) {
    places.Holds(change, group_change::Id(change));
  }
  for (const CheckedGroupChange* one : fresh) {
    if (view.known.contains(one->change.signer) && places.Take(one->change, one->id)) {
      with.insert(one->id);
    }
  }
  return with;
}

} // namespace

Roe<std::map<std::string, ChangeHeld>> HoldChanges(IGroupRosterStore& roster, const std::string& group_id,
                                                   const std::vector<GroupChange>& changes,
                                                   const GroupCardLookup& cards, const int64_t now_ms,
                                                   const Holding& how) {
  auto lock = IGroupRosterStore::LockForUpdate();
  std::map<std::string, ChangeHeld> result;
  auto metadata = roster.LoadMetadata(group_id);
  if (!metadata) {
    return metadata.error();
  }
  std::vector<CheckedGroupChange> checked = CheckChanges(changes, cards, now_ms);
  for (CheckedGroupChange& one : checked) {
    result[one.id] = ChangeHeld::Refused;
    // Of two copies of one change, keep the card one of them carries: it proves the change when no other is here.
    for (const GroupChange& copy : changes) {
      if (!one.change.signer_card && copy.signer_card && copy.signature_b64 == one.change.signature_b64 &&
          group_change::Id(copy) == one.id) {
        one.change.signer_card = copy.signer_card;
      }
    }
  }
  if (!*metadata || (*metadata)->sync_state == GroupSyncState::Dissolved) {
    return result;
  }
  auto stored = roster.ListGroupChanges(group_id);
  if (!stored) {
    return stored.error();
  }
  std::map<std::string, const StoredGroupChange*> had;
  std::vector<GroupChange> held;
  for (const StoredGroupChange& row : *stored) {
    had[row.change_id] = &row;
  }
  std::vector<const CheckedGroupChange*> fresh;
  for (const CheckedGroupChange& one : checked) {
    if (Proves(one) && one.change.group_id == group_id && !had.contains(one.id)) {
      fresh.push_back(&one);
    }
  }
  if (stored->size() >= kMaxHeldChanges) {
    fresh.clear(); // no place for any, and no roster to compute
  }
  if (!fresh.empty()) {
    for (const StoredGroupChange& row : *stored) {
      if (auto change = ParseChange(row)) {
        held.push_back(std::move(*change));
      }
    }
  }
  const std::set<std::string> with =
      fresh.empty() ? std::set<std::string>{} : WithAPlace(**metadata, held, fresh, cards, now_ms, how.handed_on);
  for (const CheckedGroupChange& one : checked) {
    const auto row = had.find(one.id);
    if (!Proves(one) || one.change.group_id != group_id || (row == had.end() && !with.contains(one.id))) {
      continue;
    }
    if (auto kept = Keep(roster, one.change, one.id, row == had.end() ? nullptr : row->second, now_ms, how.line_shown);
        !kept) {
      return kept.error();
    }
    result[one.id] = one.proof == GroupChangeProof::Proved ? ChangeHeld::Proved : ChangeHeld::NoCard;
  }
  return result;
}

Roe<ChangeHeld> HoldChange(IGroupRosterStore& roster, const GroupChange& change, const GroupCardLookup& cards,
                           const int64_t now_ms, const bool line_shown) {
  auto held = HoldChanges(roster, change.group_id, {change}, cards, now_ms, {.line_shown = line_shown});
  if (!held) {
    return held.error();
  }
  return held->empty() ? ChangeHeld::Refused : held->begin()->second;
}

Roe<void> HoldCarried(IGroupRosterStore& roster, const std::vector<GroupChange>& changes, const GroupCardLookup& cards,
                      const int64_t now_ms, const bool line_shown) {
  std::map<std::string, AccountCard> carried;
  for (const GroupChange& change : changes) {
    if (change.signer_card) {
      carried.emplace(change.signer, *change.signer_card);
    }
  }
  std::vector<GroupChange> with_cards = changes;
  for (GroupChange& change : with_cards) {
    if (auto card = carried.find(change.signer); !change.signer_card && card != carried.end()) {
      change.signer_card = card->second;
    }
  }
  if (with_cards.empty()) {
    return {};
  }
  auto held = HoldChanges(roster, changes.front().group_id, with_cards, cards, now_ms,
                          {.line_shown = line_shown, .handed_on = true});
  if (!held) {
    return held.error();
  }
  return {};
}

Roe<void> CheckJoin(IGroupRosterStore& roster, const GroupRosterStatement& statement,
                    const std::vector<GroupChange>& changes, const GroupCardLookup& cards, const int64_t now_ms,
                    const std::string& identity) {
  auto metadata = MetadataOf(roster, statement.group_id);
  if (!metadata) {
    return metadata.error();
  }
  if (statement.dissolved) {
    return Error("the group was dissolved");
  }
  if (auto valid = VerifyFor(*metadata, statement); !valid) {
    return valid.error();
  }
  std::vector<GroupChange> all = HeldChanges(roster, statement.group_id);
  std::map<std::string, AccountCard> carried;
  for (const GroupChange& change : changes) {
    if (change.signer_card) {
      carried.emplace(change.signer, *change.signer_card);
    }
  }
  for (GroupChange change : changes) {
    if (auto card = carried.find(change.signer); !change.signer_card && card != carried.end()) {
      change.signer_card = card->second;
    }
    all.push_back(std::move(change));
  }
  const GroupRosterView view = ComputeRosterChecked(statement, CheckChanges(all, cards, now_ms), now_ms);
  if (!view.Lists(identity)) {
    return Error("the roster it proves does not have us");
  }
  return {};
}

Roe<ChangeReceived> ReceiveChange(IGroupRosterStore& roster, const GroupChange& change, const GroupCardLookup& cards,
                                  const int64_t now_ms) {
  auto lock = IGroupRosterStore::LockForUpdate();
  ChangeReceived received;
  auto held = HoldChange(roster, change, cards, now_ms);
  if (!held) {
    return held.error();
  }
  received.held = *held;
  if (*held == ChangeHeld::Refused) {
    return received;
  }
  auto applied = ApplyView(roster, change.group_id, cards, now_ms);
  if (!applied) {
    return applied.error();
  }
  received.applied = std::move(*applied);
  if (received.applied.view && !received.applied.view->known.contains(change.signer)) {
    received.held = ChangeHeld::UnknownSigner;
  }
  return received;
}

namespace {

/**
 * What a leave or a removal of `signer` keeps: their held changes that count on the roster held here. A rename another
 * one won over counts too, and so does an add its member's leave undid (that member's own adds stand on it).
 */
std::vector<std::string> CountedBy(IGroupRosterStore& roster, const GroupMetadata& metadata, const std::string& signer,
                                   const GroupCardLookup& cards, const int64_t now_ms) {
  std::vector<GroupRosterStatementMember> rows;
  if (auto members = roster.ListMembers(metadata.group_id)) {
    for (const GroupRosterMember& m : *members) {
      rows.push_back({.identity = m.member_identity, .role = m.role, .joined_at = m.joined_at, .added_by = m.added_by});
    }
  }
  GroupRosterStatement base;
  const GroupRosterView view = FoldBase(roster, metadata, rows, cards, now_ms, base);
  std::vector<std::string> ids;
  for (const GroupChangeVerdict& v : view.verdicts) {
    const bool counts = v.status == GroupChangeStatus::Applied || v.status == GroupChangeStatus::Superseded ||
                        (v.status == GroupChangeStatus::Undone && v.reason == GroupChangeReason::NamedByLeave);
    if (v.signer == signer && counts) {
      ids.push_back(v.id);
    }
  }
  return ids;
}

} // namespace

Roe<GroupChange> DraftLeave(IGroupRosterStore& roster, const std::string& group_id, const std::string& local_identity,
                            const std::string& local_device, const GroupCardLookup& cards, const int64_t now_ms) {
  auto change = DraftOn(roster, group_id, local_identity, local_device, GroupChangeKind::Leave, now_ms);
  if (!change) {
    return change.error();
  }
  auto metadata = MetadataOf(roster, group_id);
  if (!metadata) {
    return metadata.error();
  }
  if (metadata->owner_identity == local_identity) {
    return Error("Owner must transfer ownership before leaving");
  }
  const std::vector<GroupChange> held = HeldChanges(roster, group_id);
  change->adds = NamedAdds(held, local_identity, Held(*metadata));
  change->keeps = CountedBy(roster, *metadata, local_identity, cards, now_ms);
  Bound(change->keeps);
  return change;
}

Roe<GroupChange> DraftRemove(IGroupRosterStore& roster, const std::string& group_id, const std::string& local_identity,
                             const std::string& local_device, const std::string& member, const GroupCardLookup& cards,
                             const int64_t now_ms) {
  auto change = DraftOn(roster, group_id, local_identity, local_device, GroupChangeKind::Remove, now_ms);
  if (!change) {
    return change.error();
  }
  if (member.empty() || member == local_identity) {
    return Error("Choose someone else to remove");
  }
  auto metadata = MetadataOf(roster, group_id);
  if (!metadata) {
    return metadata.error();
  }
  auto self = roster.FindMember(group_id, local_identity);
  auto target = roster.FindMember(group_id, member);
  if (!self || !target) {
    return !self ? self.error() : target.error();
  }
  if (!*self || !*target) {
    return Error("Not a member of this group");
  }
  if (!GroupAllows(GroupAction::Remove, (*self)->role, metadata->policy.preset, (*target)->role)) {
    return Error("Only the owner removes admins; admins remove members");
  }
  const std::vector<GroupChange> held = HeldChanges(roster, group_id);
  change->member = member;
  change->adds = NamedAdds(held, member, Held(*metadata));
  change->keeps = CountedBy(roster, *metadata, member, cards, now_ms);
  Bound(change->keeps);
  return change;
}

std::string VerdictLine(const GroupChange& change, const std::optional<GroupRosterView>& view) {
  std::ostringstream out;
  out << "kind=" << group_change::KindToString(change.kind) << " group_id=" << change.group_id;
  if (!view) {
    out << " view=none (no statement, or one older than the roster's)";
    return out.str();
  }
  const GroupChangeVerdict* verdict = view->Verdict(group_change::Id(change));
  if (!verdict) {
    out << " verdict=none";
    return out.str();
  }
  const std::string& about = change.kind == GroupChangeKind::Leave ? change.signer : change.member;
  out << " status=" << GroupChangeStatusToString(verdict->status)
      << " reason=" << GroupChangeReasonToString(verdict->reason) << " statement_epoch=" << view->statement_epoch
      << " base_epoch=" << change.base_epoch << " names_adds=" << change.adds.size();
  if (!about.empty()) {
    out << (view->Lists(about) ? " listed=1" : " listed=0");
  }
  return out.str();
}

std::optional<GroupRosterView> CurrentView(IGroupRosterStore& roster, const std::string& group_id,
                                           const GroupCardLookup& cards, const int64_t now_ms) {
  auto metadata = roster.LoadMetadata(group_id);
  if (!metadata || !*metadata) {
    return std::nullopt;
  }
  const std::optional<GroupRosterStatement> held = Held(**metadata);
  if (!held) {
    return std::nullopt;
  }
  return ComputeRosterChecked(*held, CheckChanges(HeldChanges(roster, group_id), cards, now_ms), now_ms);
}

GroupTitleHeld TitleHeld(IGroupRosterStore& roster, const GroupMetadata& metadata, const GroupCardLookup& cards,
                         const int64_t now_ms) {
  const std::optional<GroupRosterStatement> held = Held(metadata);
  const auto view = held ? CurrentView(roster, metadata.group_id, cards, now_ms) : std::nullopt;
  return view ? TitleOver(metadata, *held, *view)
              : GroupTitleHeld{.title = metadata.title, .version = metadata.title_version};
}

bool RenameFitsAMessage(IGroupRosterStore& roster, const GroupMetadata& metadata, const GroupCardLookup& cards,
                        const int64_t now_ms) {
  const uint64_t version = TitleHeld(roster, metadata, cards, now_ms).version;
  const std::optional<GroupRosterStatement> held = Held(metadata);
  return group_title::HasRoom(version) && (!held || group_title::Counts(version + 1, held->title_version));
}

std::optional<GroupRemovedMember> RemovedEntry(IGroupRosterStore& roster, const std::string& group_id,
                                               const std::string& member, const GroupCardLookup& cards,
                                               const int64_t now_ms) {
  auto metadata = roster.LoadMetadata(group_id);
  if (!metadata || !*metadata) {
    return std::nullopt;
  }
  // The statement's entry first: a re-admit of someone it lists must name exactly that removal (R2).
  if (const std::optional<GroupRosterStatement> held = Held(**metadata)) {
    for (const GroupRemovedMember& r : held->removed) {
      if (r.identity == member) {
        return r;
      }
    }
  }
  const std::optional<GroupRosterView> view = CurrentView(roster, group_id, cards, now_ms);
  if (!view || view->Lists(member)) {
    return std::nullopt;
  }
  for (const GroupRemovedMember& r : view->removed) {
    if (r.identity == member) {
      return r;
    }
  }
  return std::nullopt;
}

namespace {

/** Our role in the group as the roster we hold has it (nullopt: not in it). */
std::optional<MemberRole> OwnRole(IGroupRosterStore& roster, const GroupMetadata& metadata,
                                  const std::string& local_identity) {
  if (metadata.owner_identity == local_identity) {
    return MemberRole::Owner;
  }
  auto self = roster.FindMember(metadata.group_id, local_identity);
  if (!self || !*self) {
    return std::nullopt;
  }
  return (*self)->role;
}

/** An add of `member` by us: for the invite `invite_nonce`, or for a join by the link `link_id`. */
Roe<GroupChange> DraftAddOf(IGroupRosterStore& roster, const std::string& group_id, const std::string& local_identity,
                            const std::string& local_device, const std::string& member, const std::string& invite_nonce,
                            const std::string& link_id, const GroupCardLookup& cards, const int64_t now_ms) {
  auto change = DraftOn(roster, group_id, local_identity, local_device, GroupChangeKind::Add, now_ms);
  if (!change) {
    return change.error();
  }
  if (member.empty() || member == local_identity || invite_nonce.empty() == link_id.empty()) {
    return Error("An add names someone else and the invite or link it answers");
  }
  auto metadata = MetadataOf(roster, group_id);
  if (!metadata) {
    return metadata.error();
  }
  const std::optional<MemberRole> role = OwnRole(roster, *metadata, local_identity);
  if (!role || !GroupAllows(GroupAction::Invite, *role, metadata->policy.preset)) {
    return Error(kGroupInviteNotAllowedError);
  }
  if (auto in = roster.IsMember(group_id, member); in && *in) {
    return Error(kGroupAlreadyMemberError);
  }
  if (const auto removed = RemovedEntry(roster, group_id, member, cards, now_ms)) {
    // R2: only the owner or an admin brings them back, by an invite (a join by link is never a re-admit).
    if (!link_id.empty() || !GroupAllows(GroupAction::Readmit, *role, metadata->policy.preset)) {
      return Error(kGroupInviteRemovedError);
    }
    change->readmits = removed->removal;
  }
  change->member = member;
  change->invite_nonce = invite_nonce;
  change->link_id = link_id;
  return change;
}

/** The link `link_id` as the roster holds it now, live or ended; none when it does not know it. */
std::optional<GroupInviteLink> KnownLink(const GroupRosterView& view, const std::string& link_id) {
  if (const GroupInviteLink* live = view.LiveLink(link_id)) {
    return *live;
  }
  if (const GroupEndedLink* ended = view.EndedLink(link_id)) {
    return ended->link;
  }
  return std::nullopt;
}

} // namespace

Roe<GroupChange> DraftAdd(IGroupRosterStore& roster, const std::string& group_id, const std::string& local_identity,
                          const std::string& local_device, const std::string& member, const std::string& invite_nonce,
                          const GroupCardLookup& cards, const int64_t now_ms) {
  if (invite_nonce.empty()) {
    return Error("An add names the invite it answers");
  }
  return DraftAddOf(roster, group_id, local_identity, local_device, member, invite_nonce, {}, cards, now_ms);
}

Roe<GroupChange> DraftLinkJoin(IGroupRosterStore& roster, const std::string& group_id,
                               const std::string& local_identity, const std::string& local_device,
                               const std::string& member, const std::string& link_id, const GroupCardLookup& cards,
                               const int64_t now_ms) {
  if (link_id.empty()) {
    return Error("A join by link names its link");
  }
  return DraftAddOf(roster, group_id, local_identity, local_device, member, {}, link_id, cards, now_ms);
}

OwnLinks OwnLinksIn(IGroupRosterStore& roster, const GroupRosterView& view, const std::string& local_identity) {
  OwnLinks own;
  for (const GroupInviteLink& link : view.links) {
    own.running += link.maker == local_identity ? 1 : 0;
  }
  std::set<std::string> revoked_by_us;
  for (const GroupChange& change : HeldChanges(roster, view.group_id)) {
    if (change.kind == GroupChangeKind::LinkRevoke && change.signer == local_identity) {
      revoked_by_us.insert(change.link_id);
    }
  }
  for (const GroupEndedLink& ended : view.ended_links) {
    if (ended.link.maker != local_identity) {
      continue;
    }
    if (ended.end == GroupLinkEnd::Expired) {
      own.expired.push_back(ended.link);
    } else if (ended.end == GroupLinkEnd::Revoked && !revoked_by_us.contains(ended.link.link_id)) {
      ++own.revoked_by_others;
    }
  }
  std::sort(own.expired.begin(), own.expired.end(), [](const GroupInviteLink& a, const GroupInviteLink& b) {
    return a.expires_at != b.expires_at ? a.expires_at < b.expires_at : a.link_id < b.link_id;
  });
  return own;
}

Roe<GroupChange> DraftLinkAdd(IGroupRosterStore& roster, const std::string& group_id, const std::string& local_identity,
                              const std::string& local_device, const std::string& link_id,
                              const std::string& secret_hash, const int64_t expires_at, const uint64_t max_uses,
                              const GroupCardLookup& cards, const int64_t now_ms) {
  auto change = DraftOn(roster, group_id, local_identity, local_device, GroupChangeKind::LinkAdd, now_ms);
  if (!change) {
    return change.error();
  }
  if (link_id.empty() || secret_hash.empty() || expires_at <= now_ms) {
    return Error("A link has its id, its secret's hash and an expiry to come");
  }
  auto metadata = MetadataOf(roster, group_id);
  if (!metadata) {
    return metadata.error();
  }
  const std::optional<MemberRole> role = OwnRole(roster, *metadata, local_identity);
  if (!role || !GroupAllows(GroupAction::MakeInviteLink, *role, metadata->policy.preset)) {
    return Error(kGroupLinkNotAllowedError);
  }
  const std::optional<GroupRosterView> view = CurrentView(roster, group_id, cards, now_ms);
  if (view && KnownLink(*view, link_id)) {
    return Error("That link id is taken");
  } else if (view) {
    const OwnLinks own = OwnLinksIn(roster, *view, local_identity);
    if (own.running + own.expired.size() >= kMaxLiveLinks) {
      return Error(kGroupLinksAtMostError);
    }
    if (own.running + own.expired.size() + own.revoked_by_others >= kMaxLiveLinks) {
      return Error(kGroupLinkPlaceSoonError);
    }
  }
  if (const auto held = Held(*metadata); held && view &&
                                         !HasRoomForALink(*held, *view,
                                                          {.link_id = link_id,
                                                           .secret_hash = secret_hash,
                                                           .maker = local_identity,
                                                           .expires_at = expires_at,
                                                           .max_uses = max_uses})) {
    return Error(kGroupLinkNoRoomError);
  }
  change->link_id = link_id;
  change->secret_hash = secret_hash;
  change->expires_at = expires_at;
  change->max_uses = max_uses;
  return change;
}

Roe<GroupChange> DraftLinkRevoke(IGroupRosterStore& roster, const std::string& group_id,
                                 const std::string& local_identity, const std::string& local_device,
                                 const std::string& link_id, const GroupCardLookup& cards, const int64_t now_ms) {
  auto change = DraftOn(roster, group_id, local_identity, local_device, GroupChangeKind::LinkRevoke, now_ms);
  if (!change) {
    return change.error();
  }
  auto metadata = MetadataOf(roster, group_id);
  if (!metadata) {
    return metadata.error();
  }
  const std::optional<GroupRosterView> view = CurrentView(roster, group_id, cards, now_ms);
  const GroupInviteLink* link = view ? view->LiveLink(link_id) : nullptr;
  if (const GroupEndedLink* ended = view ? view->EndedLink(link_id) : nullptr;
      ended && ended->end == GroupLinkEnd::Expired && ended->link.maker == local_identity) {
    link = &ended->link; // ours, to free its place
  }
  if (!link) {
    return Error(kGroupLinkGoneError);
  }
  const std::optional<MemberRole> role = OwnRole(roster, *metadata, local_identity);
  const bool own = link->maker == local_identity;
  if (!role || (!own && !GroupAllows(GroupAction::RevokeInviteLink, *role, metadata->policy.preset))) {
    return Error(kGroupLinkRevokeNotAllowedError);
  }
  change->link_id = link_id;
  return change;
}

Roe<GroupChange> DraftRename(IGroupRosterStore& roster, const std::string& group_id, const std::string& local_identity,
                             const std::string& local_device, const std::string& title, const GroupCardLookup& cards,
                             const int64_t now_ms) {
  auto change = DraftOn(roster, group_id, local_identity, local_device, GroupChangeKind::Rename, now_ms);
  if (!change) {
    return change.error();
  }
  if (title.empty() || title.size() > group_change::kMaxTitleBytes) {
    return Error("Group title required");
  }
  auto metadata = MetadataOf(roster, group_id);
  if (!metadata) {
    return metadata.error();
  }
  const std::optional<MemberRole> role = OwnRole(roster, *metadata, local_identity);
  if (!role || !GroupAllows(GroupAction::Rename, *role, metadata->policy.preset)) {
    return Error(kGroupRenameNotAllowedError);
  }
  change->title = title;
  const std::optional<GroupRosterStatement> held = Held(*metadata);
  if (!held) {
    change->title_version = metadata->title_version + 1; // nothing to compare it with yet
    return change;
  }
  std::vector<CheckedGroupChange> changes = CheckChanges(HeldChanges(roster, group_id), cards, now_ms);
  const uint64_t counted =
      std::max(held->title_version, TitleOver(*metadata, *held, ComputeRosterChecked(*held, changes, now_ms)).version);
  const uint64_t reach = std::min(held->title_version, group_title::kLastVersion - group_title::kMaxVersionStep) +
                         group_title::kMaxVersionStep;
  change->title_version = std::min(counted, reach - 1) + 1;
  const std::string id = group_change::Id(*change);
  changes.push_back({.change = *change, .id = id, .proof = GroupChangeProof::Proved, .device_current = true});
  const GroupRosterView with = ComputeRosterChecked(*held, changes, now_ms);
  const GroupChangeVerdict* verdict = with.Verdict(id);
  if (!verdict || verdict->reason == GroupChangeReason::LostRename ||
      verdict->reason == GroupChangeReason::OlderTitle) {
    return Error(kGroupRenameNotSetError);
  }
  return change;
}

Roe<GroupChange> DraftPicture(IGroupRosterStore& roster, const std::string& group_id, const std::string& local_identity,
                              const std::string& local_device, const std::optional<content::SealedPicture>& picture,
                              const std::vector<RelayId>& relays, const GroupCardLookup& cards, const int64_t now_ms) {
  auto change = DraftOn(roster, group_id, local_identity, local_device, GroupChangeKind::Rename, now_ms);
  if (!change) {
    return change.error();
  }
  auto metadata = MetadataOf(roster, group_id);
  if (!metadata) {
    return metadata.error();
  }
  const std::optional<GroupRosterStatement> held = Held(*metadata);
  if (!held) {
    return Error(kGroupCheckingError); // no statement to judge it against yet
  }
  const std::optional<MemberRole> role = OwnRole(roster, *metadata, local_identity);
  if (!role || !GroupAllows(GroupAction::Rename, *role, metadata->policy.preset)) {
    return Error(kGroupRenameNotAllowedError);
  }
  const bool renamed = held->title_version > 0;
  change->title = renamed || metadata->title.empty() ? held->title : metadata->title;
  change->title_version = renamed ? held->title_version : 1;

  std::vector<CheckedGroupChange> changes = CheckChanges(HeldChanges(roster, group_id), cards, now_ms);
  const GroupRosterView before = ComputeRosterChecked(*held, changes, now_ms);
  const std::optional<GroupPicture> stated = group_picture::Of(*held);
  const uint64_t from = stated ? stated->version : 0;
  const std::optional<GroupPicture> counted = before.Picture();
  const uint64_t now = counted ? counted->version : 0;
  // One above what counts (never below the statement's), within the step the rules allow above the statement's.
  const uint64_t above = std::min(now - from + 1, group_entries::kMaxVersionStep);
  if (above > std::numeric_limits<uint64_t>::max() - from) {
    return Error(kGroupPictureNotSetError);
  }
  const auto value = group_picture::Encode(
      {.version = from + above, .picture = picture, .relays = picture ? relays : std::vector<RelayId>{}});
  if (!value) {
    return value.error();
  }
  auto ext = group_entries::With({}, group_entries::kPicture, *value);
  if (!ext) {
    return ext.error();
  }
  change->ext = std::move(*ext);
  const std::string id = group_change::Id(*change);
  changes.push_back({.change = *change, .id = id, .proof = GroupChangeProof::Proved, .device_current = true});
  if (ComputeRosterChecked(*held, changes, now_ms).EntryChange(group_entries::kPicture) != id) {
    return Error(kGroupPictureNotSetError);
  }
  return change;
}

std::vector<std::string> RemovableAddedBy(IGroupRosterStore& roster, const std::string& group_id,
                                          const std::string& local_identity, const std::string& account) {
  std::vector<std::string> targets;
  auto metadata = roster.LoadMetadata(group_id);
  auto members = roster.ListMembers(group_id);
  if (!metadata || !*metadata || !members || account.empty()) {
    return targets;
  }
  const std::optional<MemberRole> role = OwnRole(roster, **metadata, local_identity);
  if (!role) {
    return targets;
  }
  for (const GroupRosterMember& m : *members) {
    const MemberRole target = m.member_identity == (*metadata)->owner_identity ? MemberRole::Owner : m.role;
    if (m.added_by == account && m.member_identity != account && m.member_identity != local_identity &&
        GroupAllows(GroupAction::Remove, *role, (*metadata)->policy.preset, target)) {
      targets.push_back(m.member_identity); // an admin someone added stays: only the owner removes admins
    }
  }
  std::sort(targets.begin(), targets.end());
  return targets;
}

std::vector<std::string> RemovedBy(IGroupRosterStore& roster, const std::string& group_id, const std::string& account,
                                   const GroupCardLookup& cards, const int64_t now_ms) {
  std::vector<std::string> removed;
  const std::optional<GroupRosterView> view = CurrentView(roster, group_id, cards, now_ms);
  if (!view || account.empty()) {
    return removed;
  }
  for (const GroupRemovedMember& r : view->removed) {
    if (r.removed_by == account && !view->Lists(r.identity)) {
      removed.push_back(r.identity);
    }
  }
  return removed;
}

GroupRosterView FoldBase(IGroupRosterStore& roster, const GroupMetadata& metadata,
                         const std::vector<GroupRosterStatementMember>& rows, const GroupCardLookup& cards,
                         const int64_t now_ms, GroupRosterStatement& base) {
  if (auto held = Held(metadata)) {
    base = std::move(*held);
  } else {
    base = GroupRosterStatement{};
    base.group_id = metadata.group_id;
    base.members = rows;
    base.preset = metadata.policy.preset;
    base.owner_identity = metadata.owner_identity;
  }
  return ComputeRosterChecked(base, CheckChanges(HeldChanges(roster, metadata.group_id), cards, now_ms), now_ms);
}

bool Fits(const GroupRosterStatement& draft, const size_t beside) {
  constexpr size_t kSignatureChars = 4416; // ML-DSA-65's, typed, in base64
  GroupRosterStatement with = draft;
  with.owner_signature_b64.assign(kSignatureChars, 'A');
  return group_roster_sync_codec::EncodeStatement(with).size() + beside <= group_roster_sync_codec::kMaxStatementBytes;
}

namespace {

/**
 * A draft too large for a message leaves links out: of makers with more than kMaxLiveLinks (from before there was a most),
 * those that expire first, and no more than it takes. A link is never left out only for being past the most.
 */
void MakeRoomInLinks(GroupRosterStatement& draft) {
  while (!Fits(draft)) {
    std::map<std::string, size_t> of;
    for (const GroupInviteLink& link : draft.links) {
      ++of[link.maker];
    }
    auto first = draft.links.end();
    for (auto link = draft.links.begin(); link != draft.links.end(); ++link) {
      if (of[link->maker] > kMaxLiveLinks &&
          (first == draft.links.end() ||
           std::tie(link->expires_at, link->link_id) < std::tie(first->expires_at, first->link_id))) {
        first = link;
      }
    }
    if (first == draft.links.end()) {
      return;
    }
    draft.links.erase(first);
  }
}

/**
 * `draft`, which names no change yet, leaves accounts removed out until kFreeForNames is free, or kRemovedBeforeLinks are
 * left: those `before` lists first, and of the older or of the new ones by their removals' ids. Nothing says which has been
 * out the longest, but every device of the owner's leaves out the same, and no one chooses their place by their account.
 * An add of theirs from before is below the floor by then; what goes with the row is what kept a member from bringing them
 * in again.
 */
void MakeRoomInRemoved(const GroupRosterStatement& before, GroupRosterStatement& draft) {
  if (Fits(draft, kFreeForNames)) {
    return;
  }
  std::set<std::string> listed;
  for (const GroupRemovedMember& r : before.removed) {
    listed.insert(r.removal);
  }
  std::vector<GroupRemovedMember> all = std::move(draft.removed);
  std::sort(all.begin(), all.end(), [&listed](const GroupRemovedMember& a, const GroupRemovedMember& b) {
    const bool a_new = !listed.contains(a.removal);
    const bool b_new = !listed.contains(b.removal);
    return std::tie(a_new, a.removal, a.identity) < std::tie(b_new, b.removal, b.identity);
  });
  const auto without = [&all, &draft](const size_t first) {
    draft.removed.assign(all.begin() + static_cast<std::ptrdiff_t>(first), all.end());
  };
  // Each row is as long as the next: halve what is left to look at, not one encoding for each of hundreds.
  size_t low = 0;
  size_t high = all.size() > kRemovedBeforeLinks ? all.size() - kRemovedBeforeLinks : 0;
  while (low < high) {
    const size_t middle = low + ((high - low) / 2);
    without(middle);
    if (Fits(draft, kFreeForNames)) {
      high = middle;
    } else {
      low = middle + 1;
    }
  }
  without(low);
}

/**
 * Still too large, `draft` leaves links out until kFreeForNames is free: first one of each maker's two, the one that expires
 * first, so that nobody loses an only link to another's second; then those that expire first.
 */
void LeaveLinksOut(GroupRosterStatement& draft) {
  std::vector<GroupInviteLink> links = std::move(draft.links);
  std::sort(links.begin(), links.end(), [](const GroupInviteLink& a, const GroupInviteLink& b) {
    return std::tie(a.expires_at, a.link_id) < std::tie(b.expires_at, b.link_id);
  });
  std::map<std::string, size_t> of;
  for (const GroupInviteLink& link : links) {
    ++of[link.maker];
  }
  std::vector<GroupInviteLink> all; // in the order they go
  std::vector<GroupInviteLink> last;
  for (GroupInviteLink& link : links) {
    size_t& more = of[link.maker];
    (more > 1 ? all : last).push_back(std::move(link));
    --more;
  }
  all.insert(all.end(), std::make_move_iterator(last.begin()), std::make_move_iterator(last.end()));
  size_t low = 0; // as for the accounts removed: each link is about as long as the next
  size_t high = all.size();
  while (low < high) {
    const size_t middle = low + ((high - low) / 2);
    draft.links.assign(all.begin() + static_cast<std::ptrdiff_t>(middle), all.end());
    if (Fits(draft, kFreeForNames)) {
      high = middle;
    } else {
      low = middle + 1;
    }
  }
  draft.links.assign(all.begin() + static_cast<std::ptrdiff_t>(low), all.end());
}

/**
 * `draft` names as many of the changes in `draft.folded`, those that say a later statement, as it has room for: first those
 * of accounts it lists, as members or as removed. No device holds one of `held` whose signer it does not know once it has
 * the statement. Another that finds no room is taken in as they all are, and stays held: the next fold names it. How many
 * those are.
 */
size_t MakeRoomInNames(const std::vector<GroupChange>& held, GroupRosterStatement& draft) {
  if (Fits(draft)) {
    return 0;
  }
  std::set<std::string> known;
  for (const GroupRosterStatementMember& m : draft.members) {
    known.insert(m.identity);
  }
  for (const GroupRemovedMember& r : draft.removed) {
    known.insert(r.identity);
  }
  std::set<std::string> by_no_one_known;
  for (const GroupChange& change : held) {
    if (!known.contains(change.signer)) {
      by_no_one_known.insert(group_change::Id(change));
    }
  }
  std::vector<GroupFoldedChange> all = std::move(draft.folded);
  const auto needed = std::stable_partition(all.begin(), all.end(), [&by_no_one_known](const GroupFoldedChange& f) {
    return !by_no_one_known.contains(f.id);
  });
  const auto need = static_cast<size_t>(needed - all.begin());
  size_t fit = 0;
  size_t past = all.size();
  while (past - fit > 1) {
    const size_t middle = fit + ((past - fit) / 2);
    draft.folded.assign(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(middle));
    (Fits(draft) ? fit : past) = middle;
  }
  draft.folded.assign(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(fit));
  return need > fit ? need - fit : 0;
}

/** What each says is the same, their epochs and floors apart. */
bool SaysTheSame(const GroupRosterStatement& a, const GroupRosterStatement& b) {
  GroupRosterStatement as = a;
  as.roster_epoch = b.roster_epoch;
  as.change_floor_epoch = b.change_floor_epoch;
  return group_roster_statement::SignBytes(as) == group_roster_statement::SignBytes(b);
}

} // namespace

GroupHandOver HandOverOf(const GroupMetadata& metadata) {
  const std::optional<GroupRosterStatement> held = Held(metadata);
  if (!held) {
    return {};
  }
  // With the hand-over to someone new the chain kept is one longer. The past owner at its beginning would be the owner: their
  // own transfer is not needed then, and it is no longer than now.
  const std::vector<GroupOwnerTransfer> kept =
      group_roster_statement::KeptChain(held->owner_chain, held->owner_identity);
  if (kept.size() < kMaxHandOversKept) {
    return {};
  }
  return {.to_anyone = false, .only_to = kept.front().from_identity};
}

bool HasRoomForALink(const GroupRosterStatement& held, const GroupRosterView& view, const GroupInviteLink& link) {
  GroupRosterStatement with = held;
  with.owner_chain = group_roster_statement::KeptChain(held.owner_chain, held.owner_identity);
  with.members.clear();
  for (const GroupRosterViewMember& m : view.members) {
    with.members.push_back({.identity = m.identity, .role = m.role, .joined_at = m.joined_at, .added_by = m.added_by});
  }
  with.links = view.links;
  with.links.push_back(link);
  with.removed = view.removed;
  with.removed.resize(std::min(with.removed.size(), kRemovedBeforeLinks));
  with.folded.clear();
  return Fits(with, kFreeForNames);
}

GroupRosterStatement OwnerDraft(IGroupRosterStore& roster, const GroupMetadata& metadata,
                                const std::vector<GroupRosterStatementMember>& rows,
                                const std::vector<std::string>& edited, std::vector<GroupOwnerTransfer> chain,
                                const std::string& owner_identity, const std::string& owner_key_b64,
                                const GroupCardLookup& cards, const int64_t now_ms, std::vector<std::string>* rows_off,
                                OwnerDraftLeftOut* left_out) {
  GroupRosterStatement base;
  const GroupRosterView view = FoldBase(roster, metadata, rows, cards, now_ms, base);
  const auto is_edited = [&edited](const std::string& identity) {
    return std::find(edited.begin(), edited.end(), identity) != edited.end();
  };
  GroupRosterStatement draft;
  draft.group_id = metadata.group_id;
  draft.roster_epoch = std::max(metadata.roster_epoch, base.roster_epoch);
  // What is past the bounds on a change (kept from before them) goes: no change can name it again.
  OwnerDraftLeftOut out;
  for (const GroupRosterViewMember& m : view.members) {
    if (is_edited(m.identity)) {
      continue;
    }
    if (!group_change::NamesAnAccount(m.identity)) {
      ++out.past_bounds;
      continue;
    }
    draft.members.push_back({.identity = m.identity, .role = m.role, .joined_at = m.joined_at, .added_by = m.added_by});
  }
  for (const GroupRosterStatementMember& r : rows) {
    if (is_edited(r.identity)) {
      draft.members.push_back(r);
    }
  }
  if (rows_off) {
    rows_off->clear();
    for (const GroupRosterStatementMember& r : rows) {
      const GroupRosterViewMember* in_view = view.Find(r.identity);
      if (!is_edited(r.identity) && (!in_view || in_view->role != r.role)) {
        rows_off->push_back(r.identity); // a row the view does not list, or lists with another role
      }
    }
    for (const GroupRosterViewMember& m : view.members) {
      const bool has_row = std::any_of(rows.begin(), rows.end(),
                                       [&m](const GroupRosterStatementMember& r) { return r.identity == m.identity; });
      if (!is_edited(m.identity) && !has_row) {
        rows_off->push_back(m.identity); // listed by the view, with no row (F5)
      }
    }
  }
  draft.owner_chain = group_roster_statement::KeptChain(std::move(chain), owner_identity);
  draft.preset = metadata.policy.preset;
  GroupTitleHeld title{.title = metadata.title, .version = metadata.title_version};
  if (!base.owner_signature_b64.empty()) { // before the first statement there is nothing to compare it with
    title = TitleOver(metadata, base, view);
  }
  draft.title = title.title;
  const auto set_title_version = [&draft, &title] {
    draft.title_version =
        group_title::HasRoom(title.version) ? title.version : group_title::StartOver(draft.roster_epoch);
  };
  set_title_version();
  for (const GroupRemovedMember& r : view.removed) {
    if (draft.Lists(r.identity)) {
      continue; // one the owner brought back is a member, not removed
    }
    if (!group_change::NamesAnAccount(r.identity)) {
      ++out.past_bounds;
      continue;
    }
    draft.removed.push_back(r);
  }
  for (const GroupInviteLink& l : view.links) {
    if (!draft.Lists(l.maker)) {
      continue;
    }
    if (!group_change::IsAnId(l.link_id) || !group_change::IsAnId(l.secret_hash)) {
      ++out.past_bounds;
      continue;
    }
    draft.links.push_back(l);
  }
  draft.owner_identity = owner_identity;
  draft.owner_public_key_b64 = owner_key_b64;
  FoldInto(base, view, draft);
  const std::size_t links = draft.links.size();
  MakeRoomInLinks(draft);
  out.links_for_room = links - draft.links.size();
  if (!Fits(draft)) {
    if (!base.owner_signature_b64.empty() && draft.roster_epoch == base.roster_epoch) {
      draft.roster_epoch += 1;
      set_title_version();
    }
    FoldInto(base, view, draft, GroupFoldFloor::AtTheStatement);
    out.settled_all = true;
    // A name is for one statement, and a removed account's row keeps them out for good: names push none out.
    std::vector<GroupFoldedChange> names = std::move(draft.folded);
    draft.folded.clear();
    const std::size_t removed = draft.removed.size();
    MakeRoomInRemoved(base, draft);
    out.removed_for_room = removed - draft.removed.size();
    if (!Fits(draft, kFreeForNames)) {
      LeaveLinksOut(draft);
      out.links_for_room = links - draft.links.size();
    }
    draft.folded = std::move(names);
    out.names_for_room = MakeRoomInNames(HeldChanges(roster, metadata.group_id), draft);
    if (!base.owner_signature_b64.empty() && SaysTheSame(draft, base)) {
      draft = base; // over the most with nothing to give: no statement after another for that
      draft.owner_signature_b64.clear();
      out.names_for_room = 0;
    }
  }
  if (left_out) {
    *left_out = out;
  }
  const bool same_epoch = !base.owner_signature_b64.empty() && draft.roster_epoch == base.roster_epoch;
  if (same_epoch && group_roster_statement::SignBytes(draft) != group_roster_statement::SignBytes(base)) {
    draft.roster_epoch += 1; // it says something new: never two statements at one epoch
    set_title_version();
    FoldInto(base, view, draft);
  }
  return draft;
}

bool HoldsFoldable(IGroupRosterStore& roster, const std::string& group_id, const GroupCardLookup& cards,
                   const int64_t now_ms) {
  auto metadata = roster.LoadMetadata(group_id);
  if (!metadata || !*metadata || (*metadata)->sync_state != GroupSyncState::Active) {
    return false;
  }
  std::vector<GroupRosterStatementMember> rows;
  if (auto members = roster.ListMembers(group_id)) {
    for (const GroupRosterMember& m : *members) {
      rows.push_back({.identity = m.member_identity, .role = m.role, .joined_at = m.joined_at, .added_by = m.added_by});
    }
  }
  GroupRosterStatement base;
  const GroupRosterView view = FoldBase(roster, **metadata, rows, cards, now_ms, base);
  if (!group_title::HasRoom(base.title_version) ||
      std::any_of(view.verdicts.begin(), view.verdicts.end(), [](const GroupChangeVerdict& v) { return FoldsIn(v); })) {
    return true;
  }
  GroupRosterStatement next = base; // an entry whose change an earlier fold left out of its statement
  FoldInto(base, view, next);
  return next.ext != base.ext;
}

std::vector<std::string> GroupsWithChangesBy(IGroupRosterStore& roster, const std::string& signer) {
  std::vector<std::string> groups;
  auto ids = roster.ListGroupsWithChanges();
  if (!ids) {
    return groups;
  }
  for (const std::string& group_id : *ids) {
    const std::vector<GroupChange> held = HeldChanges(roster, group_id);
    if (std::any_of(held.begin(), held.end(), [&](const GroupChange& c) { return c.signer == signer; })) {
      groups.push_back(group_id);
    }
  }
  return groups;
}

GroupCopyState CopyState(IGroupRosterStore& roster, const std::string& group_id) {
  GroupCopyState state;
  std::optional<GroupRosterStatement> held;
  auto metadata = roster.LoadMetadata(group_id);
  if (metadata && *metadata) {
    held = Held(**metadata);
    state.statement_epoch = held ? held->roster_epoch : 0;
  }
  std::vector<std::string> ids;
  if (auto stored = roster.ListGroupChanges(group_id)) {
    for (const StoredGroupChange& row : *stored) {
      const std::optional<ChangeFacts> facts = held ? Facts().Of(row) : std::nullopt;
      if (!facts || !Settles(*held, row.change_id, facts->base_epoch)) { // one kept for an entry is not counted
        ids.push_back(row.change_id);
      }
    }
  }
  state.changes_hash = group_change::ChangesHash(std::move(ids));
  return state;
}

bool NeedsCatchUp(const GroupCopyState& ours, const GroupCopyState& theirs) {
  if (theirs.statement_epoch != ours.statement_epoch) {
    return theirs.statement_epoch > ours.statement_epoch;
  }
  return !theirs.changes_hash.empty() && theirs.changes_hash != ours.changes_hash;
}

std::optional<GroupCopyState> HeldCopyState(IGroupRosterStore& roster, const std::string& group_id) {
  auto metadata = roster.LoadMetadata(group_id);
  if (!metadata || !*metadata) {
    return std::nullopt;
  }
  return CopyState(roster, group_id);
}

GroupCopyOrder CompareCopies(const GroupCopyState& ours, const GroupCopyState& theirs) {
  if (NeedsCatchUp(ours, theirs)) {
    return GroupCopyOrder::Behind;
  }
  return NeedsCatchUp(theirs, ours) ? GroupCopyOrder::Ahead : GroupCopyOrder::Same;
}

bool AskerHoldsWhatWeLack(const group_roster_sync_codec::RosterRequest& request, const GroupCopyState& ours) {
  return request.after.empty() && NeedsCatchUp(ours, GroupCopyState{.statement_epoch = request.statement_epoch,
                                                                    .changes_hash = request.changes_hash});
}

bool CatchUpLimiter::Allow(const std::string& group_id, const int64_t now_ms,
                           const std::optional<CatchUpReason>& reason) {
  std::lock_guard lock(mutex_);
  Group& group = groups_[group_id];
  if (group.last && now_ms - *group.last < kCatchUpGapMs) {
    return false;
  }
  if (reason) {
    const auto same = std::find_if(group.asked.begin(), group.asked.end(),
                                   [&reason](const Asked& asked) { return asked.reason == *reason; });
    if (same != group.asked.end()) {
      if (now_ms - same->at < kSameReasonGapsMs[std::min(same->times, kSameReasonGapsMs.size()) - 1]) {
        return false;
      }
      same->at = now_ms;
      ++same->times;
    } else {
      if (group.asked.size() >= kReasons) {
        group.asked.erase(std::min_element(group.asked.begin(), group.asked.end(),
                                           [](const Asked& a, const Asked& b) { return a.at < b.at; }));
      }
      group.asked.push_back({.reason = *reason, .at = now_ms, .times = 1});
    }
  }
  group.last = now_ms;
  return true;
}

void CatchUpLimiter::Forget(const std::string& group_id) {
  std::lock_guard lock(mutex_);
  if (const auto group = groups_.find(group_id); group != groups_.end()) {
    group->second.asked.clear();
  }
}

Roe<std::optional<group_roster_sync_codec::RosterRequest>> BeginCatchUp(IGroupRosterStore& roster,
                                                                        const std::string& group_id,
                                                                        const int64_t now_ms,
                                                                        const std::string& after) {
  auto lock = IGroupRosterStore::LockForUpdate();
  auto metadata = MetadataOf(roster, group_id);
  if (!metadata) {
    return metadata.error();
  }
  if (metadata->sync_state != GroupSyncState::Active) {
    return std::optional<group_roster_sync_codec::RosterRequest>{};
  }
  const GroupCopyState state = CopyState(roster, group_id);
  group_roster_sync_codec::RosterRequest request{.group_id = group_id,
                                                 .request_id = util::GenerateUuid(),
                                                 .roster_epoch = metadata->roster_epoch,
                                                 .statement_epoch = state.statement_epoch,
                                                 .changes_hash = state.changes_hash,
                                                 .after = after};
  metadata->sync_request_id = request.request_id;
  metadata->sync_requested_at = now_ms;
  if (auto saved = roster.UpsertMetadata(*metadata); !saved) {
    return saved.error();
  }
  return std::optional<group_roster_sync_codec::RosterRequest>(std::move(request));
}

namespace {

/**
 * The first of `rows` that fit in `room` bytes (and in the bounds on a reply), `more` when that is not all: each signer's
 * card once. The first change goes without its card when it does not fit with it, so that a full message still brings
 * one; whoever takes it asks the signer's device for the card. With `at_least_one` it goes even with no room at all.
 */
group_roster_sync_codec::CarriedChanges Carry(const std::vector<StoredGroupChange>& rows, const size_t room,
                                              const bool at_least_one = false) {
  constexpr size_t kAround = 32; // the list's own key and `more`
  const size_t most = std::min(group_roster_sync_codec::kReplyChangesBudgetBytes, room > kAround ? room - kAround : 0);
  group_roster_sync_codec::CarriedChanges carried;
  std::set<std::string> carded;
  size_t bytes = 0;
  for (const StoredGroupChange& row : rows) {
    auto change = ParseChange(row);
    if (!change) {
      continue;
    }
    if (change->signer_card && carded.contains(change->signer)) {
      change->signer_card.reset();
    }
    const auto size = [&change]() { return DumpJson(group_change::ToJson(*change)).size() + 1; };
    size_t takes = size();
    if (bytes + takes > most && carried.changes.empty() && change->signer_card) {
      change->signer_card.reset();
      takes = size();
    }
    const bool goes_anyway = at_least_one && carried.changes.empty();
    if (carried.changes.size() >= group_roster_sync_codec::kMaxReplyChanges || (bytes + takes > most && !goes_anyway)) {
      carried.more = true;
      break;
    }
    if (change->signer_card) {
      carded.insert(change->signer);
    }
    bytes += takes;
    carried.changes.push_back(std::move(*change));
  }
  return carried;
}

} // namespace

void AddChangesTo(IGroupRosterStore& roster, const group_roster_sync_codec::RosterRequest& request,
                  group_roster_sync_codec::RosterReply& reply, const size_t most) {
  if (CopyState(roster, request.group_id).changes_hash == request.changes_hash) {
    return; // the asker holds what we hold
  }
  auto stored = roster.ListGroupChanges(request.group_id);
  if (!stored) {
    return;
  }
  std::erase_if(*stored, [&request](const StoredGroupChange& row) {
    return !request.after.empty() && row.change_id <= request.after;
  });
  std::sort(stored->begin(), stored->end(),
            [](const StoredGroupChange& a, const StoredGroupChange& b) { return a.change_id < b.change_id; });
  // To one that has this statement the changes are what the reply is for. One goes whatever the statement leaves: a relay
  // may refuse it and a link takes it, where none at all would end the asking.
  const bool has_statement = reply.statement && reply.statement->roster_epoch == request.statement_epoch;
  group_roster_sync_codec::CarriedChanges carried =
      Carry(*stored, group_roster_sync_codec::RoomBeside(group_roster_sync_codec::EncodeReply(reply).size(), most),
            has_statement);
  reply.changes = std::move(carried.changes);
  reply.more = carried.more;
}

group_roster_sync_codec::CarriedChanges ChangesForNewcomer(IGroupRosterStore& roster, const std::string& group_id,
                                                           const std::string& first, const size_t room) {
  auto stored = roster.ListGroupChanges(group_id);
  if (!stored) {
    return {};
  }
  std::sort(stored->begin(), stored->end(), [&first](const StoredGroupChange& a, const StoredGroupChange& b) {
    if ((a.change_id == first) != (b.change_id == first)) {
      return a.change_id == first;
    }
    return a.change_id < b.change_id;
  });
  return Carry(*stored, room);
}

group_roster_sync_codec::CarriedChanges AddsOf(IGroupRosterStore& roster, const std::string& group_id,
                                               const std::string& member, const size_t room) {
  auto stored = roster.ListGroupChanges(group_id);
  if (!stored) {
    return {};
  }
  std::erase_if(*stored, [&member](const StoredGroupChange& row) {
    const auto change = ParseChange(row);
    return !change || change->kind != GroupChangeKind::Add || change->member != member;
  });
  return Carry(*stored, room);
}

Roe<void> VerifyFor(const GroupMetadata& metadata, const GroupRosterStatement& statement) {
  std::string owner = metadata.owner_identity;
  uint64_t since = 0;
  if (const std::optional<GroupRosterStatement> held = Held(metadata)) {
    if (held->owner_identity != owner && metadata.roster_epoch > held->roster_epoch) {
      since = held->roster_epoch;
    } else {
      owner = held->owner_identity;
      since = held->owner_chain.empty() ? 0 : held->owner_chain.back().roster_epoch;
    }
  }
  return group_roster_statement::Verify(statement, owner, since);
}

Roe<bool> KeepStatement(IGroupRosterStore& roster, const GroupRosterStatement& statement, SettledChanges* settled) {
  if (statement.dissolved) {
    return Error("roster statement: a dissolve is not a roster"); // never held as the group's roster
  }
  auto lock = IGroupRosterStore::LockForUpdate();
  auto metadata = MetadataOf(roster, statement.group_id);
  if (!metadata) {
    return metadata.error();
  }
  if (metadata->sync_state == GroupSyncState::Dissolved) {
    return false; // an ended group keeps no roster
  }
  if (auto valid = VerifyFor(*metadata, statement); !valid) {
    return valid.error();
  }
  const std::optional<GroupRosterStatement> before = Held(*metadata);
  if (!CandidateWins(before, statement)) {
    return false;
  }
  if (statement.owner_identity != metadata->owner_identity && statement.roster_epoch < metadata->roster_epoch) {
    // The group was no longer theirs when the owner before said that epoch: the roster and its title follow this statement.
    metadata->roster_epoch = statement.roster_epoch;
    metadata->title_version = std::min(metadata->title_version, statement.title_version);
  }
  metadata->owner_identity = statement.owner_identity; // in one write with it: VerifyFor reads the two together
  metadata->roster_statement_json = ToJsonText(statement);
  metadata->policy.preset = statement.preset; // the owner's latest word, also for a newcomer
  if (auto saved = roster.UpsertMetadata(*metadata); !saved) {
    return saved.error();
  }
  if (settled) {
    if (before) {
      settled->members_before = before->members;
    }
    for (GroupChange& change : HeldChanges(roster, statement.group_id)) {
      const std::string id = group_change::Id(change);
      if (Settles(statement, id, change.base_epoch) && !(before && Settles(*before, id, change.base_epoch))) {
        settled->changes.push_back(std::move(change));
      }
    }
  }
  return true;
}

void NoteLost(IGroupRosterStore& roster, const std::string& group_id, const SettledChanges& settled,
              const int64_t now_ms, GroupViewApplied& applied) {
  if (settled.changes.empty() || !applied.view) {
    return;
  }
  if (auto metadata = MetadataOf(roster, group_id)) {
    applied.lost = ChangesLost(
        settled, {.view = *applied.view, .title = metadata->title, .title_version = metadata->title_version}, now_ms);
  }
}

Roe<bool> KeepAndCatchUp(IGroupRosterStore& roster, const GroupRosterStatement& statement, const GroupCardLookup& cards,
                         const int64_t now_ms, GroupViewApplied* applied) {
  auto lock = IGroupRosterStore::LockForUpdate();
  SettledChanges settled;
  auto kept = KeepStatement(roster, statement, &settled);
  if (!kept || !*kept) {
    return kept;
  }
  auto view = ApplyView(roster, statement.group_id, cards, now_ms);
  if (!view) {
    return view.error();
  }
  if (applied) {
    NoteLost(roster, statement.group_id, settled, now_ms, *view);
    *applied = std::move(*view);
  }
  return true;
}

Roe<Check> BeginCheck(IGroupRosterStore& roster, const std::string& group_id, const std::string& local_identity,
                      const int64_t now_ms) {
  auto lock = IGroupRosterStore::LockForUpdate();
  auto metadata = MetadataOf(roster, group_id);
  if (!metadata) {
    return metadata.error();
  }
  auto members = roster.ListMembers(group_id);
  if (!members) {
    return members.error();
  }
  Check check;
  check.request.group_id = group_id;
  check.request.request_id = util::GenerateUuid();
  check.request.roster_epoch = metadata->roster_epoch;
  const GroupCopyState state = CopyState(roster, group_id);
  check.request.statement_epoch = state.statement_epoch;
  check.request.changes_hash = state.changes_hash;
  std::set<std::string> ask;
  if (!metadata->owner_identity.empty()) {
    ask.insert(metadata->owner_identity);
  }
  for (const GroupRosterMember& m : *members) {
    ask.insert(m.member_identity);
  }
  ask.erase(local_identity);
  check.ask.assign(ask.begin(), ask.end());

  if (metadata->sync_state == GroupSyncState::Dissolved) {
    check.ask.clear(); // an ended group checks nothing and asks no one
    return check;
  }
  if (metadata->sync_state != GroupSyncState::Removed) {
    metadata->sync_state = GroupSyncState::Checking;
  }
  metadata->sync_request_id = check.request.request_id;
  metadata->sync_requested_at = now_ms;
  if (auto saved = roster.UpsertMetadata(*metadata); !saved) {
    return saved.error();
  }
  return check;
}

Roe<std::optional<group_roster_sync_codec::RosterReply>> Answer(IGroupRosterStore& roster,
                                                                const group_roster_sync_codec::RosterRequest& request,
                                                                const std::string& asker, const size_t most) {
  auto metadata = roster.LoadMetadata(request.group_id);
  if (!metadata) {
    return metadata.error();
  }
  if (!metadata->has_value()) {
    return std::optional<group_roster_sync_codec::RosterReply>{};
  }
  group_roster_sync_codec::RosterReply reply;
  reply.group_id = request.group_id;
  reply.request_id = request.request_id;
  reply.statement = Held(**metadata); // for a dissolved group: the owner's dissolve, which ends the asker's check
  if ((*metadata)->sync_state == GroupSyncState::Active) {
    auto member = roster.IsMember(request.group_id, asker);
    if (!member) {
      return member.error();
    }
    reply.removed = !*member;
    AddChangesTo(roster, request, reply, most);
  }
  return std::optional<group_roster_sync_codec::RosterReply>(std::move(reply));
}

namespace {

/** The reply's statement kept (it verified), its changes held, the roster recomputed; whether it lists us. */
Roe<bool> TakeReply(IGroupRosterStore& roster, const group_roster_sync_codec::RosterReply& reply,
                    const std::string& local_identity, const GroupCardLookup& cards, const int64_t now_ms,
                    GroupViewApplied* applied) {
  SettledChanges settled;
  if (auto kept = KeepStatement(roster, *reply.statement, &settled); !kept) {
    return kept.error();
  }
  if (auto held = HoldCarried(roster, reply.changes, cards, now_ms); !held) {
    return held.error();
  }
  auto view = ApplyView(roster, reply.group_id, cards, now_ms);
  if (!view) {
    return view.error();
  }
  bool listed = true;
  if (view->view) {
    listed = view->view->Lists(local_identity);
  } else if (auto metadata = MetadataOf(roster, reply.group_id)) {
    const std::optional<GroupRosterStatement> held = Held(*metadata);
    listed = held ? held->Lists(local_identity) : true;
  }
  if (applied) {
    NoteLost(roster, reply.group_id, settled, now_ms, *view);
    *applied = std::move(*view);
  }
  return listed;
}

} // namespace

Roe<ReplyOutcome> ApplyReply(IGroupRosterStore& roster, const group_roster_sync_codec::RosterReply& reply,
                             const std::string& local_identity, const std::string& replier,
                             const GroupCardLookup& cards, const int64_t now_ms, GroupDissolvedApplied* dissolved,
                             GroupViewApplied* applied, const char** ignored_because) {
  const auto ignored = [ignored_because](const char* why) {
    if (ignored_because) {
      *ignored_because = why;
    }
    return ReplyOutcome::Ignored;
  };
  auto lock = IGroupRosterStore::LockForUpdate();
  auto metadata = MetadataOf(roster, reply.group_id);
  if (!metadata) {
    return metadata.error();
  }
  if (metadata->sync_state == GroupSyncState::Dissolved || metadata->sync_request_id.empty() ||
      reply.request_id != metadata->sync_request_id) {
    return ignored(metadata->sync_state == GroupSyncState::Dissolved ? "the group is over" : "not our latest request");
  }
  const auto settle = [&](GroupSyncState state) -> Roe<ReplyOutcome> {
    auto now = MetadataOf(roster, reply.group_id);
    if (!now) {
      return now.error();
    }
    now->sync_state = state;
    if (auto saved = roster.UpsertMetadata(*now); !saved) {
      return saved.error();
    }
    return state == GroupSyncState::Removed ? ReplyOutcome::Removed : ReplyOutcome::Active;
  };
  if (!reply.statement) {
    // Without a statement only the owner can tell us we are out.
    if (reply.removed && replier == metadata->owner_identity) {
      return settle(GroupSyncState::Removed);
    }
    return ignored("no statement, and no removal from the owner");
  }
  const GroupRosterStatement& statement = *reply.statement;
  if (statement.dissolved) {
    // The owner ended the group (a member relays its dissolve, or the owner answers with it). Authority as for any
    // dissolve; one that does not hold tells us nothing.
    auto ended = ApplyDissolvedStatement(roster, statement, local_identity);
    if (!ended || !ended->applied) {
      return ignored("a dissolve that does not hold");
    }
    if (dissolved) {
      *dissolved = std::move(*ended);
    }
    return ReplyOutcome::Dissolved;
  }
  if (auto valid = VerifyFor(*metadata, statement); !valid) {
    return ignored("its statement does not verify for the owner we know");
  }
  auto listed = TakeReply(roster, reply, local_identity, cards, now_ms, applied);
  if (!listed) {
    return listed.error();
  }
  return settle(*listed ? GroupSyncState::Active : GroupSyncState::Removed);
}

bool StillAwaiting(const GroupMetadata& metadata, const std::string& request_id) {
  return metadata.sync_state == GroupSyncState::Checking && !request_id.empty() &&
         metadata.sync_request_id == request_id;
}

bool MaySend(const GroupMetadata& metadata) {
  return metadata.sync_state == GroupSyncState::Active;
}

} // namespace group_roster_sync
} // namespace pp::conversation
