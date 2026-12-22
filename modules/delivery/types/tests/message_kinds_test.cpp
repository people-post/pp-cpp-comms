// The message kinds' registry: every kind declares a category and what it derives agrees with it; a kind an older app
// does not read carries a fallback line, or has none and rides the lane, which such an app drops unseen; an unknown
// kind without a fallback is no line (MK009) (docs/architecture/MESSAGE_CATEGORIES.md).
#include "delivery/types/MessageKinds.h"

#include "delivery/types/IControlLaneSeenStore.h"
#include "delivery/types/SystemControl.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <set>
#include <string>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {
namespace {

ThreadMessage Row(const std::string& control_type) {
  ThreadMessage message;
  message.content_type = ChatContentType::System;
  message.payload_json = std::string(R"({"control_type":")") + control_type + R"("})";
  return message;
}

/** The fallback names "you" (any case, as a word) or a placeholder: it would read wrong on the sender's own device. */
bool NamesSomeone(std::string_view text) {
  if (text.find('{') != std::string_view::npos || text.find('<') != std::string_view::npos) {
    return true;
  }
  std::string lower(text);
  std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return std::tolower(c); });
  for (size_t at = lower.find("you"); at != std::string::npos; at = lower.find("you", at + 1)) {
    const bool starts = at == 0 || !std::isalpha(static_cast<unsigned char>(lower[at - 1]));
    if (starts) {
      return true; // you, your, yours
    }
  }
  return false;
}

TEST(MessageKindsTest, EveryKindIsDeclaredOnceWithAnOwnerAndARightfulShape) {
  std::set<std::string_view> seen;
  for (const MessageKind& kind : MessageKinds()) {
    SCOPED_TRACE(std::string(kind.control_type));
    EXPECT_FALSE(kind.control_type.empty());
    EXPECT_TRUE(seen.insert(kind.control_type).second) << "declared twice";
    EXPECT_FALSE(kind.owner.empty()) << "no owner";
    switch (kind.category) {
      case MessageCategory::Signal:
      case MessageCategory::Ask:
        EXPECT_EQ(kind.line, MessageLine::None) << "a Signal or an Ask is never a line";
        EXPECT_EQ(CarrierOf(kind), MessageCarrier::Lane);
        EXPECT_GT(kind.lifetime_ms, 0);
        EXPECT_TRUE(kind.fallback_text.empty());
        EXPECT_EQ(kind.local, LocalScope::None);
        break;
      case MessageCategory::LocalLine:
        EXPECT_EQ(kind.sender, MessageSender::NoOne) << "never received";
        EXPECT_EQ(kind.lifetime_ms, 0) << "never sent";
        EXPECT_EQ(CarrierOf(kind), MessageCarrier::None);
        EXPECT_NE(kind.local, LocalScope::None) << "about this device, or derivable on every device";
        EXPECT_NE(kind.line, MessageLine::None) << "a Local line is a line";
        break;
      case MessageCategory::Fact:
        EXPECT_GT(kind.lifetime_ms, 0);
        EXPECT_NE(kind.sender, MessageSender::NoOne);
        EXPECT_EQ(kind.local, LocalScope::None);
        break;
    }
    if (kind.audience == MessageAudience::OwnDevices && kind.category != MessageCategory::LocalLine) {
      EXPECT_EQ(kind.sender, MessageSender::OwnAccount) << "to our own devices: only they send it";
    }
  }
}

