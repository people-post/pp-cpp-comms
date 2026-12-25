#include "conversation/GroupChangePlaces.h"

#include <algorithm>
#include "conversation/types/Names.h"

namespace pp::conversation {
namespace {

bool Ends(const GroupChange& change) {
  return change.kind == GroupChangeKind::Leave || change.kind == GroupChangeKind::Remove;
}

/** The statement has `account` as the owner or an admin. */
bool RunsTheGroup(const GroupRosterStatement& statement, const std::string& account) {
  return std::any_of(statement.members.begin(), statement.members.end(),
                     [&account](const auto& m) { return m.identity == account && m.role != MemberRole::Member; });
}

} // namespace

bool GroupChangePlaces::Account::Undoes(const Ending& ending, const Begun& one) {
  return one.id.empty() || ending.names.contains(one.id) || (ending.removal && one.any_removal);
}

void GroupChangePlaces::Account::Begin(Begun one) {
  for (Ending& ending : endings) {
    if (Undoes(ending, one)) {
      ending.ends.push_back(begun.size());
    }
  }
  begun.push_back(std::move(one));
  ended_by.push_back(kFree);
}

void GroupChangePlaces::Account::End(const GroupChange& change) {
  Ending ending{.names = {change.adds.begin(), change.adds.end()}, .removal = change.kind == GroupChangeKind::Remove};
  for (size_t n = 0; n < begun.size(); ++n) {
    if (Undoes(ending, begun[n])) {
      ending.ends.push_back(n);
    }
  }
  endings.push_back(std::move(ending));
}

bool GroupChangePlaces::Account::Pair(const size_t ending, std::vector<bool>& tried) {
  for (const size_t n : endings[ending].ends) {
    if (tried[n]) {
      continue;
    }
    tried[n] = true;
    if (ended_by[n] == kFree || Pair(ended_by[n], tried)) {
      ended_by[n] = ending;
      endings[ending].paired = true;
      return true;
    }
  }
  return false;
}

bool GroupChangePlaces::Account::PairAny() {
  std::vector<bool> tried(begun.size()); // what one ending could not reach, no other reaches through it
  for (size_t n = 0; n < endings.size(); ++n) {
    if (!endings[n].paired && Pair(n, tried)) {
      return true;
    }
  }
  return false;
}

GroupChangePlaces::GroupChangePlaces(const GroupRosterStatement& statement, const GroupRosterView& view,
                                     const bool bound_outsiders)
    : statement_(statement), view_(view), bound_outsiders_(bound_outsiders) {
  for (const GroupChangeVerdict& verdict : view.verdicts) {
    verdicts_[verdict.id] = &verdict;
  }
}

GroupChangePlaces::Account& GroupChangePlaces::AccountOf(const std::string& account) {
  const auto [slot, fresh] = accounts_.try_emplace(account);
  if (fresh && statement_.Lists(account)) {
    slot->second.Begin({});
  }
  return slot->second;
}

size_t GroupChangePlaces::Count(bool One::* const kind) const {
  return static_cast<size_t>(std::count_if(held_.begin(), held_.end(), [kind](const One& one) {
    return one.*kind && !(one.account && one.account->endings[one.ending].paired);
  }));
}

size_t GroupChangePlaces::Account::RoomBeside(const size_t later_leaves, const size_t later_removals) const {
  const bool listed = !begun.empty() && begun.front().id.empty();
  return std::min(later_leaves, begun.size()) + (listed ? std::min<size_t>(later_removals, 1) : 0);
}

size_t GroupChangePlaces::CountLater(const Account* const leaves, const Account* const removed) const {
  size_t later = leaves || removed ? 1 : 0;
  std::map<const Account*, std::pair<size_t, size_t>> endings;
  if (later > 0) {
    endings[leaves ? leaves : removed] = {leaves ? 1 : 0, removed ? 1 : 0};
  }
  for (const One& one : held_) {
    later += one.later ? 1 : 0;
    if (one.later && one.account) {
      auto& [left, out] = endings[one.account];
      (one.account->endings[one.ending].removal ? out : left) += 1;
    }
  }
  for (const auto& [account, of] : endings) {
    later -= account->RoomBeside(of.first, of.second);
  }
  return later;
}

bool GroupChangePlaces::HasALaterPlace(const GroupChange& change, const std::string& id) {
  if (!Counts(change, id)) {
    return CountLater() < kPlacesFromLater;
  }
  const bool leave = change.kind == GroupChangeKind::Leave;
  const Account& account = AccountOf(leave ? change.signer : change.member);
  return CountLater(leave ? &account : nullptr, leave ? nullptr : &account) <= std::max(CountLater(), kPlacesFromLater);
}

const GroupChangeVerdict* GroupChangePlaces::VerdictOn(const std::string& id) const {
  const auto found = verdicts_.find(id);
  return found == verdicts_.end() ? nullptr : found->second;
}

bool GroupChangePlaces::Counts(const GroupChange& change, const std::string& id) const {
  const GroupChangeVerdict* verdict = VerdictOn(id);
  return Ends(change) && verdict && verdict->status == GroupChangeStatus::Applied;
}

GroupChangePlaces::One GroupChangePlaces::Of(const GroupChange& change, const std::string& id) const {
  const GroupChangeVerdict* verdict = VerdictOn(id);
  return {.unsettled = !verdict || !FoldsIn(*verdict),
          .outsiders = bound_outsiders_ && !statement_.Lists(change.signer) && !view_.Lists(change.signer),
          .later = change.base_epoch > statement_.roster_epoch};
}

bool GroupChangePlaces::Put(const GroupChange& change, const std::string& id) {
  One one = Of(change, id);
  bool paired = false;
  if (change.kind == GroupChangeKind::Add) {
    Account& account = AccountOf(change.member);
    account.Begin({.id = id, .any_removal = !RunsTheGroup(statement_, change.signer)});
    paired = account.PairAny();
  } else if (Counts(change, id)) {
    Account& account = AccountOf(change.kind == GroupChangeKind::Leave ? change.signer : change.member);
    account.End(change);
    one.account = &account; // a map's nodes stay where they are
    one.ending = account.endings.size() - 1;
    paired = account.PairAny();
  }
  held_.push_back(one);
  pairs_ += paired ? 1 : 0;
  return paired;
}

void GroupChangePlaces::Holds(const GroupChange& change, const std::string& id) {
  (void)Put(change, id);
}

bool GroupChangePlaces::Take(const GroupChange& change, const std::string& id) {
  if (held_.size() >= kMaxHeldChanges) {
    return false;
  }
  // An ending that counts is bound by neither when it makes a pair; an add is by both, whatever pair it makes.
  const One one = Of(change, id);
  const bool unbound = (!one.unsettled || Count(&One::unsettled) < kPlacesUnsettled) &&
                       (!one.outsiders || Count(&One::outsiders) < kPlacesOfOutsiders);
  if (!unbound && !Counts(change, id)) {
    return false;
  }
  // Only what no fold settles is refused whatever the count: it would keep its place for good. One that changes nothing
  // here takes a place, and the next fold names it.
  if (one.later && (one.unsettled || !HasALaterPlace(change, id))) {
    return false;
  }
  if (Put(change, id) || (unbound && held_.size() - pairs_ <= kPlacesForAny)) {
    return true;
  }
  // It made no pair, so taking it back leaves those there are.
  if (change.kind == GroupChangeKind::Add) {
    Account& account = AccountOf(change.member);
    account.begun.pop_back();
    account.ended_by.pop_back();
    for (Account::Ending& ending : account.endings) {
      std::erase(ending.ends, account.begun.size());
    }
  } else if (held_.back().account) {
    held_.back().account->endings.pop_back();
  }
  held_.pop_back();
  return false;
}

} // namespace pp::conversation
