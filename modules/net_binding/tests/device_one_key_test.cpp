// A device has one key: the PeerId its messages name as the sending device (core's OwnCards, from the identity) is the
// one its mesh runs under, when the host is given the identity's device keys.
#include "common/Utilities.h"
#include "common/metrics/MetricsRegistry.h"
#include "core/crypto/CryptoConstants.h"
#include "core/people/IAccountCardKeeper.h"
#include "core/people/IdentityStore.h"
#include "core/people/OwnCards.h"
#include "core/runtime/AppRuntimeMeshExecutors.h"
#include "mesh/host/MeshHost.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <optional>
#include <string>
#include <utility>

namespace {

/** Keeps no card: the device's PeerId comes from the identity alone. */
class NoCards : public pp::core::IAccountCardKeeper {
public:
  pp::Roe<std::optional<pp::core::PeerCardRecord>> Kept(const std::string& /*account_id*/) override {
    return std::optional<pp::core::PeerCardRecord>{};
  }
  int64_t CardFloor(const std::string& /*account_id*/) override { return 0; }
  pp::Roe<pp::core::PeerCardRecord> AddAccountCard(const pp::core::AccountCard& /*card*/, int64_t /*now_ms*/,
                                                   const std::string& /*source*/) override {
    return pp::Error("keeps none");
  }
};

/** The device's PeerId as its messages name it, and as its mesh runs, from one profile's identity. */
void ExpectOneKey(const std::filesystem::path& profile, std::string& named) {
  pp::core::IdentityStore identity(profile.string(), "one-key");
  ASSERT_TRUE(identity.SetDek(pp::core::ByteVector(pp::core::kDataEncryptionKeySize, 0x5a)));
  ASSERT_TRUE(identity.LoadOrCreate());
  NoCards cards;
  auto device = pp::core::OwnCards(identity, cards).DevicePeerId();
  ASSERT_TRUE(device) << device.error().message;
  ASSERT_FALSE(device->empty());

  auto secret = identity.GetDeviceMlDsaPrivateKey();
  auto key = identity.GetDeviceMlDsaPublicKey();
  ASSERT_TRUE(secret);
  ASSERT_TRUE(key);
  pp::mesh::MeshHostConfig config;
  config.mesh_enabled = true;
  config.host.device_ml_dsa_private_key = std::move(*secret);
  config.host.device_ml_dsa_public_key = std::move(*key);
  pp::mesh::MeshHost host(pp::core::AppRuntimeMeshExecutors(), pp::MetricsRegistry::Global());
  auto started = host.Start(config);
  ASSERT_TRUE(started) << started.error().message;
  EXPECT_EQ(host.LocalPeerId(), *device);
  host.Stop();
  named = *device;
}

TEST(DeviceOneKeyTest, TheDeviceItsMessagesNameIsTheOneItsMeshRunsUnder) {
  const auto profile = std::filesystem::temp_directory_path() / ("pp_one_key_" + pp::util::GenerateUuid());
  std::filesystem::create_directories(profile);
  std::string first;
  std::string again;
  ExpectOneKey(profile, first);
  ExpectOneKey(profile, again); // the same profile opened again: a stored identity, not a new one
  EXPECT_FALSE(first.empty());
  EXPECT_EQ(first, again);
  std::filesystem::remove_all(profile);
}

} // namespace
