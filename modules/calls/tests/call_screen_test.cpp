#include "calls/CallScreen.h"

#include <gtest/gtest.h>
#include "calls/types/Names.h"

namespace pp::calls {
namespace {

using Status = CallScreen::Status;

InCallStatus Decide(InCallSignals s) {
  return DecideInCallStatus(s);
}

TEST(CallScreenTest, NothingStartedYetReadsCalling) {
  InCallSignals s;
  EXPECT_EQ(Decide(s).status, Status::Calling);
  EXPECT_FALSE(Decide(s).media_connected);
  EXPECT_TRUE(Decide(s).show_invite);
}

TEST(CallScreenTest, LiveMediaIsConnectedWithTheTimer) {
  InCallSignals s;
  s.media_chrome_live = true;
  const InCallStatus out = Decide(s);
  EXPECT_EQ(out.status, Status::Connected);
  EXPECT_TRUE(out.media_connected);
  EXPECT_TRUE(out.show_elapsed);
}

// LS009 change 1: a 1:1 call whose media failed for good has ended (the app keeps its failed page from the end
// record); a group call's failed leg waits for its relay. An open call never reads "couldn't connect" or "disconnected".
TEST(CallScreenTest, AnOpenCallNeverReadsCouldntConnectOrDisconnected) {
  for (const CallMediaStatus status :
       {CallMediaStatus::None, CallMediaStatus::Connecting, CallMediaStatus::Live, CallMediaStatus::Reconnecting}) {
    for (const bool was_connected : {false, true}) {
      InCallSignals s;
      s.media_status = status;
      s.was_connected = was_connected;
      const Status shown = Decide(s).status;
      EXPECT_NE(shown, Status::CouldntConnect) << static_cast<int>(status);
      EXPECT_NE(shown, Status::Disconnected) << static_cast<int>(status);
    }
  }
}

TEST(CallScreenTest, ActivityShowsUntilMediaIsLive) {
  InCallSignals s;
  s.activity = "Switching media path";
  s.media_status = CallMediaStatus::Connecting;
  s.take = LiveSessionPath::Take::Move;
  InCallStatus out = Decide(s);
  EXPECT_EQ(out.status, Status::Activity);
  EXPECT_FALSE(out.activity_spent);

  s.media_chrome_live = true; // live: the activity is spent
  out = Decide(s);
  EXPECT_TRUE(out.activity_spent);
  EXPECT_EQ(out.status, Status::Connected);

  s.recovery = CallRecovery::Reattaching; // still recovering the group path: the activity stays
  out = Decide(s);
  EXPECT_FALSE(out.activity_spent);
  EXPECT_EQ(out.status, Status::Activity);
}

TEST(CallScreenTest, AConnectedCallSwitchingPathReadsReconnectingNotTheStacksActivityWords) {
  // The reconnect capsule is the only prompt; "Switching to another line…" is not shown on top of it.
  InCallSignals s;
  s.was_connected = true;
  s.activity = "Switching to another line…";
  s.media_status = CallMediaStatus::Connecting;
  s.take = LiveSessionPath::Take::Waiting;
  s.recovery = CallRecovery::WaitingForHop;
  const InCallStatus out = Decide(s);
  EXPECT_EQ(out.status, Status::Reconnecting);
  EXPECT_TRUE(out.show_elapsed);
  EXPECT_EQ(out.hint, CallScreen::Hint::None);
}

TEST(CallScreenTest, ReconnectingKeepsTheTimerAndOutranksConnected) {
  InCallSignals s;
  s.media_status = CallMediaStatus::Reconnecting;
  s.media_chrome_live = true;
  const InCallStatus out = Decide(s);
  EXPECT_EQ(out.status, Status::Reconnecting);
  EXPECT_TRUE(out.show_elapsed);
}

TEST(CallScreenTest, TheHopPathSteps) {
  InCallSignals s;
  s.media_active = true;
  s.media_status = CallMediaStatus::Connecting;
  s.take = LiveSessionPath::Take::Move;
  EXPECT_EQ(Decide(s).status, Status::SettingUpGroup);
  s.media_status = CallMediaStatus::Connecting;
  s.take = LiveSessionPath::Take::Waiting;
  EXPECT_EQ(Decide(s).status, Status::WaitingForMediaPath);
  s.media_status = CallMediaStatus::Connecting;
  s.take = LiveSessionPath::Take::Attach;
  EXPECT_EQ(Decide(s).status, Status::Connecting);
  s.recovery = CallRecovery::Migrating; // a latch only: an attach still owns the line
  EXPECT_EQ(Decide(s).status, Status::Connecting);
  s.media_status = CallMediaStatus::Connecting;
  s.take = LiveSessionPath::Take::None; // the latch shows once nothing else does
  EXPECT_EQ(Decide(s).status, Status::SettingUpGroup);
  s.recovery = CallRecovery::WaitingForHop;
  EXPECT_EQ(Decide(s).status, Status::WaitingForMediaPath);
}

// The call is carried, but this device may be behind its key: the line alone says so.
TEST(CallScreenTest, BehindTheCallsKeyReadsReconnectingAndNothingElseChanges) {
  InCallSignals s;
  s.media_active = true;
  s.media_chrome_live = true;
  s.media_status = CallMediaStatus::Live;
  s.was_connected = true;
  ASSERT_EQ(Decide(s).status, Status::Connected);
  s.recovery = CallRecovery::BehindKey;
  EXPECT_EQ(Decide(s).status, Status::Reconnecting);
  EXPECT_TRUE(Decide(s).media_connected);
  EXPECT_TRUE(Decide(s).show_elapsed) << "the call timer runs on";
  EXPECT_FALSE(RecoveryInFlight(CallRecovery::BehindKey)) << "no path decision goes by it";
  s.activity = "Switching line…";
  EXPECT_EQ(Decide(s).status, Status::Reconnecting);
  EXPECT_TRUE(Decide(s).activity_spent) << "as without it";
}

// The line reads the call's state only, never the engine's: media running on a call that is not live
// yet (its chrome not live) is Connecting.
TEST(CallScreenTest, MediaRunningOnACallNotLiveYetReadsConnecting) {
  InCallSignals s;
  s.media_active = true;
  s.media_status = CallMediaStatus::Live; // not connecting, not live (chrome) yet
  EXPECT_EQ(Decide(s).status, Status::Connecting);
  s.recovery = CallRecovery::Reattaching; // the group path is being recovered
  EXPECT_EQ(Decide(s).status, Status::Reconnecting);
  s.recovery = CallRecovery::HopLost; // attempts made, none in flight: still nothing flows
  EXPECT_EQ(Decide(s).status, Status::Reconnecting);
  EXPECT_FALSE(RecoveryInFlight(CallRecovery::HopLost)) << "path decisions see no recovery in flight";
  EXPECT_TRUE(RecoveryInFlight(CallRecovery::Reattaching));

  InCallSignals connecting; // the call is connecting before the engine runs
  connecting.media_active = false;
  connecting.media_status = CallMediaStatus::Connecting;
  connecting.take = LiveSessionPath::Take::None;
  EXPECT_EQ(Decide(connecting).status, Status::Connecting);

  InCallSignals reattaching; // a guest's hop reattach: the call is not live, whatever the seat says
  reattaching.media_active = true;
  reattaching.media_status = CallMediaStatus::Connecting;
  reattaching.take = LiveSessionPath::Take::Attach;
  reattaching.recovery = CallRecovery::Reattaching;
  reattaching.was_connected = true;
  EXPECT_FALSE(Decide(reattaching).media_connected);
}

CallScreen GroupScreen(Status status, bool media_connected, bool was_connected) {
  CallScreen screen;
  screen.kind = CallScreen::Kind::InCall;
  screen.call_id = "call:g";
  screen.group = true;
  screen.members.resize(3);
  screen.status = status;
  screen.media_connected = media_connected;
  screen.was_connected = was_connected;
  return screen;
}

TEST(CallScreenTest, AGroupKeepsItsParticipantCountWhileItSetsItselfUpAgain) {
  // Someone rejoined — the media path moves (setting up / waiting for the hop) and the count stayed hidden.
  EXPECT_TRUE(ShowsParticipantCount(GroupScreen(Status::Connected, true, true)));
  EXPECT_TRUE(ShowsParticipantCount(GroupScreen(Status::SettingUpGroup, false, true)));
  EXPECT_TRUE(ShowsParticipantCount(GroupScreen(Status::WaitingForMediaPath, false, true)));
  EXPECT_TRUE(ShowsParticipantCount(GroupScreen(Status::Connecting, false, true)));
}

TEST(CallScreenTest, TheCountGivesWayToWhatTheUserMustRead) {
  EXPECT_FALSE(ShowsParticipantCount(GroupScreen(Status::Activity, true, true)));
  EXPECT_FALSE(ShowsParticipantCount(GroupScreen(Status::Reconnecting, false, true)));
  EXPECT_FALSE(ShowsParticipantCount(GroupScreen(Status::CouldntConnect, false, true)));
  EXPECT_FALSE(ShowsParticipantCount(GroupScreen(Status::SettingUpGroup, false, false))) << "never live yet";
  CallScreen alone = GroupScreen(Status::Connected, true, true);
  alone.members.clear();
  EXPECT_FALSE(ShowsParticipantCount(alone));
  CallScreen one_to_one = GroupScreen(Status::Connected, true, true);
  one_to_one.group = false;
  EXPECT_FALSE(ShowsParticipantCount(one_to_one));
}

TEST(CallScreenTest, ACallThatHungUpByItselfBeforeConnectingIsReported) {
  const CallScreen stuck = GroupScreen(Status::WaitingForMediaPath, false, false);
  const CallScreen gone;
  EXPECT_TRUE(EndedWithoutConnecting(stuck, gone, false));
  EXPECT_TRUE(EndedWithoutConnecting(GroupScreen(Status::CouldntConnect, false, false), gone, false));
  EXPECT_FALSE(EndedWithoutConnecting(stuck, gone, true)) << "the others ended it";
  EXPECT_FALSE(EndedWithoutConnecting(GroupScreen(Status::Connected, true, true), gone, false)) << "it was live";
  EXPECT_FALSE(EndedWithoutConnecting(GroupScreen(Status::Calling, false, false), gone, false))
      << "unanswered, not stuck";
  EXPECT_FALSE(EndedWithoutConnecting(stuck, stuck, false)) << "still on screen";
  EXPECT_FALSE(EndedWithoutConnecting(CallScreen{}, gone, false));
}

TEST(CallScreenTest, ACallThatWasLiveIsNotLostForGoodWhileItsPathMoves) {
  for (const LiveSessionPath::Take moving :
       {LiveSessionPath::Take::Move, LiveSessionPath::Take::Attach, LiveSessionPath::Take::Waiting}) {
    InCallSignals s;
    s.was_connected = true;
    s.media_status = CallMediaStatus::Connecting; // a third person joined: the call moves onto a hop
    s.take = moving;
    EXPECT_NE(Decide(s).status, Status::Disconnected) << static_cast<int>(moving);
    EXPECT_NE(Decide(s).status, Status::CouldntConnect) << static_cast<int>(moving);
  }
}

// --- A live group call where nothing arrives from anyone ends after 30 s -------------------------

NoMediaSample LiveGroup(const int64_t now, const int64_t last_rx) {
  NoMediaSample sample;
  sample.call_id = "call:g";
  sample.group = true;
  sample.media_live = true;
  sample.others_joined = 2;
  sample.last_rx_ms = last_rx;
  sample.now_ms = now;
  return sample;
}

/** Steps once a second from `from` to `to` (inclusive); true as soon as a step says end. */
bool StepEverySecond(NoMediaWatch& watch, int64_t from, const int64_t to, NoMediaSample sample) {
  for (; from <= to; from += 1'000) {
    sample.now_ms = from;
    if (StepNoMediaWatch(watch, sample)) {
      return true;
    }
  }
  return false;
}

TEST(NoMediaWatchTest, NothingFromAnyoneForThirtySecondsEnds) {
  NoMediaWatch watch;
  EXPECT_FALSE(StepEverySecond(watch, 10'000, 39'000, LiveGroup(0, 5'000)));
  EXPECT_TRUE(StepNoMediaWatch(watch, LiveGroup(40'000, 5'000)));
}

TEST(NoMediaWatchTest, MutedPeersStillSendSoTheCallGoesOn) {
  NoMediaWatch watch;
  for (int64_t now = 10'000; now <= 120'000; now += 1'000) {
    EXPECT_FALSE(StepNoMediaWatch(watch, LiveGroup(now, now - 20))) << "silent frames keep arriving";
  }
}

TEST(NoMediaWatchTest, SomethingArrivingStartsTheCountOver) {
  NoMediaWatch watch;
  EXPECT_FALSE(StepEverySecond(watch, 10'000, 35'000, LiveGroup(0, 9'000)));
  EXPECT_FALSE(StepNoMediaWatch(watch, LiveGroup(36'000, 35'500)));
  EXPECT_FALSE(StepEverySecond(watch, 37'000, 66'000, LiveGroup(0, 35'500)));
  EXPECT_TRUE(StepNoMediaWatch(watch, LiveGroup(68'000, 35'500)));
}

TEST(NoMediaWatchTest, MovingOrReconnectingPausesTheCount) {
  NoMediaWatch watch;
  EXPECT_FALSE(StepEverySecond(watch, 10'000, 30'000, LiveGroup(0, 9'000)));
  NoMediaSample moving = LiveGroup(0, 9'000);
  moving.media_live = false;
  EXPECT_FALSE(StepEverySecond(watch, 31'000, 90'000, moving));
  EXPECT_FALSE(StepEverySecond(watch, 91'000, 120'000, LiveGroup(0, 9'000))) << "counted from 0 again";
  EXPECT_TRUE(StepNoMediaWatch(watch, LiveGroup(121'000, 9'000)));
}

TEST(NoMediaWatchTest, TheAppAsleepDoesNotCount) {
  NoMediaWatch watch;
  EXPECT_FALSE(StepEverySecond(watch, 10'000, 20'000, LiveGroup(0, 9'000)));
  // Backgrounded for 40 s: no refresh ran. Back in front, the count starts from 0.
  EXPECT_FALSE(StepNoMediaWatch(watch, LiveGroup(60'000, 9'000)));
  EXPECT_FALSE(StepEverySecond(watch, 61'000, 89'000, LiveGroup(0, 9'000)));
  EXPECT_TRUE(StepNoMediaWatch(watch, LiveGroup(91'000, 9'000)));
}

TEST(NoMediaWatchTest, OnlyAGroupCallWithOthersInItCounts) {
  NoMediaWatch watch;
  NoMediaSample one_to_one = LiveGroup(0, 9'000);
  one_to_one.group = false;
  EXPECT_FALSE(StepEverySecond(watch, 10'000, 100'000, one_to_one));
  NoMediaSample alone = LiveGroup(0, 9'000);
  alone.others_joined = 0; // waiting alone: V053's own wait applies
  EXPECT_FALSE(StepEverySecond(watch, 101'000, 200'000, alone));
}

TEST(NoMediaWatchTest, AnotherCallStartsAFreshCount) {
  NoMediaWatch watch;
  EXPECT_FALSE(StepEverySecond(watch, 10'000, 35'000, LiveGroup(0, 9'000)));
  NoMediaSample other = LiveGroup(36'000, 9'000);
  other.call_id = "call:h";
  EXPECT_FALSE(StepEverySecond(watch, 36'000, 65'000, other));
  other.now_ms = 66'000;
  EXPECT_TRUE(StepNoMediaWatch(watch, other));
}

TEST(NoMediaWatchTest, OnTheHopEachParticipantsWatchDecidesInstead) {
  // V067: on the hop each participant is watched on their own and the last one going quiet leaves this device alone
  // (the 2 min wait), so the call-wide count never ends the call there.
  NoMediaWatch watch;
  NoMediaSample on_hop = LiveGroup(0, 9'000);
  on_hop.participants_watched = true;
  EXPECT_FALSE(StepEverySecond(watch, 10'000, 200'000, on_hop));
}

// --- V067: who lost connection ----------------------------------------------------------------------

CallScreen InCallWith(std::vector<CallScreen::Member> members) {
  CallScreen s;
  s.kind = CallScreen::Kind::InCall;
  s.call_id = "call:g";
  s.group = true;
  s.members = std::move(members);
  return s;
}

CallScreen::Member Person(const std::string& identity, const bool reconnecting = false, const bool local = false) {
  CallScreen::Member m;
  m.identity = identity;
  m.reconnecting = reconnecting;
  m.is_local = local;
  return m;
}

TEST(LostConnectionTest, SomeoneReconnectingWhoIsGoneLostConnection) {
  const CallScreen before =
      InCallWith({Person("account:me", false, true), Person("account:bob", true), Person("account:carol")});
  const CallScreen after = InCallWith({Person("account:me", false, true), Person("account:carol")});
  EXPECT_EQ(LostConnection(before, after), std::vector<std::string>{"account:bob"});
}

// MC004: someone this device could not hear (kept in the call) whom the key's coordinator then took out lost
// connection too; the screen says it from `hearing` alone.
TEST(LostConnectionTest, SomeoneWeCouldNotHearWhoIsGoneLostConnection) {
  CallScreen::Member bob = Person("account:bob");
  bob.hearing = LiveHearing::CantHear;
  const CallScreen before = InCallWith({Person("account:me", false, true), bob});
  const CallScreen after = InCallWith({Person("account:me", false, true)});
  EXPECT_EQ(LostConnection(before, after), std::vector<std::string>{"account:bob"});
}

TEST(LostConnectionTest, SomeoneLeavingWhileLiveJustLeft) {
  const CallScreen before = InCallWith({Person("account:me", false, true), Person("account:bob")});
  const CallScreen after = InCallWith({Person("account:me", false, true)});
  EXPECT_TRUE(LostConnection(before, after).empty());
}

TEST(LostConnectionTest, StillReconnectingOrBackIsNotLost) {
  const CallScreen before = InCallWith({Person("account:me", false, true), Person("account:bob", true)});
  EXPECT_TRUE(LostConnection(before, before).empty());
  EXPECT_TRUE(LostConnection(before, InCallWith({Person("account:me", false, true), Person("account:bob")})).empty());
}

TEST(LostConnectionTest, OurCallEndingOrAnotherCallSaysNothing) {
  const CallScreen before = InCallWith({Person("account:me", false, true), Person("account:bob", true)});
  EXPECT_TRUE(LostConnection(before, CallScreen{}).empty()) << "our part is over: its own notice says why";
  CallScreen other = InCallWith({Person("account:me", false, true)});
  other.call_id = "call:h";
  EXPECT_TRUE(LostConnection(before, other).empty());
}

// --- V053: waiting alone in a group call ------------------------------------------------------------

CallScreen WaitingAlone(const int64_t until) {
  CallScreen s;
  s.kind = CallScreen::Kind::InCall;
  s.call_id = "call:g";
  s.group = true;
  s.media_connected = true;
  s.members = {{"me", true}};
  s.status = Status::WaitingForOthers;
  s.alone_until_ms = until;
  return s;
}

TEST(WaitingAloneTest, TheWaitLineIsNotHiddenByTheParticipantCount) {
  EXPECT_FALSE(ShowsParticipantCount(WaitingAlone(120'000)));
}

TEST(WaitingAloneTest, TheCallGoingAwayAtTheEndOfTheWaitIsToldOnce) {
  const CallScreen gone;
  EXPECT_TRUE(EndedAlone(WaitingAlone(120'000), gone, 120'400));
  EXPECT_FALSE(EndedAlone(WaitingAlone(120'000), gone, 60'000)) << "the user's own End, early";
  EXPECT_FALSE(EndedAlone(WaitingAlone(120'000), WaitingAlone(120'000), 121'000)) << "still in it";
  CallScreen live = WaitingAlone(0);
  live.status = Status::Connected;
  EXPECT_FALSE(EndedAlone(live, gone, 200'000)) << "was not waiting";
}

TEST(CameraFlipTest, ShownOnlyOnPhonesWithTheCameraOn) {
  EXPECT_TRUE(ShowsCameraFlip(/*mobile=*/true, /*show_camera=*/true, /*camera_on=*/true));
  EXPECT_FALSE(ShowsCameraFlip(/*mobile=*/false, true, true)) << "desktop never flips";
  EXPECT_FALSE(ShowsCameraFlip(true, true, /*camera_on=*/false)) << "nothing to flip while the camera is off";
  EXPECT_FALSE(ShowsCameraFlip(true, /*show_camera=*/false, true)) << "no flip without the camera button";
}

// Path pressure (live jitter state) crossed its limit while the camera was on and sending; the camera button and with
// it the flip button vanished. The controls follow the camera, not the verdict.
TEST(CameraFlipTest, CameraAndFlipStayWhileTheCameraIsOnWhenThePathStopsAllowingVideo) {
  const bool encoder = true;
  // Connected, path allows video, camera on: both shown.
  bool show_camera = ShowsCameraButton(encoder, /*path_allows_video=*/true, /*camera_on=*/true);
  EXPECT_TRUE(show_camera);
  EXPECT_TRUE(ShowsCameraFlip(/*mobile=*/true, show_camera, /*camera_on=*/true));
  // Pressure crosses the limit: path no longer allows video, camera still on.
  show_camera = ShowsCameraButton(encoder, /*path_allows_video=*/false, /*camera_on=*/true);
  EXPECT_TRUE(show_camera) << "the off switch must stay while the camera is on";
  EXPECT_TRUE(ShowsCameraFlip(true, show_camera, true));
  // Camera off on a path that disallows video: the button is withdrawn (nothing to start).
  EXPECT_FALSE(ShowsCameraButton(encoder, false, /*camera_on=*/false));
  EXPECT_TRUE(ShowsCameraButton(encoder, true, false));
  EXPECT_FALSE(ShowsCameraButton(/*encoder_available=*/false, true, true)) << "no encoder, no camera button";
}

// Kenneth 2026-11-04: a group call he started rang everyone with no clear way to cancel it.
TEST(CancelCallTest, ShownWhileAnOutgoingCallStillRings) {
  CallScreen screen;
  screen.kind = CallScreen::Kind::InCall;
  screen.status = Status::Calling;
  EXPECT_TRUE(ShowsCancelCall(screen));
  screen.group = true;
  EXPECT_TRUE(ShowsCancelCall(screen)) << "a group call ringing its members too";
}

TEST(CancelCallTest, GoneOnceTheCallMovesOnOrForOtherScreens) {
  CallScreen screen;
  screen.kind = CallScreen::Kind::InCall;
  screen.status = Status::Connecting;
  EXPECT_FALSE(ShowsCancelCall(screen)) << "someone answered: the End button ends it";
  screen.status = Status::Connected;
  EXPECT_FALSE(ShowsCancelCall(screen));
  screen.status = Status::Calling;
  screen.was_connected = true;
  EXPECT_FALSE(ShowsCancelCall(screen)) << "a call that was live is not cancelled";
  CallScreen ringing;
  ringing.kind = CallScreen::Kind::Ringing;
  EXPECT_FALSE(ShowsCancelCall(ringing)) << "an incoming ring has Decline";
  EXPECT_FALSE(ShowsCancelCall(CallScreen{})) << "no call";
}

// "Make a group…" — a call with no group behind it (it started 1:1 and grew), three or more in it.
TEST(CallScreenTest, MakeAGroupIsOfferedOnAGrownCallOfThreeOrMore) {
  EXPECT_FALSE(OffersMakeGroup(/*tied_to_group=*/false, 2)) << "a 1:1 call: the direct chat is the place";
  EXPECT_TRUE(OffersMakeGroup(false, 3));
  EXPECT_TRUE(OffersMakeGroup(false, 7));
  EXPECT_FALSE(OffersMakeGroup(/*tied_to_group=*/true, 3)) << "a group's call already has its group";
  EXPECT_FALSE(OffersMakeGroup(false, 0));
}

// The banner shows the oldest invite made in this call that was not put off; Not now hides only that one.
TEST(CallScreenTest, TheGroupBannerShowsTheFirstInviteNotPutOff) {
  const CallGroupInvite first{.invite_id = "n1", .group_title = "Ann, Bo, Cy", .maker_identity = "account:ann"};
  const CallGroupInvite second{.invite_id = "n2", .group_title = "Weekend", .maker_identity = "account:bo"};
  EXPECT_FALSE(PickGroupInviteBanner({}, {})) << "no invite: no banner";
  EXPECT_EQ(PickGroupInviteBanner({first, second}, {}), first);
  EXPECT_EQ(PickGroupInviteBanner({first, second}, {"n1"}), second) << "Not now on the first";
  EXPECT_FALSE(PickGroupInviteBanner({first, second}, {"n1", "n2"}));
  EXPECT_FALSE(PickGroupInviteBanner({CallGroupInvite{}}, {})) << "an invite with no id is nothing to answer";
}

} // namespace
} // namespace pp::calls
