#pragma once

// What a thread store keeps of a private chat that was cleared or deleted: its floor (IThreadSync::GetPeerSyncState).
// Each store runs these cases, the in-memory one in conversation's tests and the app's in its storage tests. Include
// this in one test file of a binary and instantiate the suite:
//   INSTANTIATE_TEST_SUITE_P(Sqlite, ClearedFloorConformance, ::testing::Values(ClearedFloorKind{"Sqlite", make}),
//                            ClearedFloorKindName);
// A store that is kept on disk also answers the floor after it was closed and opened again: `reopen`.
#include "conversation/types/IThreadStore.h"
#include "core/crypto/CryptoUtil.h"
#include "delivery/E2eRelayPayloadCodec.h"
#include "delivery/types/IPeerSessionStore.h"
#include "delivery/types/ThreadChannel.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {

struct ClearedFloorKind {
  std::string name;
  /** An empty store; what it needs beside itself goes with it. */
  std::function<std::shared_ptr<IThreadStore>()> make;
  /** The peer sessions kept beside it: a chat's key is stored through them. */
  std::function<std::shared_ptr<IPeerSessionStore>(IThreadStore&)> sessions;
  /** The same store, closed and opened again. Empty: it is kept in memory only. */
  std::function<std::shared_ptr<IThreadStore>(std::shared_ptr<IThreadStore>)> reopen = {};
};

inline std::string ClearedFloorKindName(const ::testing::TestParamInfo<ClearedFloorKind>& info) {
  return info.param.name;
}
inline void PrintTo(const ClearedFloorKind& kind, std::ostream* os) {
  *os << kind.name;
}

class ClearedFloorConformance : public ::testing::TestWithParam<ClearedFloorKind> {
protected:
  void SetUp() override {
    store_ = GetParam().make();
    ASSERT_TRUE(store_);
  }

  static DirectChatTarget With(const std::string& peer, const ThreadChannel channel = ThreadChannel::E2e) {
    return {.peer_identity_kind = "account", .peer_identity_value = "account:" + peer, .channel = channel};
  }
  /** The chat with `target`'s peer, made when there is none. */
  std::string Chat(const DirectChatTarget& target) {
    const auto thread = store_->FindOrCreateDirectThread(target, "contact:" + target.peer_identity_value, "A chat");
    EXPECT_TRUE(thread);
    return thread ? thread->id : std::string();
  }
  ThreadMessage Row(const std::string& chat, const uint32_t epoch, const uint64_t seq, const bool ours = false) {
    ThreadMessage row;
    row.id = "message-" + std::to_string(++rows_);
    row.thread_id = chat;
    row.text = "text";
    row.sender_contact_id = ours ? std::string(kLocalSelfContactId) : "contact:peer";
    row.timestamp = 1'760'000'000'000 + static_cast<int64_t>(rows_);
    row.relay_visible = true;
    row.delivery = ours ? MessageDelivery::Relayed : MessageDelivery::Local;
    row.session_epoch = epoch;
    row.sender_seq = seq;
    return row;
  }
  /** The peer's message `seq` taken at `epoch`: its row, and the state that says so. */
  void Take(const std::string& chat, const uint32_t epoch, const uint64_t seq) {
    ASSERT_TRUE(store_->AppendMessage(Row(chat, epoch, seq)));
    PeerSyncState state = State(chat, epoch);
    state.contiguous_peer_seq = state.loaded_max_seq = seq;
    state.loaded_min_seq = state.loaded_min_seq == 0 ? seq : state.loaded_min_seq;
    ASSERT_TRUE(store_->SetPeerSyncState(chat, epoch, state));
  }
  /** As code reads it: a store with no state yet may say so as an error. */
  PeerSyncState State(const std::string& chat, const uint32_t epoch, const std::string& device = {}) const {
    return store_->GetPeerSyncState(chat, epoch, device).valueOr(PeerSyncState{});
  }
  uint64_t Floor(const std::string& chat) const {
    const auto epoch = store_->GetChatTargetSessionEpoch(chat);
    EXPECT_TRUE(epoch);
    return State(chat, epoch.valueOr(1)).history_floor_seq;
  }
  /** `master` typed in as the key of the chat with `peer`, at `epoch`. */
  void Key(const std::string& peer, const uint32_t epoch, const uint8_t master) {
    const auto sessions = GetParam().sessions(*store_);
    ASSERT_TRUE(sessions);
    const auto held = sessions->Load(E2eRelayPayloadCodec::ChatTargetFromThread(With(peer)));
    ASSERT_TRUE(held);
    PeerSessionRecord record = held->value_or(PeerSessionRecord{});
    record.key = E2eRelayPayloadCodec::ChatTargetFromThread(With(peer));
    record.session_epoch = epoch;
    record.master_psk_b64 = Base64Encode(ByteVector(32, master));
    record.psk_verified_at = ++rows_; // what else the record says changes each time
    ASSERT_TRUE(sessions->Save(record));
  }
  void Clear(const std::string& chat) { ASSERT_TRUE(store_->ClearMessages(chat, ClearMessagesOptions{})); }
  void Reopen() {
    if (GetParam().reopen) {
      store_ = GetParam().reopen(std::move(store_));
      ASSERT_TRUE(store_);
    }
  }

