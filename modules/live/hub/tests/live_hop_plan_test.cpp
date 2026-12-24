#include "live/hub/LiveHopPlan.h"

#include <gtest/gtest.h>
#include "live/types/Names.h"

namespace pp::live {
namespace {

TEST(LiveHopPlanTest, EmptyRemotesIsWide) {
  EXPECT_EQ(InferHopScope({"/ip4/10.0.0.1/tcp/1/p2p/local"}, {}), LiveHopScope::Wide);
}

TEST(LiveHopPlanTest, MissingRemoteMasIsWide) {
  std::unordered_map<std::string, std::vector<std::string>> remotes;
  remotes["account:B"] = {};
  EXPECT_EQ(InferHopScope({"/ip4/10.0.0.1/tcp/1/p2p/local"}, remotes), LiveHopScope::Wide);
}

TEST(LiveHopPlanTest, SameSlash24IsLink) {
  std::unordered_map<std::string, std::vector<std::string>> remotes;
  remotes["account:B"] = {"/ip4/10.0.0.2/tcp/1/p2p/b"};
  remotes["account:C"] = {"/ip4/10.0.0.3/udp/4001/adp/2/p2p/c"};
  EXPECT_EQ(InferHopScope({"/ip4/10.0.0.1/tcp/18517/p2p/local"}, remotes), LiveHopScope::Link);
}

TEST(LiveHopPlanTest, MixedPrivatePublicIsWide) {
  std::unordered_map<std::string, std::vector<std::string>> remotes;
  remotes["account:B"] = {"/ip4/10.0.0.2/tcp/1/p2p/b"};
  remotes["account:C"] = {"/ip4/54.1.2.3/tcp/443/p2p/c"};
  EXPECT_EQ(InferHopScope({"/ip4/10.0.0.1/tcp/1/p2p/local"}, remotes), LiveHopScope::Wide);
}

TEST(LiveHopPlanTest, AllPrivateDifferentSubnetIsSite) {
  std::unordered_map<std::string, std::vector<std::string>> remotes;
  remotes["account:B"] = {"/ip4/192.168.1.2/tcp/1/p2p/b"};
  EXPECT_EQ(InferHopScope({"/ip4/10.0.0.1/tcp/1/p2p/local"}, remotes), LiveHopScope::Site);
}

TEST(LiveHopPlanTest, SelectLinkPrefersLocalOnlyWhenLanConfirmed) {
  std::vector<mesh::MeshHopCandidate> ranked;
  mesh::MeshHopCandidate seed;
  seed.peer_id = "seed";
  seed.multiaddr = "/ip4/1.2.3.4/tcp/443/p2p/seed";
  seed.affinity = mesh::MeshHopAffinity::OrgSeed;
  seed.dialable = true;
  ranked.push_back(seed);

  auto no_lan = SelectMediaHop(ranked, LiveHopScope::Link, "local", true, "/ip4/10.0.0.1/tcp/1/p2p/local", false);
  ASSERT_FALSE(no_lan.empty());
  EXPECT_EQ(no_lan.front().peer_id, "seed");

  auto with_lan =
      SelectMediaHop(std::move(ranked), LiveHopScope::Link, "local", true, "/ip4/10.0.0.1/tcp/1/p2p/local", true);
  ASSERT_FALSE(with_lan.empty());
  EXPECT_EQ(with_lan.front().peer_id, "local");
}

TEST(LiveHopPlanTest, SelectSiteNeverPreferLocal) {
  EXPECT_FALSE(PreferLocalAllowedForScope(LiveHopScope::Site, true, "/ip4/10.0.0.1/tcp/1/p2p/local", true));
  std::vector<mesh::MeshHopCandidate> ranked;
  mesh::MeshHopCandidate seed;
  seed.peer_id = "seed";
  seed.multiaddr = "/ip4/54.1.2.3/tcp/443/p2p/seed";
  seed.affinity = mesh::MeshHopAffinity::OrgSeed;
  seed.dialable = true;
  ranked.push_back(seed);
  auto out =
      SelectMediaHop(std::move(ranked), LiveHopScope::Site, "local", true, "/ip4/10.0.0.1/tcp/1/p2p/local", true);
  ASSERT_FALSE(out.empty());
  EXPECT_EQ(out.front().peer_id, "seed");
}

TEST(LiveHopPlanTest, SelectWidePromotesPublicSeedNotPrivateLocal) {
  std::vector<mesh::MeshHopCandidate> ranked;
  mesh::MeshHopCandidate contact;
  contact.peer_id = "contact";
  contact.multiaddr = "/ip4/10.0.0.9/tcp/1/p2p/contact";
  contact.affinity = mesh::MeshHopAffinity::Contact;
  contact.dialable = true;
  ranked.push_back(contact);
  mesh::MeshHopCandidate seed;
  seed.peer_id = "seed";
  seed.multiaddr = "/ip4/54.1.2.3/tcp/443/p2p/seed";
  seed.affinity = mesh::MeshHopAffinity::OrgSeed;
  seed.dialable = true;
  ranked.push_back(seed);

  auto out = SelectMediaHop(std::move(ranked), LiveHopScope::Wide, "local", true, "/ip4/10.0.0.1/tcp/1/p2p/local");
  ASSERT_FALSE(out.empty());
  EXPECT_EQ(out.front().peer_id, "seed");
  for (const auto& hop : out) {
    EXPECT_NE(hop.peer_id, "local");
  }
}

TEST(LiveHopPlanTest, SelectWideAllowsPublicPreferLocal) {
  std::vector<mesh::MeshHopCandidate> ranked;
  mesh::MeshHopCandidate seed;
  seed.peer_id = "seed";
  seed.multiaddr = "/ip4/1.2.3.4/tcp/443/p2p/seed";
  seed.affinity = mesh::MeshHopAffinity::OrgSeed;
  seed.dialable = true;
  ranked.push_back(seed);

  auto out = SelectMediaHop(std::move(ranked), LiveHopScope::Wide, "local", true, "/ip4/54.9.8.7/tcp/443/p2p/local");
  ASSERT_FALSE(out.empty());
  EXPECT_EQ(out.front().peer_id, "local");
  EXPECT_FALSE(PreferLocalAllowedForScope(LiveHopScope::Wide, true, "/ip4/10.0.0.1/tcp/1/p2p/local"));
  EXPECT_TRUE(PreferLocalAllowedForScope(LiveHopScope::Wide, true, "/ip4/54.9.8.7/tcp/443/p2p/local"));
}

TEST(LiveHopPlanTest, GuestMayDialPrivateHopRejectsWhenLocalHasPublic) {
  EXPECT_FALSE(GuestMayDialPrivateHopMa("/ip4/192.168.1.132/udp/1/p2p/hop",
                                        {"/ip4/10.0.0.1/tcp/1/p2p/local", "/ip4/54.1.2.3/tcp/443/p2p/local"}));
  EXPECT_TRUE(GuestMayDialPrivateHopMa("/ip4/10.0.0.5/tcp/1/p2p/hop", {"/ip4/10.0.0.1/tcp/1/p2p/local"}));
  EXPECT_FALSE(GuestMayDialPrivateHopMa("/ip4/192.168.1.132/udp/1/p2p/hop", {"/ip4/10.0.0.1/tcp/1/p2p/local"}));
}

TEST(LiveHopPlanTest, LocalAdvertiseHasPublicTreatsGlobalIpv6) {
  EXPECT_TRUE(LocalAdvertiseHasPublicIpv4({"/ip6/2001:db8::1/udp/19001/adp/2/p2p/local"}));
  EXPECT_FALSE(LocalAdvertiseHasPublicIpv4({"/ip6/fe80::1/udp/19001/adp/2/p2p/local"}));
  EXPECT_FALSE(
      GuestMayDialPrivateHopMa("/ip4/192.168.1.132/udp/1/p2p/hop", {"/ip6/2001:db8::1/udp/19001/adp/2/p2p/local"}));
  EXPECT_TRUE(PreferLocalAllowedForScope(LiveHopScope::Wide, true, "/ip6/2001:db8::1/udp/19001/adp/2/p2p/local"));
  // Link-local / loopback /ip6 must not count as publicly dialable PreferLocal.
  EXPECT_FALSE(PreferLocalAllowedForScope(LiveHopScope::Wide, true, "/ip6/fe80::1/udp/19001/adp/2/p2p/local"));
  EXPECT_FALSE(PreferLocalAllowedForScope(LiveHopScope::Wide, true, "/ip6/::1/udp/19001/adp/2/p2p/local"));
  EXPECT_FALSE(PreferLocalAllowedForScope(LiveHopScope::Link, true, "/ip6/fe80::1/udp/19001/adp/2/p2p/local", true));
}

// --- V050 gt4: the hop a group forms on at the third join ---------------------------------------

LiveHopReport Report(std::optional<bool> planned_ok, std::vector<std::string> reachable,
                     std::vector<std::string> unreachable = {}) {
  LiveHopReport r;
  r.planned_hop_ok = planned_ok;
  r.reachable_hops = std::move(reachable);
  r.unreachable_hops = std::move(unreachable);
  return r;
}

TEST(GroupHopAtJoinTest, KeepsThePlannedHopUnlessSomeoneCannotReachIt) {
  GroupHopJoinInput in;
  in.planned_hop = "P";
  in.ranked_hops = {"X", "P", "Y"};
  in.reports["b"] = Report(true, {"P", "X"});
  in.reports["c"] = Report(std::nullopt, {}); // probe not finished
  const auto out = DecideGroupHopAtJoin(in);
  EXPECT_EQ(out.action, GroupHopAtJoin::UsePlanned);
  EXPECT_EQ(out.hop, "P");
}

TEST(GroupHopAtJoinTest, OneAdjustmentToTheFirstRankedHopEveryReporterReached) {
  GroupHopJoinInput in;
  in.planned_hop = "P";
  in.ranked_hops = {"P", "X", "Y"};
  in.reports["b"] = Report(true, {"P", "Y", "X"});
  in.reports["c"] = Report(false, {"Y"}); // cannot reach P; reached only Y
  const auto out = DecideGroupHopAtJoin(in);
  EXPECT_EQ(out.action, GroupHopAtJoin::UseAlternative);
  EXPECT_EQ(out.hop, "Y") << "X is ranked higher but C never reached it";
}

TEST(GroupHopAtJoinTest, ReportersWithoutAListDoNotConstrainTheAlternative) {
  GroupHopJoinInput in;
  in.planned_hop = "P";
  in.ranked_hops = {"X"};
  in.reports["b"] = Report(std::nullopt, {});
  in.reports["c"] = Report(false, {"X"});
  const auto out = DecideGroupHopAtJoin(in);
  EXPECT_EQ(out.action, GroupHopAtJoin::UseAlternative);
  EXPECT_EQ(out.hop, "X");
}

TEST(GroupHopAtJoinTest, NoSharedHopRefusesTheJoiner) {
  GroupHopJoinInput in;
  in.planned_hop = "P";
  in.ranked_hops = {"P", "X"};
  in.reports["b"] = Report(true, {"P"}, {"X"}); // b tried X and failed
  in.reports["c"] = Report(false, {"X"}, {"P"});
  EXPECT_EQ(DecideGroupHopAtJoin(in).action, GroupHopAtJoin::RefuseJoiner);

  in.reports["b"] = Report(true, {"P"});
  in.reports["c"] = Report(false, {}, {"P", "X"}); // c tried both and reached neither
  EXPECT_EQ(DecideGroupHopAtJoin(in).action, GroupHopAtJoin::RefuseJoiner);
}

// Someone answers when only the planned hop's refusal is back: what else they reach is unknown, and nobody is refused
// for it. The group forms on a hop nobody ruled out; one they did reach comes before it.
TEST(GroupHopAtJoinTest, AnAnswerBeforeTheOtherProbesRefusesNobody) {
  GroupHopJoinInput in;
  in.planned_hop = "P";
  in.ranked_hops = {"P", "X", "Y"};
  in.dialable_hops = {"P", "X", "Y"};
  in.reports["b"] = Report(false, {}, {"P"}); // accepted with X and Y still being probed
  in.reports["c"] = Report(false, {"X", "Y"}, {"P"});
  auto out = DecideGroupHopAtJoin(in);
  EXPECT_EQ(out.action, GroupHopAtJoin::UseAlternative);
  EXPECT_EQ(out.hop, "X");

  in.reports["b"] = Report(false, {"Y"}, {"P"});
  out = DecideGroupHopAtJoin(in);
  EXPECT_EQ(out.action, GroupHopAtJoin::UseAlternative);
  EXPECT_EQ(out.hop, "Y") << "reached by both, though ranked after X";

  in.reports["b"] = Report(false, {}, {"P"});
  in.reports["c"] = Report(false, {"Y"}, {"P", "X"});
  out = DecideGroupHopAtJoin(in);
  EXPECT_EQ(out.action, GroupHopAtJoin::UseAlternative);
  EXPECT_EQ(out.hop, "Y") << "c ruled X out";

  in.reports["c"] = Report(false, {}, {"P", "X", "Y"});
  EXPECT_EQ(DecideGroupHopAtJoin(in).action, GroupHopAtJoin::RefuseJoiner) << "nothing left";
}

// Of the hops nobody ruled out, one that others reached is likelier a relay for everyone than the ranking's first; one
// that nobody reached counts only when this device can dial it.
TEST(GroupHopAtJoinTest, AnUnknownHopNeedsSomethingInItsFavour) {
  GroupHopJoinInput in;
  in.planned_hop = "P";
  in.ranked_hops = {"P", "phone", "X", "Y"};
  in.reports["b"] = Report(false, {}, {"P"});
  EXPECT_EQ(DecideGroupHopAtJoin(in).action, GroupHopAtJoin::RefuseJoiner) << "nobody reached or can dial any";

  in.dialable_hops = {"X", "Y"};
  EXPECT_EQ(DecideGroupHopAtJoin(in).hop, "X") << "the first this device can dial";

  in.reports["c"] = Report(true, {"P", "Y"});
  const auto out = DecideGroupHopAtJoin(in);
  EXPECT_EQ(out.action, GroupHopAtJoin::UseAlternative);
  EXPECT_EQ(out.hop, "Y") << "c reached it";
}

TEST(GroupHopAtJoinTest, ALaterMoveSkipsOnlyWhatAMemberRuledOut) {
  std::map<std::string, LiveHopReport> members;
  members["b"] = Report(false, {}, {"P"}); // accepted before its other probes finished
  EXPECT_TRUE(NobodyReportedUnreachable("X", members));
  EXPECT_FALSE(NobodyReportedUnreachable("P", members));
  EXPECT_FALSE(ReachedByWhoRefusedThePlan("X", members));
}

// An invitee may accept before its probes finish: a hop it has not reported either way is
// unknown and must not rule the alternative out (hard lab: B accepted at once, C 8 s later).
TEST(GroupHopAtJoinTest, AHopStillBeingProbedExcludesNothing) {
  GroupHopJoinInput in;
  in.planned_hop = "P";
  in.ranked_hops = {"P", "X"};
  in.reports["b"] = Report(true, {"P"});         // X still probing when b accepted
  in.reports["c"] = Report(false, {"X"}, {"P"}); // c cannot reach P, reached X
  const auto out = DecideGroupHopAtJoin(in);
  EXPECT_EQ(out.action, GroupHopAtJoin::UseAlternative);
  EXPECT_EQ(out.hop, "X");
}

TEST(GroupHopAtJoinTest, NoPlanMeansTheUsualPick) {
  GroupHopJoinInput in;
  in.reports["c"] = Report(false, {});
  const auto out = DecideGroupHopAtJoin(in);
  EXPECT_EQ(out.action, GroupHopAtJoin::UsePlanned);
  EXPECT_TRUE(out.hop.empty());
}

} // namespace
} // namespace pp::live

