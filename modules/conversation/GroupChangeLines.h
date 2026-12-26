#pragma once

#include "conversation/GroupChange.h"
#include "conversation/types/IThreadStore.h"
#include "conversation/types/ThreadTypes.h"

#include "common/Error.h"

#include <optional>
#include <string>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {

/**
 * The group chat's line for a roster change that now counts: stored as the membership line it reads as — a leave as
 * `member_left` ("Bob left the group"), a removal as `member_removed` with who removed them ("Bob removed Carol"), an
 * add as `member_joined` naming who added them ("Alice added Carol"), a rename as `group_renamed` from its signer — so
 * the transcript words it as it words the owner's events. Links have no line yet.
 */
namespace group_change_lines {

/** The line for `change` in the thread `thread_id`, at the roster epoch `epoch`; none for a kind with no line. */
std::optional<ThreadMessage> LineFor(const std::string& thread_id, const GroupChange& change, uint64_t epoch);

/**
 * Append each change's line to its group's chat (when the chat is there). Returns the thread when a line was added
 * about `local_identity` being removed (the caller notices it: the group goes read-only), else none.
 */
Roe<std::optional<std::string>> Append(IThreadStore& store, const std::string& group_id,
                                       const std::vector<GroupChange>& changes, uint64_t epoch,
                                       const std::string& local_identity);

/**
 * The line of a change that sets the group's picture or takes it away (G024), from its signer; nothing for a change that
 * says no picture.
 */
Roe<void> AppendPicture(IThreadStore& store, const std::string& group_id, const GroupChange& change);

/**
 * Our removal's line when the roster we hold no longer lists us and no change about us said so (a newer owner statement
 * leaves us out: our removal lost or not here yet): `member_removed` about `local_identity` naming no remover ("You
 * were removed from the group"), from `told_by` (who signed that roster). Returns the thread when the line was added,
 * none when the group's chat is gone.
 */
Roe<std::optional<std::string>> AppendRemovedUs(IThreadStore& store, const std::string& group_id, uint64_t epoch,
                                                const std::string& local_identity, const std::string& told_by);

/**
 * Of `lost`, the changes this device made (`account`, `device`), as one line of its own in the group's chat
 * (`group_changes_lost`); nothing when there is none, or the chat is gone.
 */
Roe<void> AppendLost(IThreadStore& store, const std::string& group_id, const std::vector<GroupChange>& lost,
                     const std::string& account, const std::string& device);

/** The group's chat takes the group's shared title (a rename that counts now); its local name stays. */
Roe<void> FollowTitle(IThreadStore& store, const std::string& group_id, const std::string& title);

} // namespace group_change_lines

} // namespace pp::conversation