  std::shared_ptr<IThreadStore> store_;
  int rows_ = 0;
};

TEST_P(ClearedFloorConformance, AClearPutsItAtTheHighestNumberSeenAndTheStateBeginsAgain) {
  const std::string chat = Chat(With("bob"));
  EXPECT_EQ(Floor(chat), 0u);
  for (const uint64_t seq : {1, 2, 3}) {
    Take(chat, 1, seq);
  }
  EXPECT_EQ(Floor(chat), 0u) << "nothing was cleared";
  Clear(chat);
  const PeerSyncState state = State(chat, 1);
  EXPECT_EQ(state.history_floor_seq, 3u);
  EXPECT_EQ(state.contiguous_peer_seq, 0u);
  EXPECT_EQ(state.loaded_min_seq, 0u);
  EXPECT_EQ(state.loaded_max_seq, 0u);
  EXPECT_EQ(state.phase, PeerSyncPhase::Ok);
  Reopen();
  EXPECT_EQ(Floor(chat), 3u);
}

TEST_P(ClearedFloorConformance, AClearWithNothingNewLeavesIt) {
  const std::string chat = Chat(With("bob"));
  Take(chat, 1, 7);
  for (int n = 0; n < 3; ++n) {
    Clear(chat);
    EXPECT_EQ(Floor(chat), 7u) << n;
  }
  Take(chat, 1, 9);
  Clear(chat);
  EXPECT_EQ(Floor(chat), 9u);
}

TEST_P(ClearedFloorConformance, ItCountsARowPastTheRunAndARunPastTheRows) {
  const std::string ahead = Chat(With("bob"));
  Take(ahead, 1, 2);
  ASSERT_TRUE(store_->AppendMessage(Row(ahead, 1, 40))); // past a hole
  Clear(ahead);
  EXPECT_EQ(Floor(ahead), 40u);

  const std::string behind = Chat(With("carol"));
  Take(behind, 1, 2);
  PeerSyncState state = State(behind, 1);
  state.contiguous_peer_seq = 5;
  ASSERT_TRUE(store_->SetPeerSyncState(behind, 1, state));
  Clear(behind);
  EXPECT_EQ(Floor(behind), 5u);

  const std::string loaded = Chat(With("dave"));
  state = PeerSyncState{};
  state.contiguous_peer_seq = 2;
  state.loaded_max_seq = 6;
  ASSERT_TRUE(store_->SetPeerSyncState(loaded, 1, state));
  Clear(loaded);
  EXPECT_EQ(Floor(loaded), 6u);
}

TEST_P(ClearedFloorConformance, OurOwnNumbersDoNotCount) {
  const std::string chat = Chat(With("bob"));
  Take(chat, 1, 2);
  ASSERT_TRUE(store_->AppendMessage(Row(chat, 1, 90, /*ours=*/true)));
  Clear(chat);
  EXPECT_EQ(Floor(chat), 2u);
}

TEST_P(ClearedFloorConformance, AStoredStateRaisesItAndNeverLowersIt) {
  const std::string chat = Chat(With("bob"));
  Take(chat, 1, 5);
  const PeerSyncState before = State(chat, 1);
  Clear(chat);
  ASSERT_TRUE(store_->SetPeerSyncState(chat, 1, before)); // read before the clear, written after it
  EXPECT_EQ(Floor(chat), 5u);
  PeerSyncState higher = State(chat, 1);
  higher.history_floor_seq = 8;
  ASSERT_TRUE(store_->SetPeerSyncState(chat, 1, higher));
  EXPECT_EQ(Floor(chat), 8u);
  EXPECT_EQ(State(chat, 1, "QmBobPhone").history_floor_seq, 8u) << "the chat's, whichever device wrote";
}

