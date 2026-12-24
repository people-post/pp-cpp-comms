#include "calls/testing/InMemoryCallStores.h"
#include "calls/CallMediaKeyExchange.h"

#include "calls/CallControlCodec.h"
#include "calls/types/ICallMediaKeyStore.h"
#include "calls/ICallSessionStore.h"
#include "core/crypto/CryptoConstants.h"
#include "core/crypto/CryptoUtil.h"
#include "common/Utilities.h"

#include <filesystem>
#include <gtest/gtest.h>
#include <memory>
#include "calls/types/Names.h"

namespace {
using namespace pp::calls;

ByteVector Bytes(uint8_t seed, size_t size = 32) {
  ByteVector bytes(size);
  for (size_t i = 0; i < size; ++i) {
    bytes[i] = static_cast<uint8_t>(seed + i);
  }
  return bytes;
}

class CallMediaKeyExchangeTest : public ::testing::Test {
protected:
  void SetUp() override {
    dir_ = std::filesystem::temp_directory_path() / ("pp_call_media_key_exchange_" + util::GenerateUuid());
    std::filesystem::create_directories(dir_);
    const std::string db = (dir_ / "profile.db").string();
    keys_ = std::make_unique<InMemoryCallMediaKeyStore>();
    ASSERT_TRUE(keys_->SetDek(Bytes(0xa0, kDataEncryptionKeySize)));
    sessions_ = std::make_unique<InMemoryCallSessionStore>();
    CallSession session;
    session.call_id = kCall;
    session.media_epoch = 1;
    ASSERT_TRUE(sessions_->UpsertSession(session));

    exchange_ = std::make_unique<CallMediaKeyExchange>(*sessions_, *keys_, CallMediaKeyExchange::Transport{});
  }

  void TearDown() override {
    exchange_.reset();
    sessions_.reset();
    keys_->ClearDek();
    keys_.reset();
    std::filesystem::remove_all(dir_);
  }

  static constexpr const char* kCall = "call:rotate";
  std::filesystem::path dir_;
  std::unique_ptr<InMemoryCallMediaKeyStore> keys_;
  std::unique_ptr<InMemoryCallSessionStore> sessions_;
  std::unique_ptr<CallMediaKeyExchange> exchange_;
};

/** A CallMediaKey for `epoch`: the key itself. */
CallMediaKeyDetail MediaKeyDetail(const char* call, uint32_t epoch, const ByteVector& key) {
  CallMediaKeyDetail detail;
  detail.call_id = call;
  detail.media_epoch = epoch;
  detail.media_key_id = "mk:" + std::to_string(epoch);
  detail.media_key_b64 = Base64Encode(key);
  return detail;
}

// The key itself rides the lane copy sealed for this device. Reading it stores nothing: whether it is the call's is the
// workflow's to say (CallKeyAuthority), and storing one it takes never writes the call's row.
TEST_F(CallMediaKeyExchangeTest, AKeyIsReadAndStoredOnlyWhenTaken) {
  const auto offer = exchange_->ReadKey(MediaKeyDetail(kCall, 2, Bytes(0x77)), "account:caller");
  ASSERT_TRUE(offer);
  EXPECT_EQ(offer->sender, "account:caller");
  EXPECT_EQ(offer->epoch, 2u);
  EXPECT_EQ(offer->key_id, "mk:2");
  EXPECT_EQ(offer->key, Bytes(0x77));
  EXPECT_FALSE(keys_->LoadEpochKey(kCall, 2).value());
  ASSERT_TRUE(exchange_->Store(kCall, *offer));
  EXPECT_EQ(keys_->LoadEpochKey(kCall, 2).value().value(), Bytes(0x77));
  EXPECT_EQ(sessions_->LoadSession(kCall).value()->media_epoch, 1u) << "the exchange never writes the row";
}

TEST_F(CallMediaKeyExchangeTest, AMessageWithNoKeyOrAMalformedOneBringsNone) {
  CallMediaKeyDetail none = MediaKeyDetail(kCall, 2, Bytes(0x77));
  none.media_key_b64.clear();
  EXPECT_FALSE(exchange_->ReadKey(none, "account:caller"));
  EXPECT_FALSE(exchange_->ReadKey(MediaKeyDetail(kCall, 2, Bytes(0x10, 16)), "account:caller")) << "the wrong size";
}

} // namespace
