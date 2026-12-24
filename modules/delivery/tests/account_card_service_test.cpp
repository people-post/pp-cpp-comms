#include "delivery/AccountCardService.h"

#include "delivery/testing/FakeAccountCardExchange.h"
#include "core/net/AccountKeyResolver.h"
#include "core/people/ContactsStore.h"
#include "core/people/IdentityStore.h"
#include "core/people/OwnCards.h"
#include "core/people/testing/InMemoryPeerCards.h"
#include "common/runtime/AppRuntime.h"
#include "core/crypto/CryptoConstants.h"
#include "core/crypto/CryptoUtil.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include "delivery/types/Names.h"
#include "core/directory/DirectoryWords.h"

// The account-card service over its port (IAccountCardExchange), on the port's in-memory fake: no network.

namespace pp::delivery {
namespace {

class NoDirectory : public core::IPeopleDirectory {
public:
  Roe<std::vector<core::DirectoryHit>> SearchPeople(const std::string&) override { return None(); }
  Roe<core::DirectoryHit> LookupByAccount(const std::string&) override { return None(); }

private:
  static Error None() { return Error("Directory not configured"); }
};

class AccountCardServiceTest : public ::testing::Test {
protected:
  void SetUp() override {
    AppRuntime::Initialize(AppRuntimeConfig{});
    EnsureSodiumInit();
    dir_ = std::filesystem::temp_directory_path() /
           ("pp_account_card_service_" + std::to_string(reinterpret_cast<uintptr_t>(this)));
    std::filesystem::remove_all(dir_);
    std::filesystem::create_directories(dir_);
    identity_ = std::make_unique<IdentityStore>(dir_.string(), "me");
    ASSERT_TRUE(identity_->SetDek(ByteVector(kDataEncryptionKeySize, 7)));
    ASSERT_TRUE(identity_->LoadOrCreate());
    cards_ = std::make_unique<InMemoryPeerCards>();
    account_keys_ = std::make_unique<AccountKeyResolver>(signing_, kem_store_, *cards_, directory_);
    own_ = std::make_unique<OwnCards>(*identity_, *account_keys_);
    contacts_ = std::make_unique<ContactsStore>(dir_.string());
    service_ = std::make_unique<AccountCardService>(*identity_, *own_, *account_keys_, *contacts_);
  }

  void TearDown() override {
    service_.reset();
    contacts_.reset();
    own_.reset();
    identity_.reset();
    AppRuntime::Shutdown();
    std::filesystem::remove_all(dir_);
  }

  /** Fetch `account_id`'s card from `peer_id`; the fake answers at once, so the result is in on return. */
  std::optional<Roe<PeerCardRecord>> FetchNow(const std::string& peer_id, const std::string& account_id) {
    std::optional<Roe<PeerCardRecord>> got;
    service_->Fetch(peer_id, account_id, [&got](Roe<PeerCardRecord> result) { got.emplace(std::move(result)); });
    return got;
  }

  std::filesystem::path dir_;
  std::unique_ptr<IdentityStore> identity_;
  PeerSigningKeyStore signing_;
  PeerKemKeyStore kem_store_;
  NoDirectory directory_;
  std::unique_ptr<InMemoryPeerCards> cards_;
  std::unique_ptr<AccountKeyResolver> account_keys_;
  std::unique_ptr<OwnCards> own_;
  std::unique_ptr<ContactsStore> contacts_;
  std::unique_ptr<AccountCardService> service_;
  std::shared_ptr<FakeAccountCardExchange> exchange_ = std::make_shared<FakeAccountCardExchange>();
};

TEST_F(AccountCardServiceTest, AttachingAnswersAsksThroughThePort) {
  EXPECT_FALSE(exchange_->Answers());
  service_->Attach(exchange_);
  ASSERT_TRUE(exchange_->Answers());
  // An ask that does not prove its account gets no account card.
  AccountCardRequest stranger;
  stranger.account_id = identity_->Get()->account_id;
  EXPECT_FALSE(exchange_->Ask(stranger, "device-stranger").card.has_value());
}

// A stranger (an ask that does not prove its account) gets our key card only while our audience is everyone.
TEST_F(AccountCardServiceTest, AStrangerGetsTheKeyCardOnlyWhenTheAudienceIsEveryone) {
  service_->Attach(exchange_);
  AccountCardRequest stranger;
  stranger.account_id = identity_->Get()->account_id;
  EXPECT_FALSE(exchange_->Ask(stranger, "device-stranger").key_card.has_value()) << "no audience given: contacts";
  Audience audience = Audience::Contacts;
  service_->SetAudience([&audience] { return audience; });
  EXPECT_FALSE(exchange_->Ask(stranger, "device-stranger").key_card.has_value());
  audience = Audience::Everyone;
  const AccountCardReply everyone = exchange_->Ask(stranger, "device-stranger");
  EXPECT_TRUE(everyone.key_card.has_value());
  EXPECT_FALSE(everyone.card.has_value()) << "never the account card itself";
}

TEST_F(AccountCardServiceTest, AsksTheDeviceThenTheAccountWhenNeitherIsReached) {
  service_->Attach(exchange_);
  auto got = FetchNow("device-1", "account:bob");
  ASSERT_TRUE(got.has_value());
  EXPECT_FALSE(static_cast<bool>(*got));
  EXPECT_EQ(exchange_->Asked(), (std::vector<std::string>{"device-1", "account:bob"}));
}

TEST_F(AccountCardServiceTest, AnAnswerThatIsNotACardEndsTheAsk) {
  service_->Attach(exchange_);
  exchange_->SetReply([](const std::string&, const AccountCardRequest&) -> Roe<AccountCardReply> {
    return AccountCardReply{.error = "not_available"};
  });
  auto got = FetchNow("device-1", "account:bob");
  ASSERT_TRUE(got.has_value());
  EXPECT_FALSE(static_cast<bool>(*got));
  EXPECT_EQ(exchange_->Asked(), (std::vector<std::string>{"device-1"})) << "answered: the account is not asked too";
}

TEST_F(AccountCardServiceTest, DetachedAsksNothing) {
  service_->Attach(exchange_);
  service_->Attach(nullptr);
  auto got = FetchNow("device-1", "account:bob");
  ASSERT_TRUE(got.has_value());
  EXPECT_FALSE(static_cast<bool>(*got));
  EXPECT_TRUE(exchange_->Asked().empty());
}

} // namespace
} // namespace pp::delivery
