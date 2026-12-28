// With the key's header the owner calls what a page cannot (app_headers_test.cpp has the other half): the same functions,
// so neither half passes because a name changed. A key is made on purpose: `{}` is none.
#include "delivery/hub/OwnerKey.h"

#include "account/hub/KnownPeople.h"
#include "account/hub/OwnAccount.h"
#include "account/hub/ProviderRegistrations.h"
#include "delivery/hub/RelayAccess.h"
#include "messaging/hub/ChatFiles.h"

#include <gtest/gtest.h>

#include <type_traits>
#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

template <typename T>
concept ClosedByTheOwner = requires(T& part) { part.Close(kOwner); } && !requires(T& part) { part.Close({}); };
template <typename T>
concept WiredByTheOwner =
    requires(T& part) { part.SetPorts(kOwner, {}); } && !requires(T& part) { part.SetPorts({}, {}); };

static_assert(ClosedByTheOwner<OwnAccount> && WiredByTheOwner<OwnAccount>);
static_assert(ClosedByTheOwner<KnownPeople> && WiredByTheOwner<KnownPeople>);
static_assert(ClosedByTheOwner<ProviderRegistrations> && WiredByTheOwner<ProviderRegistrations>);
static_assert(WiredByTheOwner<RelayAccess> && requires(RelayAccess& relays) {
  relays.CloseClients(kOwner);
  relays.Clients(kOwner);
  relays.Registration(kOwner);
  relays.LlmKeyRegistration(kOwner);
});
static_assert(WiredByTheOwner<ChatFiles> && requires(ChatFiles& files) { files.Stop(kOwner); });
static_assert(ClosedByTheOwner<NodeRelayAccess> && requires(NodeRelayAccess& relays) { relays.Payments(kOwner); });

TEST(OwnerKeyTest, TheOwnerHoldsIt) {
  static_assert(std::is_empty_v<OwnerKey>);
  SUCCEED() << "held by the compiler, above";
}

} // namespace
} // namespace pp::messaging
