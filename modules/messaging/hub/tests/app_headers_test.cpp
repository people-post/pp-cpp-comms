// What a page can reach: every header the app's screens may include (`[app]` in delivery's, account's and messaging's
// interface.txt; AppHeaders.h is made from them when this configures), and nothing of the owner's. The key to the parts'
// lifecycle (delivery/hub/OwnerKey.h) is only declared here, so no page can make one and none of those functions can be
// called; owner_key_test.cpp, with the key's header, calls them.
#include "AppHeaders.h"

#include <gtest/gtest.h>

#include <string>
#include <type_traits>
#include <utility>
#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

template <typename T>
concept Complete = requires { sizeof(T); };
/** `T` can be closed by who holds no key, however they try. */
template <typename T>
concept ClosedByAnyone = requires(T& part) { part.Close(); } || requires(T& part) { part.Close({}); };
template <typename T>
concept WiredByAnyone = requires(T& part) { part.SetPorts({}); } || requires(T& part) { part.SetPorts({}, {}); };
template <typename T>
concept ClosesClientsForAnyone =
    requires(T& part) { part.CloseClients(); } || requires(T& part) { part.CloseClients({}); };
template <typename T>
concept QuotesForAnyone = requires(T& part) { part.Payments(); } || requires(T& part) { part.Payments({}); };

/** The relays' own clients (they sign for our account) or the preferred relay's registration, without the key. */
template <typename T>
concept HandsOutClientsForAnyone =
    requires(T& part) { part.Clients(); } || requires(T& part) { part.Clients({}); } ||
    requires(T& part) { part.Registration(); } || requires(T& part) { part.Registration({}); } ||
    requires(T& part) { part.LlmKeyRegistration(); } || requires(T& part) { part.LlmKeyRegistration({}); };
/** What a registration under way asks the relay with, read off what a page holds between the steps. */
template <typename T>
concept ShowsItsClient = requires(T& pending) { pending.registration; } || requires(T& pending) { pending.job_; };

template <typename T>
concept StoppedByAnyone = requires(T& part) { part.Stop(); } || requires(T& part) { part.Stop({}); };

static_assert(!Complete<OwnerKey>, "an app header includes delivery/hub/OwnerKey.h: every page now holds the key");
static_assert(!ClosedByAnyone<OwnAccount> && !WiredByAnyone<OwnAccount>);
static_assert(!ClosedByAnyone<KnownPeople> && !WiredByAnyone<KnownPeople>);
static_assert(!ClosedByAnyone<ProviderRegistrations> && !WiredByAnyone<ProviderRegistrations>);
static_assert(!ClosesClientsForAnyone<RelayAccess> && !WiredByAnyone<RelayAccess>);
static_assert(!HandsOutClientsForAnyone<RelayAccess>);
static_assert(!ShowsItsClient<ProviderRegistrations::PendingRegistration>);
static_assert(std::is_same_v<decltype(std::declval<RelayAccess&>().Directory()), core::IDirectoryBackend&>,
              "a page looks people up; what the lookups are answered from is the owner's");
static_assert(!ClosedByAnyone<NodeRelayAccess> && !QuotesForAnyone<NodeRelayAccess>);
static_assert(!StoppedByAnyone<ChatFiles> && !WiredByAnyone<ChatFiles>);

// What a page does call needs nothing.
static_assert(requires(OwnAccount& account, KnownPeople& people, ProviderRegistrations& registrations,
                       RelayAccess& relays, RelayOwnerPay& pay, ChatFiles& files, const std::string& id) {
  account.OwnDevices();
  people.SetContactTrust(id, TrustLevel::Blocked);
  registrations.BeginRegistration(id);
  registrations.RenewLlmKey();
  relays.Status();
  relays.NodeRelays().Add(id, OwnerWord::NotGiven);
  pay.Status(RelayId{});
  files.CancelAttachmentDownload(id, id);
});

TEST(AppHeadersTest, NoPageHoldsTheOwnersKey) {
  SUCCEED() << "held by the compiler, above";
}

} // namespace
} // namespace pp::messaging
