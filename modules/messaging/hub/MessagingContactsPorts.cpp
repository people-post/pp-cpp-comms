#include "messaging/hub/MessagingContactsPorts.h"

#include "messaging/hub/ConversationsHub.h"
#include "messaging/hub/SessionRuntimes.h"
#include "delivery/hub/OwnerKey.h"
#include "account/hub/ContactCardExchange.h"
#include "account/ContactLocator.h"
#include "conversation/LiveGroups.h"
#include "account/hub/PeopleSearch.h"
#include "messaging/types/Names.h"
#include "common/Utilities.h"
#include "core/directory/DirectoryWords.h"

#include <algorithm>
#include <memory>

namespace pp::messaging {

MessagingContactsPorts MakeMessagingContactsPorts(ConversationsHub& hub) {
  KnownPeople& people = hub.Runtimes(kOwner).known_people; // the session's: it outlives the hub and these ports
  MessagingContactsPorts ports;
  ports.snapshot = [&hub]() { return ProjectMessagingView(hub); };
  ports.list_contacts = [&hub]() { return hub.Contacts().List(); };
  ports.search_contacts = [&hub](const std::string& query) { return hub.Contacts().SearchLocal(query); };
  ports.get_contact = [&hub](const std::string& contact_id) { return hub.Contacts().Get(contact_id); };
  ports.upsert_contact = [&hub](const Contact& contact) { return hub.Contacts().Upsert(contact); };
  ports.search_people = [&people](const std::string& query) {
    return SearchDirectoryPeople(people.PeopleSearch(), query);
  };
  ports.add_contact_from_directory_hit = [&hub](const core::DirectoryHit& hit) {
    return hub.Contacts().AddFromDirectoryHit(hit);
  };
  ports.remove_contact = [&hub](const std::string& contact_id) { return hub.Contacts().Remove(contact_id); };
  ports.list_threads = [&hub]() { return hub.Inbox().ListThreads(); };
  ports.list_groups = [&hub]() -> Roe<std::vector<GroupListEntry>> {
    std::vector<GroupListEntry> rows;
    IGroupRosterStore* roster = hub.GroupRosterOrNull();
    if (!hub.IsMessagingReady() || roster == nullptr) {
      return rows;
    }
    auto identity = hub.Identity().Get();
    if (!identity) {
      return identity.error();
    }
    auto live = ListLiveGroups(*roster, identity->account_id);
    if (!live) {
      return live.error();
    }
    auto threads = hub.Inbox().ListThreads();
    if (!threads) {
      return threads.error();
    }
    for (const LiveGroup& group : *live) {
      const auto thread =
          std::find_if(threads->begin(), threads->end(), [&group](const Thread& t) { return t.id == group.thread_id; });
      if (thread == threads->end() || thread->kind != ThreadKind::Group) {
        continue; // its chat is gone from this device
      }
      const PeerDisplayLabel label = hub.Inbox().ResolveThreadLabel(*thread);
      rows.push_back({thread->id, label.title, label.stable_id, group.member_count});
    }
    return rows;
  };
  ports.sum_unread_for_contact = [&hub](const std::string& contact_id) {
    return hub.Inbox().SumUnreadForContact(contact_id);
  };
  ports.find_or_create_direct_thread = [&hub](const std::string& contact_id, const ThreadChannel channel) {
    return hub.Inbox().FindOrCreateDirectThread(contact_id, channel);
  };
  ports.find_direct_thread_quietly = [&hub](const std::string& contact_id, const ThreadChannel channel) {
    return hub.Inbox().FindOrCreateDirectThreadQuietly(contact_id, channel);
  };
  ports.notify_thread_changed = [&hub]() { hub.Inbox().NotifyThreadChanged(); };
  ports.get_signing_key = [&hub](const std::string& peer_identity_kind, const std::string& peer_identity_value) {
    return hub.SigningKeys().Get(peer_identity_kind, peer_identity_value);
  };
  ports.contact_icon_local_path = [&people](const Contact& contact) { return people.ContactIconLocalPath(contact); };
  ports.ensure_contact_icon_cached = [&people](const Contact& contact) { people.EnsureContactIconCached(contact); };
  ports.ensure_directory_hit_icon_cached = [&people](const core::DirectoryHit& hit) {
    people.EnsureDirectoryHitIconCached(hit);
  };
  ports.register_contact_direct_endpoints = [&hub](const Contact& contact) {
    hub.MeshMessaging().RegisterContactDirectEndpoints(contact);
  };
  ports.warm_peer_for_thread = [&hub](const std::string& thread_id) { hub.MeshMessaging().NoteChatOpened(thread_id); };
  ports.ensure_psk_generated = [&hub](const std::string& thread_id) {
    auto result = hub.MeshMessaging().EnsurePskGenerated(thread_id);
    if (!result) {
      return Roe<void>(result.error());
    }
    return Roe<void>();
  };
  ports.add_from_locator = [&people](const std::string& text, std::function<void(Roe<std::string>)> added,
                                     std::function<void(bool)> card) {
    auto locator = FindContactLocator(text);
    if (!locator) {
      added(locator.error());
      return;
    }
    auto stored = std::make_shared<bool>(false);
    people.Cards(kOwner)->AddFromLocator(
        *locator,
        [&people, added, card, stored](Roe<ContactCardExchange::LocatorAdded> result) {
          if (!*stored) {
            // Only a failure comes before the contact is stored.
            added(result ? Roe<std::string>(result.value().contact.id) : Roe<std::string>(result.error()));
            return;
          }
          if (result) {
            // The invite carries no relay id: ask the directory for it now (on a worker, never on this thread).
            people.RefreshContactProfileIfStale(result.value().contact.id, /*force=*/true);
          }
          card(result && result.value().keys_known);
        },
        [added, stored](const Contact& contact) {
          *stored = true;
          added(contact.id); // the page shows the person now; the card may take seconds
        });
  };
  ports.add_contact_from_card = [&hub, &people](const ChatContactCardFields& card) -> Roe<Contact> {
    if (!hub.IsInitialized()) {
      return Error("Messaging not ready"); // after a lock or shutdown nothing is there to add to
    }
    return people.Cards(kOwner)->Add(card, util::NowUnixMs());
  };
  ports.check_contact_card = [](const ChatContactCardFields& card) {
    return ContactCardExchange::Check(card, util::NowUnixMs());
  };
  ports.share_contact = [&hub](const std::string& thread_id, const std::string& contact_id) {
    return hub.ShareContactStaged(thread_id, contact_id);
  };
  ports.send_held = [&hub](const std::string& thread_id) {
    return hub.IsMessagingReady() && hub.MeshMessaging().ChatSendHeld(thread_id);
  };
  ports.register_peer_keys_from_directory = [&hub](const core::DirectoryHit& hit) {
    hub.MeshMessaging().RegisterPeerKeysFromDirectory(hit);
  };
  ports.is_contact_reachable = [&hub](const Contact& contact) { return hub.IsContactReachable(contact); };
  ports.refresh_contact_card = [&people](const Contact& contact, std::function<void(bool)> done) {
    people.Cards(kOwner)->RefreshIfMissing(contact, std::move(done));
  };
  ports.refresh_contact_profile = [&people](const std::string& contact_id) {
    people.RefreshContactProfileIfStale(contact_id);
  };
  ports.refresh_contact = [&people](const std::string& contact_id,
                                    std::function<void(const ContactRefreshResult&)> done) {
    return people.RefreshContact(contact_id, std::move(done));
  };
  ports.contact_relay = [&people](const Contact& contact) { return people.ContactRelay(contact); };
  return ports;
}

} // namespace pp::messaging