// MK001: a control type's name is never reused. A retired type stays listed; no kind is declared under it.
TEST(MessageKindsTest, NoKindIsDeclaredUnderARetiredName) {
  const std::set<std::string_view> retired(RetiredControlTypes().begin(), RetiredControlTypes().end());
  for (const char* old_lane_type : {"relay_invite", "relay_invite_ack", "relay_invite_end"}) {
    EXPECT_TRUE(retired.contains(old_lane_type)) << old_lane_type << ": the old lane invite's types stay retired";
    EXPECT_EQ(FindMessageKind(old_lane_type), nullptr) << old_lane_type;
  }
  EXPECT_EQ(DeclaredUnderRetiredName(MessageKinds()), nullptr);

  // The check catches a kind that takes a retired name, wherever it sits.
  std::vector<MessageKind> kinds(MessageKinds().begin(), MessageKinds().end());
  MessageKind reused = kinds.front();
  reused.control_type = "relay_invite_ack";
  kinds.push_back(reused);
  const MessageKind* found = DeclaredUnderRetiredName(kinds);
  ASSERT_NE(found, nullptr) << "a kind declared under a retired name";
  EXPECT_EQ(found->control_type, "relay_invite_ack");
  EXPECT_EQ(DeclaredUnderRetiredName(std::span<const MessageKind>(kinds).first(kinds.size() - 1)), nullptr);
}

TEST(MessageKindsTest, WhatAKindDerivesAgreesWithItsLifetime) {
  for (const MessageKind& kind : MessageKinds()) {
    SCOPED_TRACE(std::string(kind.control_type));
    EXPECT_LE(kind.lifetime_ms, kRelayFullWindowMs) << "the relay keeps nothing longer";
    const bool lane = CarrierOf(kind) == MessageCarrier::Lane;
    const int64_t ttl_s = RelayTtlSecondsOf(kind);
    if (lane) {
      if (ttl_s > 0) {
        EXPECT_GE(ttl_s * 1000, kind.lifetime_ms) << "the relay keeps it as long as it lives";
        EXPECT_TRUE(ttl_s == 120 || ttl_s == 61 * 60 || ttl_s == 7 * 24 * 60 * 60) << "a fixed tier";
      } else {
        EXPECT_GT(kind.lifetime_ms, 7LL * 24 * 60 * 60 * 1000) << "the full window only past the week tier";
      }
      EXPECT_EQ(AcceptedAgeMsOf(kind), kind.lifetime_ms);
      EXPECT_EQ(RetryWindowMsOf(kind), kind.lifetime_ms);
      EXPECT_LE(SeenRetentionMsOf(kind), IControlLaneSeenStore::kRetentionMs);
      if (kind.lifetime_ms > IControlLaneSeenStore::kRetentionMs) {
        EXPECT_TRUE(kind.applies_twice_alike) << "outlives the seen-store: a late repeat must apply alike";
      }
    } else {
      EXPECT_EQ(ttl_s, 0) << "the stream, or never sent: no lane tier";
    }
  }
}

TEST(MessageKindsTest, AKindAnOlderAppDoesNotReadCarriesAFallbackOrRidesTheLane) {
  for (const MessageKind& kind : MessageKinds()) {
    SCOPED_TRACE(std::string(kind.control_type));
    if (kind.category != MessageCategory::Fact || kind.released) {
      continue;
    }
    EXPECT_FALSE(kind.stays_on_stream) << "only a released kind keeps the stream without a line";
    if (kind.line != MessageLine::None) {
      // An older app shows an unknown System kind as a line with its `text`: one that reads right on any device.
      EXPECT_FALSE(kind.fallback_text.empty()) << "a visible Fact needs an English fallback";
      EXPECT_FALSE(NamesSomeone(kind.fallback_text)) << "a fallback names neither 'you' nor the sender";
    }
    if (kind.line == MessageLine::None) {
      // No line: the lane, which an app that does not know the kind drops unseen. Nothing more is needed.
      EXPECT_EQ(CarrierOf(kind), MessageCarrier::Lane) << "a new no-line Fact rides the lane";
    }
  }
}

/**
 * The stream kinds with a line that carry no fallback text: all released before MK009, so every app that hides an
 * unknown kind without a fallback declares them, and none of them is ever hidden. CLOSED: it never grows. A stream kind
 * with a line declared from MK009 on carries a fallback for as long as it is declared, released or not — an app older
 * than it would hide it otherwise. A failing test below means the new kind needs its fallback, not a place here.
 */
