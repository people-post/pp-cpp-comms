// What names and proves a seat at a media relay (RelaySeatKeys; pp-specs contracts/media/MEDIA_FRAMES.md § Seats and
// keys), frozen: the epoch secret for each product's label, a session's name and a seat's key at a relay (pp-specs'
// vectors/media_relay_seat_vectors.json). PP_WRITE_MEDIA_RELAY_SEAT_VECTORS=<path> writes a fresh file.
#include "live/RelaySeatKeys.h"

#include "common/ValueJson.h"
#include "core/base/testing/VectorFile.h"
#include "core/crypto/CryptoUtil.h"
#include "crypto/SodiumUtil.h"

#include <gtest/gtest.h>

#include <span>
#include <string>
#include <utility>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {
namespace {

using pp::common::Array;
using pp::common::ArrayValue;
using pp::common::Object;
using pp::common::ObjectValue;
using pp::common::Value;
using pp::core::test::VectorFile;

const VectorFile kFile{PP_MEDIA_RELAY_SEAT_VECTORS_PATH, "PP_WRITE_MEDIA_RELAY_SEAT_VECTORS"};

constexpr char kCallsLabel[] = "call_relay_seat";
constexpr char kShowsLabel[] = "broadcast_relay_seat";
// Two PeerIds as a relay has them (pp-cpp-crypto's golden ones, crypto/PeerId.h).
constexpr char kRelayA[] = "QmTWkSQAcGsETogTFKrPJ3GzdHG3vP9UwXVyp2HeK9YBvP";
constexpr char kRelayB[] = "QmeKYz9h9AozszFqAkRzwxx4xGheEMYRVrLHuh7EMG7Bie";
constexpr char kCall[] = "call:00000000-0000-4000-8000-000000000001";
constexpr char kShow[] = "live:show:00ff";

/** 32 bytes from `first`, one up each. */
std::vector<uint8_t> MediaKey(const uint8_t first) {
  std::vector<uint8_t> key(kRelaySeatSecretBytes);
  for (size_t i = 0; i < key.size(); ++i) {
    key[i] = static_cast<uint8_t>(first + i);
  }
  return key;
}
std::string Hex(const std::span<const uint8_t> bytes) {
  return BytesToHex(std::vector<uint8_t>(bytes.begin(), bytes.end()));
}
std::string Text(const std::span<const uint8_t> bytes) {
  return crypto::Base64UrlEncode(crypto::ByteVector(bytes.begin(), bytes.end()));
}
RelayEpochSecret Secret(const uint8_t first, const char* label) {
  return std::move(*RelayEpochSecretOf(MediaKey(first), label));
}

Value SecretRow(const char* name, const uint8_t first, const char* label) {
  Object row;
  row.set("name", name);
  row.set("media_key_hex", Hex(MediaKey(first)));
  row.set("label", label);
  row.set("epoch_secret_hex", Hex(Secret(first, label).View()));
  return ObjectValue(std::move(row));
}
Value NameRow(const char* name, const std::string& session_id, const std::string& peer) {
  const RelaySeatName made = *RelaySeatNameAt(session_id, peer);
  Object row;
  row.set("name", name);
  row.set("session_id", session_id);
  row.set("peer", peer);
  row.set("session_name_hex", Hex(made));
  row.set("session_name_wire", Text(made));
  return ObjectValue(std::move(row));
}
Value KeyRow(const char* name, const uint8_t first, const char* label, const std::string& session_id,
             const std::string& peer) {
  const RelayEpochSecret secret = Secret(first, label);
  const RelaySeatName seat = *RelaySeatNameAt(session_id, peer);
  const RelaySeatKey key = std::move(*RelaySeatKeyAt(secret, peer, seat));
  Object row;
  row.set("name", name);
  row.set("epoch_secret_hex", Hex(secret.View()));
  row.set("peer", peer);
  row.set("session_name_hex", Hex(seat));
  row.set("seat_key_hex", Hex(key.View()));
  row.set("seat_key_wire", Text(key.View()));
  return ObjectValue(std::move(row));
}

Object BuildVectors() {
  Object file;
  file.set("format", "pp media relay seat vectors v1");
  file.set("about",
           "A seat at a media relay, control v2 (contracts/media/MEDIA_FRAMES.md, Seats and keys), from fixed "
           "inputs: the epoch secret of a media key under each product's label, a session's name at a relay, "
           "and a seat's key there. `_wire` is the base64url text a frame carries.");
  file.set("epoch_secrets", ArrayValue({SecretRow("a call's first epoch", 0x00, kCallsLabel),
                                        SecretRow("a call's next epoch", 0x20, kCallsLabel),
                                        SecretRow("a show, from the same key as the call's", 0x00, kShowsLabel)}));
  file.set("names",
           ArrayValue({NameRow("a call at relay A", kCall, kRelayA), NameRow("the call at relay B", kCall, kRelayB),
                       NameRow("a show at relay A", kShow, kRelayA),
                       NameRow("a session id beyond ASCII", "live:caf\xc3\xa9", kRelayA)}));
  file.set("seat_keys", ArrayValue({KeyRow("a call's first epoch at relay A", 0x00, kCallsLabel, kCall, kRelayA),
                                    KeyRow("its next epoch at relay A", 0x20, kCallsLabel, kCall, kRelayA),
                                    KeyRow("its first epoch at relay B", 0x00, kCallsLabel, kCall, kRelayB),
                                    KeyRow("a show at relay A", 0x00, kShowsLabel, kShow, kRelayA)}));
  return file;
}

TEST(RelaySeatVectorsTest, WriteAFreshFileWhenAsked) {
  if (!kFile.WriteRequested()) {
    GTEST_SKIP() << kFile.SkipReason();
  }
  ASSERT_TRUE(kFile.Write(BuildVectors()));
}

TEST(RelaySeatVectorsTest, TheCommittedFileIsWhatTheBuildersMake) {
  EXPECT_EQ(kFile.ReadText(), VectorFile::Text(BuildVectors())) << kFile.RegenerateHint();
}

TEST(RelaySeatKeysTest, RefusesWhatNoSeatCanHave) {
  EXPECT_FALSE(RelayEpochSecretOf(std::vector<uint8_t>(31, 1), kCallsLabel));
  EXPECT_FALSE(RelayEpochSecretOf(std::vector<uint8_t>(33, 1), kCallsLabel));
  EXPECT_FALSE(RelayEpochSecretOf(MediaKey(0), ""));
  EXPECT_FALSE(RelaySeatNameAt("", kRelayA));
  EXPECT_FALSE(RelaySeatNameAt(kCall, ""));
  EXPECT_TRUE(RelaySeatNameAt(kCall, std::string(65535, 'x')));
  EXPECT_FALSE(RelaySeatNameAt(kCall, std::string(65536, 'x')));
  const RelaySeatName name = *RelaySeatNameAt(kCall, kRelayA);
  RelayEpochSecret secret = Secret(0, kCallsLabel);
  EXPECT_FALSE(RelaySeatKeyAt(secret, "", name));
  EXPECT_FALSE(RelaySeatKeyAt(secret, std::string(65536, 'x'), name));
  EXPECT_TRUE(RelaySeatKeyAt(secret, kRelayA, name));
  const RelayEpochSecret taken = std::move(secret);
  EXPECT_FALSE(RelaySeatKeyAt(secret, kRelayA, name))
      << "a secret moved away is none"; // NOLINT(bugprone-use-after-move)
  EXPECT_TRUE(taken.IsSet());
}

} // namespace
} // namespace pp::live
