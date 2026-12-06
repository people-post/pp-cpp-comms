#pragma once

#include "conversation/types/Names.h"

namespace pp::conversation::group_roster_sync {

/** Why a group send was refused (i18n keys the GUI words; capability-repos CR030: codes the app words are public). */
inline constexpr const char kGroupCheckingError[] = "chat.group.checking_members";
inline constexpr const char kGroupRemovedError[] = "chat.group.removed";
/** A group the owner ended (G016) refuses sends. */
inline constexpr const char kGroupDissolvedError[] = "chat.group.dissolved";

} // namespace pp::conversation::group_roster_sync
