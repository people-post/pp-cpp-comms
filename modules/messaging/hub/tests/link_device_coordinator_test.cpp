#include "core/crypto/CryptoConstants.h"
#include "delivery/PeerSessions.h"
#include "core/crypto/CryptoUtil.h"
#include "core/crypto/IDekConsumer.h"
#include "core/crypto/ProfileSecretsEngine.h"
#include "core/crypto/RecoveryPhrase.h"
#include "conversation/testing/InMemoryConversationStore.h"
#include "core/people/IdentityStore.h"
#include "core/people/LinkDeviceCoordinator.h"
#include "core/people/LinkOffer.h"

#include "common/Utilities.h"

#include <filesystem>
#include <gtest/gtest.h>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

ByteVector MakeDek() {
  ByteVector dek(kDataEncryptionKeySize);
  for (size_t i = 0; i < dek.size(); ++i) {
    dek[i] = static_cast<uint8_t>(0x31 + i);
  }
  return dek;
}

class LinkDeviceCoordinatorTest : public ::testing::Test {
protected:
  void SetUp() override {
    const auto suffix = util::GenerateUuid();
    old_dir_ = std::filesystem::temp_directory_path() / ("pp_link_coord_old_" + suffix);
    new_dir_ = std::filesystem::temp_directory_path() / ("pp_link_coord_new_" + suffix);
    std::filesystem::remove_all(old_dir_);
    std::filesystem::remove_all(new_dir_);
    std::filesystem::create_directories(old_dir_);
    std::filesystem::create_directories(new_dir_);
  }

  void TearDown() override {
    old_psks_.reset();
    old_threads_.reset();
    std::filesystem::remove_all(old_dir_);
    std::filesystem::remove_all(new_dir_);
  }

  std::filesystem::path old_dir_;
  std::filesystem::path new_dir_;
  std::unique_ptr<InMemoryConversationStore> old_threads_;
  std::unique_ptr<InMemoryPeerSessions> old_psks_;
};

TEST_F(LinkDeviceCoordinatorTest, TheReplySealsTheSeedAloneNoSessionsAndTheNewDeviceKeepsItsOwnDek) {
  const ByteVector main_dek = MakeDek();
  old_threads_ = std::make_unique<InMemoryConversationStore>();
  ASSERT_TRUE(old_threads_->ListThreads());
  old_psks_ = std::make_unique<InMemoryPeerSessions>(*old_threads_);
  ASSERT_TRUE(old_psks_->SetDek(main_dek));

  IdentityStore old_identity(old_dir_.string(), "old");
  ASSERT_TRUE(old_identity.SetDek(main_dek));
  auto old_id = old_identity.LoadOrCreate();
  ASSERT_TRUE(old_id);
  LocalIdentity seeded = *old_id;
  seeded.registered = true;
  seeded.nickname = "alice";
  auto saved = old_identity.Update(seeded);
  ASSERT_TRUE(saved);

  // The old device's account-level public session with Bob: its own, never copied.
  DirectChatTarget public_target;
  public_target.peer_identity_kind = "account";
  public_target.peer_identity_value = "account:bob";
  public_target.channel = ThreadChannel::E2ePublic;
  ASSERT_TRUE(old_threads_->FindOrCreateDirectThread(public_target, "contact-bob", "Bob"));
  auto public_psk = GenerateMasterPsk();
  ASSERT_TRUE(public_psk);
  PeerSessionRecord public_row;
  public_row.key.peer_identity_kind = "account";
  public_row.key.peer_identity_value = "account:bob";
  public_row.key.channel = CryptoChannel::E2ePublic;
  public_row.session_epoch = 3;
  public_row.master_psk_b64 = Base64Encode(*public_psk);
  ASSERT_TRUE(old_psks_->Save(public_row));

  constexpr int64_t kNow = 1'700'000'000'000;
  LinkOffer offer;
  const ByteVector offer_bytes = offer.Begin(kNow).value().offer;
  auto reply = LinkDeviceCoordinator::SealReply(old_identity, offer_bytes, std::nullopt, kNow);
  ASSERT_TRUE(reply) << reply.error().message;
  auto bundle = offer.Open(*reply, kNow + 1000);
  ASSERT_TRUE(bundle) << bundle.error().message;
  EXPECT_EQ(Base64Encode(bundle->seed), saved->recovery_seed_b64.Reveal()) << "the seed, and nothing of the sessions";
  EXPECT_FALSE(bundle->relay.has_value());

  IdentityStore new_identity(new_dir_.string(), "new");
  ProfileSecretsEngine new_secrets; // after the identity it hands the DEK to, so that it goes first
  ASSERT_TRUE(new_secrets.Initialize(new_dir_.string()));
  auto imported =
      LinkDeviceCoordinator::ImportAccount(new_identity, new_secrets, bundle->seed, kCardIntentJoin, "", "device-pin");
  ASSERT_TRUE(imported) << imported.error().message;
  EXPECT_EQ(imported->account_id, saved->account_id);
  EXPECT_NE(imported->peer_id, saved->peer_id);
  EXPECT_EQ(imported->kem_public_key_b64, saved->kem_public_key_b64);
  EXPECT_EQ(imported->kem_private_key_b64, saved->kem_private_key_b64);
  EXPECT_EQ(imported->card_intent, kCardIntentJoin);
  EXPECT_NE(new_secrets.UnlockedDek().value(), main_dek) << "a DEK of its own, wrapped under this device's PIN";
}

