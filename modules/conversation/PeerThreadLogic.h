#pragma once

#include "conversation/types/IThreadCatalog.h"
#include "common/Error.h"
#include "conversation/types/Names.h"

#include <string>

namespace pp::conversation {

/**
 * This device's DM with a peer, for what belongs to the pair (a live session's lines): the private E2E DM
 * when there is one — the one the user chats in — else the public one, made when missing.
 */
Roe<std::string> ResolveDirectThreadForPeer(IThreadCatalog& store, const std::string& peer_identity,
                                            const std::string& contact_id, const std::string& title);

} // namespace pp::conversation
