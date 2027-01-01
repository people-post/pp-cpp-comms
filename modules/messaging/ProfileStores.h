#pragma once

#include "conversation/types/IThreadStore.h"
#include "core/crypto/IDekConsumer.h"
#include "delivery/types/IControlLaneSeenStore.h"
#include "delivery/types/IPeerSessionStore.h"
#include "delivery/types/IRelayGrantStore.h"
#include "conversation/types/IGroupAssetStore.h"
#include "conversation/types/IGroupInviteLinkStore.h"
#include "conversation/types/IGroupMissedStore.h"
#include "conversation/types/IGroupRosterStore.h"
#include "conversation/types/IOwedCopyStore.h"
#include "messaging/types/IThreadLocalPrefsStore.h"
#include "messaging/types/IThreadMentionsStore.h"
#include "core/people/PeerCards.h"

#include "common/Error.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include "messaging/types/Names.h"

namespace pp::messaging {

/**
 * A profile's stores, as messaging uses them: ports only. The app's storage opens them on its database; tests hand in
 * in-memory ones.
 */
struct ProfileStores {
  std::unique_ptr<IThreadStore> threads;
  std::unique_ptr<IPeerSessionStore> peer_sessions;
  std::unique_ptr<IControlLaneSeenStore> control_lane_seen;
  /** The relay grants we hold and gave; none: sends go as a stranger's, none are issued. */
  std::unique_ptr<IRelayGrantStore> relay_grants;
  std::unique_ptr<IGroupRosterStore> rosters;
  /** The invite links this device made, their secrets encrypted; none: links are made but not shown again. */
  std::unique_ptr<IGroupInviteLinkStore> invite_links;
  /** The groups' pictures and what our account holds for them; none: groups show initials, and none can be set. */
  std::unique_ptr<IGroupAssetStore> group_assets;
  /** Our group messages a member did not get; none: known until the app stops. */
  std::unique_ptr<IGroupMissedStore> group_missed;
  /** Our messages a recipient's device is still owed; none: known until the app stops. */
  std::unique_ptr<IOwedCopyStore> owed_copies;
  std::unique_ptr<IThreadLocalPrefsStore> thread_prefs;
  std::unique_ptr<IThreadMentionsStore> thread_mentions;
  /** Peers' cards (people's rows; PeerCards is the logic over them). */
  std::unique_ptr<IPeerCardStore> peer_cards;
  /** The stores above that are encrypted at rest: the hub hands them the profile's data key. */
  std::vector<IDekConsumer*> at_rest;
  /** Bytes the message databases take on disk now (Me → Storage's "chats" share); none: not known. Blocking. */
  std::function<uint64_t()> message_store_bytes;
};

/** Opens a profile's stores (`profile_data_dir`, `profile_id`): the app's storage, or a test's in-memory ones. */
using OpenProfileStores =
    std::function<Roe<ProfileStores>(const std::string& profile_data_dir, const std::string& profile_id)>;

} // namespace pp::messaging