/** A store beside the identity, registered with the engine: it takes the key, or refuses it. */
class Store final : public IDekConsumer {
public:
  Roe<void> SetDek(ByteVector dek) override {
    if (refuses) {
      return Error("the store is broken");
    }
    dek_ = std::move(dek);
    return {};
  }
  void ClearDek() override { dek_.clear(); }
  std::string DekConsumerName() const override { return "test store"; }
  bool HasKey() const { return !dek_.empty(); }

  bool refuses = false;

private:
  ByteVector dek_;
};

// A first run (no vault yet): the link makes the vault under the PIN, and every registered store has the key once the
// account is in.
TEST_F(LinkDeviceCoordinatorTest, AFirstRunsLinkGivesEveryStoreTheKey) {
  Store store;
  IdentityStore identity(new_dir_.string(), "new");
  ProfileSecretsEngine secrets;
  ASSERT_TRUE(secrets.Initialize(new_dir_.string()));
  secrets.RegisterDekConsumer(&store);
  const ByteVector seed(kRecoverySeedBytes, 0x21);
  const auto imported =
      LinkDeviceCoordinator::ImportAccount(identity, secrets, seed, kCardIntentJoin, "", "device-pin");
  ASSERT_TRUE(imported) << imported.error().message;
  EXPECT_TRUE(secrets.IsUnlocked());
  EXPECT_TRUE(store.HasKey());
  EXPECT_EQ(identity.Get().value().account_id, imported->account_id);
}

// A store refuses the key on a first run: no account comes in, and what is left is a locked vault under that PIN. A
// second try says to unlock first; the PIN then opens it (the store whole again), and the link goes through.
TEST_F(LinkDeviceCoordinatorTest, AStoreThatRefusesTheKeyLeavesALockedVaultThePinOpens) {
  Store store;
  store.refuses = true;
  IdentityStore identity(new_dir_.string(), "new");
  ProfileSecretsEngine secrets;
  ASSERT_TRUE(secrets.Initialize(new_dir_.string()));
  secrets.RegisterDekConsumer(&store);
  const ByteVector seed(kRecoverySeedBytes, 0x21);
  const auto link = [&] {
    return LinkDeviceCoordinator::ImportAccount(identity, secrets, seed, kCardIntentJoin, "", "device-pin");
  };
  const auto refused = link();
  ASSERT_FALSE(refused);
  EXPECT_NE(refused.error().message.find("test store"), std::string::npos) << refused.error().message;
  EXPECT_FALSE(identity.Get()) << "no account came in";
  EXPECT_TRUE(secrets.HasVault());
  EXPECT_FALSE(secrets.IsUnlocked());
  EXPECT_TRUE(secrets.VerifyPin("device-pin"));

  store.refuses = false;
  const auto again = link();
  ASSERT_FALSE(again);
  EXPECT_EQ(again.error().message, "Unlock this profile first");
  ASSERT_TRUE(secrets.Unlock("device-pin"));
  EXPECT_TRUE(store.HasKey());
  const auto linked = link();
  ASSERT_TRUE(linked) << linked.error().message;
  EXPECT_EQ(identity.Get().value().account_id, linked->account_id);
}

} // namespace
} // namespace pp::messaging
