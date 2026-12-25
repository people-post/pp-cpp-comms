#pragma once

#include "conversation/GroupChange.h"
#include "conversation/GroupRosterRules.h"
#include "conversation/GroupRosterStatement.h"

#include <cstddef>
#include <map>
#include <set>
#include <string>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {

/**
 * At most this many unfolded changes per group, as many as a statement names (kMaxFolded), so that a fold is always of
 * all the owner holds. None held is ever pushed out: a new one there is no place for is refused.
 */
inline constexpr size_t kMaxHeldChanges = kMaxFolded;
/** Of those, how many may be anything (GroupChangePlaces). */
inline constexpr size_t kPlacesForAny = 224;
/** Of those for anything, how many a fold may leave held (FoldsIn), and how many accounts that are not in may sign. */
inline constexpr size_t kPlacesUnsettled = 64;
inline constexpr size_t kPlacesOfOutsiders = 64;
/** Of those for anything, how many may say a later statement than the one held (a change says the one it was made on). */
inline constexpr size_t kPlacesFromLater = 64;
static_assert(2 * kPlacesForAny + kMaxGroupMembers <= kMaxHeldChanges);

/**
 * Which changes of a group there is a place for: a count over the set held, whatever order it came in.
 *
 * An ending is a `leave` or a `remove` that counts. Each add held, and each member the statement lists, may be paired
 * with one ending that undoes that add (R1, R2: it names it, or it is a removal and a plain member signed the add), or
 * is about that member. What is held less its pairs is at most kPlacesForAny,
 * and a change that makes one more pair always fits below kMaxHeldChanges. So:
 * - whoever is in has an add or a place in the statement that no ending has taken: their leave, or a removal by someone
 *   who may, fits while kMaxHeldChanges is not reached;
 * - kMaxHeldChanges is not reached while endings go on counting: there are no more pairs than adds and members. An ending
 *   that no longer counts (its device off the card, its signer out) is in no pair and stays held until a fold;
 * - without any one of them the rest still fit, so what one device holds another can take in any order. One whose
 *   endings count by the `keeps` of a change that has not come yet may take less, and the rest once it has.
 *
 * What a fold does not settle (no card here, a revoke of a link nobody holds) keeps its place through every fold, so
 * kPlacesUnsettled bounds it; kPlacesOfOutsiders bounds what accounts that are not in sign. Only an ending passes these
 * two for the pair it makes.
 *
 * No statement's floor settles a change that says a later one: it takes a name. So kPlacesFromLater bounds them. Beside them
 * there is room for the leaves of whoever is in, one for each add or place in the statement: who left is gone and cannot be
 * asked again, and a leave makes no removed row, so its name costs a statement less than a removal does. And for one
 * removal of each member the statement lists. One that finds no place is refused, and so is one no fold settles; it comes
 * again by catch-up, and is as any other once the statement it was made on is held.
 */
class GroupChangePlaces {
public:
  /**
   * `view`: over the changes held and the ones to be asked about, so that it has a verdict on each. `bound_outsiders`: the
   * changes come one by one, and accounts that are neither the statement's members nor in the view share kPlacesOfOutsiders;
   * not for what a member hands on whole, who could sign as many. One the view has and that then gets no place may have
   * let an ending count that does not without it: it is in no pair the next time.
   */
  GroupChangePlaces(const GroupRosterStatement& statement, const GroupRosterView& view, bool bound_outsiders);

  /** One that is held already. */
  void Holds(const GroupChange& change, const std::string& id);
  /** Takes a place for `change`; false: there is none, and nothing changed. */
  bool Take(const GroupChange& change, const std::string& id);

private:
  /** What may be ended of one account: its adds held, and its place in the statement (an empty id: any ending ends it). */
  struct Account {
    struct Ending {
      std::set<std::string> names;
      bool removal = false;
      std::vector<size_t> ends;
      bool paired = false;
    };
    struct Begun {
      std::string id;
      /** An add signed by a plain member: a removal undoes it unnamed (R2). */
      bool any_removal = false;
    };
    static constexpr size_t kFree = static_cast<size_t>(-1);
    std::vector<Begun> begun;
    /** For each of `begun`, the ending it is paired with. */
    std::vector<size_t> ended_by;
    std::vector<Ending> endings;

    static bool Undoes(const Ending& ending, const Begun& one);
    /** Of its endings from a later statement, how many have room beside the places: a leave for each add and place, a removal for its place. */
    size_t RoomBeside(size_t later_leaves, size_t later_removals) const;
    void Begin(Begun one);
    void End(const GroupChange& change);
    /** Pairs `ending`, moving other pairs when that makes room (an augmenting path). */
    bool Pair(size_t ending, std::vector<bool>& tried);
    bool PairAny();
  };
  /** One held, and which bounds it is under, unless it is an ending in a pair. */
  struct One {
    bool unsettled = false;
    bool outsiders = false;
    bool later = false;
    Account* account = nullptr;
    size_t ending = 0;
  };

  Account& AccountOf(const std::string& account);
  const GroupChangeVerdict* VerdictOn(const std::string& id) const;
  /** It is an ending: a leave or a removal that counts. */
  bool Counts(const GroupChange& change, const std::string& id) const;
  One Of(const GroupChange& change, const std::string& id) const;
  /** Of those held, how many are `kind`, the endings in a pair apart. */
  size_t Count(bool One::* kind) const;
  /**
   * Of those held, how many say a later statement, less those with room beside the places (Account::RoomBeside); with one
   * more leave or removal of the account given.
   */
  size_t CountLater(const Account* leaves = nullptr, const Account* removed = nullptr) const;
  bool HasALaterPlace(const GroupChange& change, const std::string& id);
  /** Holds it, whatever the places; true when that made one more pair. */
  bool Put(const GroupChange& change, const std::string& id);

  const GroupRosterStatement& statement_;
  const GroupRosterView& view_;
  const bool bound_outsiders_;
  std::map<std::string, const GroupChangeVerdict*> verdicts_;
  std::map<std::string, Account> accounts_;
  std::vector<One> held_;
  size_t pairs_ = 0;
};

} // namespace pp::conversation