namespace pp::live {
namespace {

std::vector<mesh::MeshHopCandidate> Hops(std::initializer_list<const char*> ids) {
  std::vector<mesh::MeshHopCandidate> out;
  for (const char* id : ids) {
    mesh::MeshHopCandidate c;
    c.peer_id = id;
    out.push_back(c);
  }
  return out;
}

std::vector<std::string> Ids(const std::vector<mesh::MeshHopCandidate>& hops) {
  std::vector<std::string> out;
  for (const auto& h : hops) {
    out.push_back(h.peer_id);
  }
  return out;
}

TEST(CallHopOrderTest, NamedAndPlannedHopsGoFirst) {
  EXPECT_EQ(Ids(PreferNamedHopFirst(Hops({"a", "b", "c"}), "c")), (std::vector<std::string>{"c", "a", "b"}));
  EXPECT_EQ(Ids(PreferNamedHopFirst(Hops({"a", "b"}), "z")), (std::vector<std::string>{"a", "b"})) << "not listed";
  EXPECT_EQ(Ids(PreferNamedHopFirst(Hops({"a", "b"}), "")), (std::vector<std::string>{"a", "b"}));

  LivePlannedHop planned;
  planned.peer_id = "p";
  EXPECT_EQ(Ids(PlannedHopFirst(Hops({"a"}), planned)), (std::vector<std::string>{"a"})) << "unlisted, no address";
  planned.multiaddr = "/ip4/203.0.113.1/tcp/1";
  auto ranked = PlannedHopFirst(Hops({"a"}), planned);
  EXPECT_EQ(Ids(ranked), (std::vector<std::string>{"p", "a"})) << "invitees were told about it";
  EXPECT_TRUE(ranked.front().dialable);
  EXPECT_EQ(Ids(PlannedHopFirst(Hops({"a", "p"}), planned)), (std::vector<std::string>{"p", "a"}));
}

} // namespace
} // namespace pp::live

