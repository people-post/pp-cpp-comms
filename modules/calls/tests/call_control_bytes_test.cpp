// What a call's control says, byte for byte (calls/testing/CallControlRows.h), written and read, and what is refused. The
// message that carries it is calls_binding's.
#include "calls/CallControlCodec.h"
#include "calls/testing/CallControlRows.h"

#include <gtest/gtest.h>

#include <string>
#include "calls/types/Names.h"

namespace pp::calls {
namespace {

using namespace control_rows;

constexpr Type kLast = Type::CallGroupRelay;

TEST(CallControlBytesTest, EveryDetailIsWrittenAsItWas) {
  for (const Row& row : Rows()) {
    EXPECT_EQ(row.written, row.bytes) << CallControlTypeToWire(row.type);
  }
}

TEST(CallControlBytesTest, AndReadAsItWasWritten) {
  for (const Row& row : Rows()) {
    EXPECT_EQ(row.again(row.bytes), row.bytes) << CallControlTypeToWire(row.type);
  }
}

TEST(CallControlBytesTest, EveryTypeHasARowAndItsWireName) {
  std::string names;
  for (int type = 0; type <= static_cast<int>(kLast); ++type) {
    const std::string name = CallControlTypeToWire(static_cast<Type>(type));
    names += name + " ";
    EXPECT_EQ(CallControlTypeFromWire(name), static_cast<Type>(type));
    size_t rows = 0;
    for (const Row& row : Rows()) {
      rows += static_cast<int>(row.type) == type ? 1 : 0;
    }
    EXPECT_GE(rows, 1u) << name;
  }
  EXPECT_EQ(names,
            "call_invite call_accept call_decline call_leave call_roster call_media_key call_ended call_summary "
            "call_sfu_attach call_sfu_attach_failed call_hop_refuse call_video_refresh call_circuit_r1 "
            "call_punch_offer call_punch_answer call_caps_update call_join_request call_answered_elsewhere "
            "call_connect_give_up call_remove call_group_relay ");
}

TEST(CallControlBytesTest, ADetailThatDoesNotParseOrNamesNoCallIsRefused) {
  for (const Row& row : Rows()) {
    const std::string name = CallControlTypeToWire(row.type);
    for (const char* bytes : {"", "{", "[]", "7", "{}", R"({"call_id":7})", R"({"identity":"account:bob"})"}) {
      EXPECT_EQ(row.again(bytes), "") << name << " took " << bytes;
    }
  }
}

TEST(CallControlBytesTest, WhatEachTypeCannotDoWithoutIsRefused) {
  EXPECT_FALSE(Codec::DecodeSfuAttach(R"({"call_id":"call:1"})")) << "the relay";
  EXPECT_FALSE(Codec::DecodeCircuitR1(R"({"call_id":"call:1"})")) << "the relay";
  EXPECT_FALSE(Codec::DecodeRemove(R"({"call_id":"call:1"})")) << "who";
  EXPECT_FALSE(Codec::DecodePunch(R"({"call_id":"call:1","epoch_id":"e","window_ms":1})")) << "the addresses";
  EXPECT_FALSE(Codec::DecodePunch(R"({"call_id":"call:1","addrs":["a"]})")) << "the epoch";
  EXPECT_FALSE(Codec::DecodeGroupRelay(R"({"call_id":"call:1","relay":"r","owner":"o"})")) << "the number";
  EXPECT_FALSE(Codec::DecodeAnsweredElsewhere(R"({"call_id":""})"));
}

} // namespace
} // namespace pp::calls