constexpr std::array<std::string_view, 8> kLinesWithoutFallbackBeforeMk009 = {
    "group_invite",    "call_summary",  "initiation_offer", "initiation_accept",
    "charge_required", "promise_offer", "promise_accept",   "promise_outcome",
};

TEST(MessageKindsTest, EveryStreamKindWithALineCarriesAFallback) {
  for (const MessageKind& kind : MessageKinds()) {
    SCOPED_TRACE(std::string(kind.control_type));
    if (CarrierOf(kind) != MessageCarrier::Stream || kind.line == MessageLine::None) {
      continue;
    }
    const bool before_mk009 =
        std::find(kLinesWithoutFallbackBeforeMk009.begin(), kLinesWithoutFallbackBeforeMk009.end(),
                  kind.control_type) != kLinesWithoutFallbackBeforeMk009.end();
    if (before_mk009) {
      EXPECT_TRUE(kind.released) << "the closed list holds released kinds only";
      continue;
    }
    // An app that does not know it hides it unless it carries a text to show (MK009).
    EXPECT_FALSE(kind.fallback_text.empty()) << "a stream kind with a line carries an English fallback";
  }
  for (const std::string_view type : kLinesWithoutFallbackBeforeMk009) {
    SCOPED_TRACE(std::string(type));
    EXPECT_NE(FindMessageKind(type), nullptr) << "a name in the closed list is a declared kind";
  }
}

TEST(MessageKindsTest, AnUnknownKindShowsByItsFallbackOrNotAtAll) {
  // MK009: no fallback text, no line — not read, counted, previewed or woken for, in a 1:1 chat or a group's.
  const ThreadMessage bare = Row("a_kind_of_a_newer_app");
  EXPECT_TRUE(UnknownKindWithoutFallback(bare));
  EXPECT_FALSE(InTimeline(bare, true));
  EXPECT_FALSE(InTimeline(bare, false));
  EXPECT_TRUE(HiddenInDirectThread(bare));
  EXPECT_TRUE(QuietByKind(bare));
  EXPECT_FALSE(MayWakeByKind(bare));
  ThreadMessage blank = bare;
  blank.text = " \n";
  EXPECT_TRUE(UnknownKindWithoutFallback(blank)) << "white space is no fallback";

  // With a fallback: the line it is today, shown by its text.
  ThreadMessage with_fallback = bare;
  with_fallback.text = "Something new. Update the app to see it.";
  EXPECT_FALSE(UnknownKindWithoutFallback(with_fallback));
  EXPECT_TRUE(InTimeline(with_fallback, true));
  EXPECT_TRUE(InTimeline(with_fallback, false));
  EXPECT_FALSE(HiddenInDirectThread(with_fallback));
  EXPECT_FALSE(QuietByKind(with_fallback));
  EXPECT_TRUE(MayWakeByKind(with_fallback));

  // Untouched: a declared kind, an ordinary message, a System message naming no type.
  EXPECT_FALSE(UnknownKindWithoutFallback(Row("group_invite")));
  EXPECT_FALSE(UnknownKindWithoutFallback(Row("member_joined")));
  ThreadMessage text;
  EXPECT_FALSE(UnknownKindWithoutFallback(text)) << "an ordinary message, even an empty one";
  ThreadMessage untyped;
  untyped.content_type = ChatContentType::System;
  untyped.payload_json = R"({"note":"x"})";
  EXPECT_FALSE(UnknownKindWithoutFallback(untyped));
  EXPECT_TRUE(InTimeline(untyped, true));
}

