// Peer sessions (CR024): what the rows mean is delivery's (an epoch's key, verification, a key bundle), over any
// store; here delivery's sessions in memory. A direct thread sharing its account-level session's row, as the app's
// store keeps them, is the conversation's store's (lib/conversation/tests).
#include "delivery/types/IPeerSessionStore.h"
#include "delivery/PeerSessions.h"
#include "delivery/testing/InMemoryDeliveryStores.h"
#include "delivery/PskFingerprint.h"
#include "core/crypto/CryptoUtil.h"

#include <gtest/gtest.h>
#include "delivery/types/Names.h"

namespace pp::delivery {
namespace {

PeerSessionKey AccountKey(CryptoChannel channel = CryptoChannel::E2e) {
  PeerSessionKey key;
  key.peer_identity_kind = "account";
  key.peer_identity_value = "bob";
  key.channel = channel;
  return key;
}

PeerSessionKey DeviceKey() {
  PeerSessionKey key = AccountKey(CryptoChannel::E2ePublic);
  key.peer_device = "QmBobPhone";
  return key;
}

/** A well-formed master PSK (32 bytes, base64), distinct per `fill`. */
std::string Psk(uint8_t fill) {
  return Base64Encode(ByteVector(32, fill));
}

PeerSessionRecord Session(const PeerSessionKey& key, uint32_t epoch, const std::string& master) {
  PeerSessionRecord record;
  record.key = key;
  record.session_epoch = epoch;
  record.master_psk_b64 = master;
  return record;
}

TEST(PeerSessionStoreTest, AnEpochsKeyIsTheCurrentOneOrARetiredOne) {
  InMemoryPeerSessionStore store;
  PeerSessionRecord record = Session(AccountKey(), 3, "current");
  record.retired_psks.push_back({2, "older", 1000});
  ASSERT_TRUE(store.Save(record));

  EXPECT_EQ(ResolveMasterPskForEpoch(store, AccountKey(), 3).value(), std::optional<std::string>("current"));
  EXPECT_EQ(ResolveMasterPskForEpoch(store, AccountKey(), 2).value(), std::optional<std::string>("older"));
  EXPECT_EQ(ResolveMasterPskForEpoch(store, AccountKey(), 1).value(), std::nullopt) << "an epoch nobody kept";
  EXPECT_EQ(ResolveMasterPskForEpoch(store, DeviceKey(), 3).value(), std::nullopt) << "another session";
}

TEST(PeerSessionStoreTest, VerifyingNeedsTheSessionAndSticks) {
  InMemoryPeerSessionStore store;
  EXPECT_FALSE(MarkPskVerified(store, AccountKey(), 5)) << "no session to verify";
  ASSERT_TRUE(store.Save(Session(AccountKey(), 1, "k")));
  EXPECT_FALSE(IsPskVerified(store, AccountKey()).value());
  ASSERT_TRUE(MarkPskVerified(store, AccountKey(), 5));
  EXPECT_TRUE(IsPskVerified(store, AccountKey()).value());
}

TEST(PeerSessionStoreTest, AnImportedBundleIsUnverifiedAndKeepsTheRetiredTail) {
  InMemoryPeerSessionStore store;
  PeerSessionRecord old = Session(AccountKey(), 1, Psk(1));
  old.psk_verified_at = 5;
  ASSERT_TRUE(store.Save(old));
  ASSERT_TRUE(MarkPskVerified(store, AccountKey(), 5));

  PskBundleV1 bundle;
  bundle.channel = CryptoChannel::E2e;
  bundle.active_epoch = 2;
  bundle.master_psk_b64 = Psk(2);
  bundle.retired_epochs.push_back({1, Psk(1), 10});
  ASSERT_TRUE(ImportPskBundle(store, AccountKey(), bundle));

  EXPECT_FALSE(IsPskVerified(store, AccountKey()).value()) << "a new key is verified again";
  EXPECT_EQ(ResolveMasterPskForEpoch(store, AccountKey(), 2).value(), std::optional<std::string>(Psk(2)));
  EXPECT_EQ(ResolveMasterPskForEpoch(store, AccountKey(), 1).value(), std::optional<std::string>(Psk(1)));
  auto exported = ExportPskBundle(store, AccountKey());
  ASSERT_TRUE(exported);
  EXPECT_EQ(exported->active_epoch, 2u);
  EXPECT_EQ(exported->master_psk_b64, Psk(2));

  bundle.channel = CryptoChannel::E2ePublic;
  EXPECT_FALSE(ImportPskBundle(store, AccountKey(), bundle)) << "a bundle for another channel";
}

TEST(PeerSessionStoreTest, ADevicePairNumbersOnItsOwnAndRestartsInANewEpoch) {
  InMemoryPeerSessionStore store;
  EXPECT_FALSE(store.AllocateSenderSeq(DeviceKey())) << "no session to number in";
  EXPECT_FALSE(store.AllocateSenderSeq(AccountKey())) << "the account's numbering is the thread's";
  ASSERT_TRUE(store.Save(Session(DeviceKey(), 1, "d")));
  EXPECT_EQ(store.AllocateSenderSeq(DeviceKey()).value(), 1u);
  EXPECT_EQ(store.AllocateSenderSeq(DeviceKey()).value(), 2u);
  ASSERT_TRUE(store.Save(Session(DeviceKey(), 1, "d")));
  EXPECT_EQ(store.AllocateSenderSeq(DeviceKey()).value(), 3u) << "a save in the same epoch keeps the numbering";
  ASSERT_TRUE(store.Save(Session(DeviceKey(), 2, "d2")));
  EXPECT_EQ(store.AllocateSenderSeq(DeviceKey()).value(), 1u);
}

TEST(ControlLaneSeenStoreTest, AnIdIsSeenOnceUntilForgotten) {
  InMemoryControlLaneSeenStore seen;
  EXPECT_TRUE(seen.FirstSight("bob", "c1", 0).value());
  EXPECT_FALSE(seen.FirstSight("bob", "c1", 0).value());
  EXPECT_TRUE(seen.FirstSight("carol", "c1", 0).value()) << "per sender";
  seen.Forget("bob", "c1");
  EXPECT_TRUE(seen.FirstSight("bob", "c1", 0).value());
}

// The fingerprint shown is the session key's own, computed by delivery whatever the store keeps (CR024: the store keeps
// rows, delivery says what they mean); a session without a key has none.
TEST(PeerSessionsTest, AFingerprintIsTheKeysWhateverTheStoreKept) {
  PeerSessionRecord record;
  record.psk_fingerprint = "stale";
  EXPECT_EQ(PskFingerprintOf(record), std::nullopt) << "no key, no fingerprint";
  record.master_psk_b64 = Psk(7);
  const auto expected = PskFingerprint::Compute(ByteVector(32, 7));
  ASSERT_TRUE(static_cast<bool>(expected));
  EXPECT_EQ(PskFingerprintOf(record), PskFingerprint::FormatDisplay(*expected));
}

} // namespace
} // namespace pp::delivery
