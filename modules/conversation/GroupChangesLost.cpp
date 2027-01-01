#include "conversation/GroupChangesLost.h"

#include "conversation/GroupEntries.h"

#include <algorithm>
#include <tuple>
#include <utility>
#include "conversation/types/Names.h"

namespace pp::conversation {

namespace {

bool Among(const std::vector<GroupChange>& settled, const GroupChangeKind kind, const auto& matches) {
  return std::any_of(settled.begin(), settled.end(),
                     [&](const GroupChange& other) { return other.kind == kind && matches(other); });
}

bool AddLost(const GroupChange& add, const std::vector<GroupChange>& settled, const GroupRosterView& view) {
  if (view.Lists(add.member) ||
      Among(settled, GroupChangeKind::Leave, [&add](const GroupChange& leave) { return leave.signer == add.member; })) {
    return false;
  }
  const auto removed = std::find_if(view.removed.begin(), view.removed.end(),
                                    [&add](const GroupRemovedMember& r) { return r.identity == add.member; });
  // On the removed list by the very removal it was to lift: it did not. By another one: they were removed since.
  return removed == view.removed.end() || (!add.readmits.empty() && removed->removal == add.readmits);
}

bool Lost(const GroupChange& change, const std::vector<GroupChange>& settled, const GroupAsItStands& now,
          const int64_t now_ms) {
  const GroupRosterView& view = now.view;
  switch (change.kind) {
    case GroupChangeKind::Add:
      return AddLost(change, settled, view);
    case GroupChangeKind::Remove: {
      const GroupRosterViewMember* in = view.Find(change.member);
      return in && in->joined_at <= change.at;
    }
    case GroupChangeKind::Rename:
      return group_entries::Of(change).empty() && now.title != change.title && now.title_version < change.title_version;
    case GroupChangeKind::LinkAdd:
      return !view.LiveLink(change.link_id) && group_change::LinkEnd(change, now_ms) > now_ms &&
             !Among(settled, GroupChangeKind::LinkRevoke,
                    [&change](const GroupChange& revoke) { return revoke.link_id == change.link_id; });
    case GroupChangeKind::LinkRevoke:
      return view.LiveLink(change.link_id) != nullptr;
    case GroupChangeKind::Leave:
      break;
  }
  return false;
}

} // namespace

std::vector<GroupChange> ChangesLost(const std::vector<GroupChange>& settled, const GroupAsItStands& now,
                                     const int64_t now_ms) {
  std::vector<GroupChange> lost;
  for (const GroupChange& change : settled) {
    if (now.view.Lists(change.signer) && Lost(change, settled, now, now_ms)) {
      lost.push_back(change);
    }
  }
  std::stable_sort(lost.begin(), lost.end(), [](const GroupChange& a, const GroupChange& b) { return a.at < b.at; });
  return lost;
}

} // namespace pp::conversation