TEST(MessageKindsTest, TheTimelineHoldsLinesOnly) {
  EXPECT_TRUE(InTimeline(Row("group_invite"), true)) << "the invitation is the line in the 1:1 chat";
  EXPECT_FALSE(InTimeline(Row("member_joined"), true)) << "a group's event in the 1:1 chat: no line there";
  EXPECT_TRUE(InTimeline(Row("member_joined"), false)) << "the group's chat: the line its receiver wrote";
  EXPECT_FALSE(InTimeline(Row("call_invite"), true)) << "a Signal";
  EXPECT_FALSE(InTimeline(Row("card_ask"), true)) << "an Ask";
  EXPECT_FALSE(InTimeline(Row("device_features"), true)) << "a lane Fact: never stored";
  EXPECT_TRUE(InTimeline(Row("call_summary"), true));
  EXPECT_TRUE(InTimeline(Row("send_failure"), true)) << "a Local line";
  EXPECT_TRUE(InTimeline(Row("node_invite"), true)) << "the invitation's line";
  ThreadMessage unknown = Row("a_kind_of_a_newer_app");
  unknown.text = "Something new. Update the app to see it.";
  EXPECT_TRUE(InTimeline(unknown, true)) << "unknown: its fallback text, as an older app shows it";
  ThreadMessage text;
  text.text = "hello";
  EXPECT_TRUE(InTimeline(text, true));

  EXPECT_TRUE(HiddenInDirectThread(Row("group_roster_statement")));
  EXPECT_TRUE(HiddenInDirectThread(Row("psk_rotate")));
  EXPECT_FALSE(HiddenInDirectThread(Row("group_invite")));
  EXPECT_FALSE(HiddenInDirectThread(Row("send_failure"))) << "a Local line is no Fact";
}

TEST(MessageKindsTest, ANoLineOrQuietKindNeverWakes) {
  EXPECT_FALSE(MayWakeByKind(Row("member_left")));
  EXPECT_FALSE(MayWakeByKind(Row("relay_pay_seen")));
  EXPECT_TRUE(MayWakeByKind(Row("group_invite")));
  EXPECT_TRUE(MayWakeByKind(Row("node_invite")));
  EXPECT_TRUE(MayWakeByKind(Row("call_summary"))) << "by the message: its sender decides";
  EXPECT_TRUE(QuietByKind(Row("relay_pay_seen")));
  EXPECT_FALSE(QuietByKind(Row("relay_pay_card")));
}

TEST(MessageKindsTest, TiersFollowLifetimes) {
  EXPECT_EQ(RelayTtlSecondsOf(*FindMessageKind("call_invite")), 120) << "live signaling: two minutes";
  EXPECT_EQ(RelayTtlSecondsOf(*FindMessageKind("card_ask")), 61 * 60) << "the lane's hour";
  EXPECT_EQ(RelayTtlSecondsOf(*FindMessageKind("file_ask")), 7 * 24 * 60 * 60) << "kept a week";
  EXPECT_EQ(RelayTtlSecondsOf(*FindMessageKind("sent_copy")), 0) << "a no-line Fact kept 90 days";
  EXPECT_EQ(RelayTtlSecondsOf(*FindMessageKind("node_invite")), 0) << "an opening: the stream";
  EXPECT_EQ(RelayTtlSecondsOf(*FindMessageKind("member_joined")), 0) << "the stream";
  EXPECT_TRUE(KeptAWeek("device_features"));
  EXPECT_TRUE(KeptAWeek("file_offer"));
  EXPECT_FALSE(KeptAWeek("card_ask"));
  EXPECT_FALSE(KeptAWeek("not_declared"));
}

