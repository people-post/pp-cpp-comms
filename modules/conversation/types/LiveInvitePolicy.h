#pragma once

#include <cstdint>
#include <string_view>
#include "conversation/types/Names.h"

namespace pp::conversation {

/**
 * Who may invite this person into a live session: a call today (the stored preference "who can call me";
 * calls-through-live CT006). A rule about people, beside `GroupInvitePolicy`: the network has no part in it. Messaging
 * reads the preference and calls apply it to an invite.
 */
enum class LiveInvitePolicy : uint8_t { Everyone = 0, Contacts = 1, Nobody = 2 };

/** The stored name: `everyone`, `contacts_only`, `nobody` (the names the preference has always been stored under). */
const char* LiveInvitePolicyName(LiveInvitePolicy policy);
/** The policy a stored name names; an unknown name reads as `fallback`. */
LiveInvitePolicy LiveInvitePolicyFromName(std::string_view name, LiveInvitePolicy fallback);

} // namespace pp::conversation