namespace pp::live {
namespace {

TEST(CallHopReportTest, WhatAnInviteeReports) {
  const std::map<std::string, std::optional<bool>> probes{
      {"hop:a", true}, {"hop:b", false}, {"hop:planned", std::nullopt}};
  LiveHopReport report = BuildHopReport(probes, "hop:planned");
  EXPECT_EQ(report.reachable_hops, std::vector<std::string>{"hop:a"});
  EXPECT_EQ(report.unreachable_hops, std::vector<std::string>{"hop:b"});
  EXPECT_FALSE(report.planned_hop_ok) << "its quote is still in flight";
  report = BuildHopReport(probes, "hop:b");
  EXPECT_EQ(report.planned_hop_ok, std::optional<bool>(false));
}

// A group call's SFU hop is a durable relay when one is usable; a contact's node is the fallback.
TEST(LiveHopPlanTest, DurableRelaysComeBeforeContactsNodes) {
  auto hop = [](const std::string& id, mesh::MeshHopAffinity affinity) {
    mesh::MeshHopCandidate c;
    c.peer_id = id;
    c.affinity = affinity;
    return c;
  };
  const auto ranked = DurableRelaysFirst(
      {hop("friend-lan", mesh::MeshHopAffinity::Contact), hop("dir", mesh::MeshHopAffinity::DirectoryNode),
       hop("friend", mesh::MeshHopAffinity::Contact), hop("seed", mesh::MeshHopAffinity::OrgSeed)});
  std::vector<std::string> ids;
  for (const auto& c : ranked) {
    ids.push_back(c.peer_id);
  }
  EXPECT_EQ(ids, (std::vector<std::string>{"dir", "seed", "friend-lan", "friend"})) << "each part keeps its order";
}

} // namespace
} // namespace pp::live