TEST(MessageKindsTest, AFamilyOfDeclaredKindsWaitsAsTheyDerive) {
  SystemControlFamily family;
  family.name = "relay_grant";
  DeclareKinds(family, {"relay_grant", "relay_grant_ack", "relay_grant_ask"});
  EXPECT_EQ(family.lane_max_age_ms, 60 * 60 * 1000);
  EXPECT_FALSE(family.week_lane);

  SystemControlFamily week;
  DeclareKinds(week, {"file_ask"});
  EXPECT_EQ(week.lane_max_age_ms, kWeekLaneMaxAgeMs);
  EXPECT_TRUE(week.week_lane);

  SystemControlRegistry registry;
  SystemControlFamily copies;
  copies.name = "sent_copy";
  copies.owns = [](const ThreadMessage& message) { return ControlTypeOf(message) == "sent_copy"; };
  DeclareKinds(copies, {"sent_copy"});
  registry.Bind(copies);
  ASSERT_TRUE(registry.Find(Row("sent_copy")));
  EXPECT_EQ(registry.Find(Row("sent_copy"))->lane_max_age_ms, kRelayFullWindowMs)
      << "a kind kept past a week waits its lifetime: not clamped to the lane's hour";
}

TEST(MessageKindsTest, TheRegistryAdmitsASenderByItsKindsRule) {
  SystemControlRegistry registry;
  SystemControlFamily family;
  family.name = "test";
  DeclareKinds(family, {"device_features", "node_invite", "file_offer", "card_ask"});
  SystemControlContext stranger{.sender_identity = "stranger"};
  SystemControlContext self{.sender_identity = "self"};
  SystemControlContext friend_of_ours{.sender_identity = "friend"};
  SystemControlContext co_member{.sender_identity = "co-member"};
  for (const char* kind : {"device_features", "node_invite"}) {
    EXPECT_FALSE(registry.Admit(family, Row(kind), self)) << kind << ": no rules bound: refused (fails closed)";
  }
  registry.SetSenderRules({.own_account = [] { return std::string("self"); }});
  EXPECT_TRUE(registry.Admit(family, Row("device_features"), self));
  EXPECT_FALSE(registry.Admit(family, Row("node_invite"), friend_of_ours)) << "its contact port unbound: refused";

  registry.SetSenderRules(
      {.own_account = [] { return std::string("self"); },
       .contact = [](const std::string& account) { return account == "friend"; },
       .peer = [](const std::string& account) { return account == "friend" || account == "co-member"; }});
  EXPECT_FALSE(registry.Admit(family, Row("device_features"), stranger)) << "ours only";
  EXPECT_TRUE(registry.Admit(family, Row("device_features"), self));
  EXPECT_FALSE(registry.Admit(family, Row("node_invite"), stranger)) << "a contact only";
  EXPECT_FALSE(registry.Admit(family, Row("node_invite"), co_member)) << "a group's member is not a contact";
  EXPECT_TRUE(registry.Admit(family, Row("node_invite"), friend_of_ours));
  EXPECT_FALSE(registry.Admit(family, Row("node_invite"), self))
      << "a contact's: our own sent copy is filed, not applied";
  EXPECT_EQ(FindMessageKind("node_invite")->audience, MessageAudience::Contact);
  EXPECT_TRUE(registry.Admit(family, Row("file_offer"), self)) << "its audience is both: our other devices tell us";
  EXPECT_EQ(FindMessageKind("file_offer")->audience, MessageAudience::Both);
  EXPECT_TRUE(registry.Admit(family, Row("card_ask"), stranger)) << "any account; the family judges";
  EXPECT_FALSE(registry.Admit(family, Row("not_declared"), friend_of_ours)) << "a family of declared kinds";
  EXPECT_FALSE(registry.Admit(family, Row("send_failure"), self)) << "a Local line is never received";
}

TEST(MessageKindsTest, ALocalLinesIdIsTheSameOnEveryDevice) {
  EXPECT_EQ(LocalLineId("relay_pay_seen", "relay-1:42"), LocalLineId("relay_pay_seen", "relay-1:42"));
  EXPECT_NE(LocalLineId("relay_pay_seen", "relay-1:42"), LocalLineId("relay_pay_ending", "relay-1:42"));
}

} // namespace
} // namespace pp::delivery