TEST_P(ClearedFloorConformance, AChatDeletedAndOpenedAgainHasIt) {
  const std::string chat = Chat(With("bob"));
  Take(chat, 1, 4);
  ASSERT_TRUE(store_->DeleteThread(chat));
  Reopen();
  const std::string again = Chat(With("bob"));
  EXPECT_NE(again, chat);
  const auto answered = store_->GetPeerSyncState(again, 1);
  ASSERT_TRUE(answered) << "before anything is read there";
  EXPECT_EQ(answered->history_floor_seq, 4u);
  EXPECT_EQ(answered->contiguous_peer_seq, 0u);
  // Nothing new, and deleted or cleared again.
  ASSERT_TRUE(store_->DeleteThread(again));
  const std::string third = Chat(With("bob"));
  EXPECT_EQ(Floor(third), 4u);
  Clear(third);
  EXPECT_EQ(Floor(third), 4u);
}

TEST_P(ClearedFloorConformance, ANewEpochBeginsWithNone) {
  const std::string bumped = Chat(With("bob"));
  Take(bumped, 1, 4);
  Clear(bumped);
  ASSERT_TRUE(store_->BumpLocalChatTargetEpoch(bumped));
  EXPECT_EQ(Floor(bumped), 0u);
  Take(bumped, 2, 1);
  Clear(bumped);
  EXPECT_EQ(Floor(bumped), 1u);

  const std::string adopted = Chat(With("carol"));
  Take(adopted, 1, 4);
  Clear(adopted);
  ASSERT_TRUE(store_->AdoptChatTargetEpoch(adopted, 6));
  EXPECT_EQ(Floor(adopted), 0u);

  const std::string followed = Chat(With("dave"));
  Take(followed, 1, 4);
  Clear(followed);
  PeerSyncState first;
  first.contiguous_peer_seq = first.loaded_min_seq = first.loaded_max_seq = 2;
  ASSERT_TRUE(store_->AppendMessageWithPassiveEpochAdopt(Row(followed, 2, 2), 1, 2, first));
  EXPECT_EQ(Floor(followed), 0u);
  EXPECT_EQ(State(followed, 2).contiguous_peer_seq, 2u);
}

TEST_P(ClearedFloorConformance, ItIsOfTheKeyItWasSeenUnder) {
  const std::string chat = Chat(With("bob"));
  Key("bob", 1, 1);
  Take(chat, 1, 4);
  Clear(chat);
  Key("bob", 1, 1);
  EXPECT_EQ(Floor(chat), 4u) << "the same key stored again";
  ASSERT_TRUE(store_->DeleteThread(chat));
  Reopen();
  const std::string again = Chat(With("bob"));
  Key("bob", 1, 1);
  EXPECT_EQ(Floor(again), 4u) << "and in the chat opened again";
  Key("bob", 1, 2);
  EXPECT_EQ(Floor(again), 0u) << "another key, whose numbering has not begun";
  Take(again, 1, 1);
  Clear(again);
  EXPECT_EQ(Floor(again), 1u);
  Key("bob", 2, 2);
  EXPECT_EQ(Floor(again), 0u) << "a new epoch of it";
}

TEST_P(ClearedFloorConformance, WhatIsLeftOfAnEarlierEpochDoesNotCount) {
  const std::string chat = Chat(With("bob"));
  Take(chat, 1, 50);
  ASSERT_TRUE(store_->BumpLocalChatTargetEpoch(chat));
  Take(chat, 2, 3);
  Clear(chat);
  EXPECT_EQ(Floor(chat), 3u);
}

TEST_P(ClearedFloorConformance, EachChatHasItsOwnAndAPublicOneHasNone) {
  const std::string bob = Chat(With("bob"));
  const std::string carol = Chat(With("carol"));
  Take(bob, 1, 4);
  Take(carol, 1, 9);
  Clear(bob);
  EXPECT_EQ(Floor(bob), 4u);
  EXPECT_EQ(Floor(carol), 0u);

  // A public chat with the same person: a numbering per device, and no floor over them.
  const std::string open = Chat(With("bob", ThreadChannel::E2ePublic));
  EXPECT_EQ(State(open, 1, "QmBobPhone").history_floor_seq, 0u);
  PeerSyncState state;
  state.contiguous_peer_seq = state.loaded_min_seq = state.loaded_max_seq = 6;
  ASSERT_TRUE(store_->SetPeerSyncState(open, 1, state, "QmBobPhone"));
  Clear(open);
  EXPECT_EQ(State(open, 1, "QmBobPhone").history_floor_seq, 0u);
}

TEST_P(ClearedFloorConformance, TheHighestNumberIsKeptAsItIs) {
  constexpr uint64_t kTop = uint64_t{1} << 62;
  const std::string chat = Chat(With("bob"));
  Take(chat, 1, kTop);
  Clear(chat);
  Reopen();
  EXPECT_EQ(Floor(chat), kTop);
}

} // namespace pp::conversation
