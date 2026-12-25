// The media hop ranking: which relays suit a call, and in which order (escalation, scopes, capacity and affinity, the
// load a hop said, ourselves left out).
#include "live/hub/LiveMediaHopRank.h"

#include "mesh/types/MeshHopTypes.h"
#include "mesh/types/RelayScope.h"

#include <gtest/gtest.h>

#include <string>
#include "live/types/Names.h"

namespace pp::live {
namespace {

TEST(LiveMediaHopRankTest, EscalatingPrefersSameSubnetContactBeforeSeed) {
  mesh::MeshHopCandidate lan_friend;
  lan_friend.peer_id = "friend";
  lan_friend.multiaddr = "/ip4/192.168.1.50/tcp/18517/p2p/friend";
  lan_friend.affinity = mesh::MeshHopAffinity::Contact;
  lan_friend.residual_capacity = 0.5;

  mesh::MeshHopCandidate seed_hop;
  seed_hop.peer_id = "seed";
  seed_hop.multiaddr = "/ip4/1.2.3.4/tcp/443/p2p/seed";
  seed_hop.affinity = mesh::MeshHopAffinity::OrgSeed;
  seed_hop.residual_capacity = 1.0;

  const std::string listen = "/ip4/192.168.1.10/tcp/18517";
  auto ranked = RankMediaHopsEscalating({seed_hop, lan_friend}, true, listen);
  ASSERT_EQ(ranked.size(), 2u);
  EXPECT_EQ(ranked[0].peer_id, "friend");
  EXPECT_EQ(ranked[1].peer_id, "seed");
}

TEST(LiveMediaHopRankTest, CandidateRelayScopesLinkOnSameSubnet) {
  mesh::MeshHopCandidate c;
  c.affinity = mesh::MeshHopAffinity::Contact;
  c.multiaddr = "/ip4/10.0.0.5/tcp/1/p2p/x";
  const auto scopes = CandidateRelayScopes(c, "/ip4/10.0.0.1/tcp/18517");
  EXPECT_TRUE(mesh::RelayScopeMaskHas(scopes, mesh::RelayScope::Link));
  EXPECT_TRUE(mesh::RelayScopeMaskHas(scopes, mesh::RelayScope::Site));
  EXPECT_TRUE(mesh::RelayScopeMaskHas(scopes, mesh::RelayScope::Social));
}

// A hop found through the DHT is a stranger: Public, so only consumers that take Public hops get it
// (it used to have no scope at all, and ranking dropped it everywhere).
TEST(LiveMediaHopRankTest, DhtHopsArePublic) {
  mesh::MeshHopCandidate c;
  c.peer_id = "dht-node";
  c.affinity = mesh::MeshHopAffinity::DhtDiscovered;
  c.dialable = true;
  c.residual_capacity = 1.0;
  EXPECT_EQ(CandidateRelayScopes(c, ""), static_cast<mesh::RelayScopeMask>(mesh::RelayScope::Public));
  EXPECT_TRUE(RankMediaHopsEscalating({c}, true, "").empty()) << "short-term consumers take no Public hops";
  const auto with_public = RankMediaHopsEscalating(
      {c}, true, "", mesh::kRelayScopeShortTerm | static_cast<mesh::RelayScopeMask>(mesh::RelayScope::Public));
  ASSERT_EQ(with_public.size(), 1u);
  EXPECT_EQ(with_public.front().peer_id, "dht-node");
}

TEST(LiveMediaHopRankTest, MediaRankSkipsFailedAndPrefersCapacityPlusAffinity) {
  mesh::MeshHopCandidate friend_hop;
  friend_hop.peer_id = "friend";
  friend_hop.affinity = mesh::MeshHopAffinity::Contact;
  friend_hop.residual_capacity = 0.4;

  mesh::MeshHopCandidate seed_hop;
  seed_hop.peer_id = "seed";
  seed_hop.affinity = mesh::MeshHopAffinity::OrgSeed;
  seed_hop.residual_capacity = 0.9;

  mesh::MeshHopCandidate failed;
  failed.peer_id = "bad";
  failed.affinity = mesh::MeshHopAffinity::Contact;
  failed.recently_failed = true;
  failed.residual_capacity = 1.0;

  mesh::MeshHopCandidate stranger;
  stranger.peer_id = "pub";
  stranger.affinity = mesh::MeshHopAffinity::Other;
  stranger.residual_capacity = 1.0;

  auto ranked = RankMediaHops({failed, stranger, friend_hop, seed_hop}, true);
  ASSERT_EQ(ranked.size(), 2u);
  // Seed has more residual capacity; affinity bonus should still keep friend competitive,
  // but 0.9*100+10+5=105 vs 0.4*100+25+5=70 → seed first.
  EXPECT_EQ(ranked[0].peer_id, "seed");
  EXPECT_EQ(ranked[1].peer_id, "friend");
}

TEST(LiveMediaHopRankTest, MediaRankPreferContactsOffPutsSeedsFirst) {
  mesh::MeshHopCandidate friend_hop;
  friend_hop.peer_id = "friend";
  friend_hop.affinity = mesh::MeshHopAffinity::Contact;
  friend_hop.residual_capacity = 1.0;

  mesh::MeshHopCandidate seed_hop;
  seed_hop.peer_id = "seed";
  seed_hop.affinity = mesh::MeshHopAffinity::OrgSeed;
  seed_hop.residual_capacity = 1.0;

  auto ranked = RankMediaHops({friend_hop, seed_hop}, false);
  ASSERT_EQ(ranked.size(), 2u);
  EXPECT_EQ(ranked[0].peer_id, "seed");
  EXPECT_EQ(ranked[1].peer_id, "friend");
}

TEST(LiveMediaHopRankTest, ExcludeSelfHopDropsLocalPeerId) {
  mesh::MeshHopCandidate self_hop;
  self_hop.peer_id = "12D3KooWSelf";
  self_hop.affinity = mesh::MeshHopAffinity::Contact;
  mesh::MeshHopCandidate other;
  other.peer_id = "12D3KooWOther";
  other.affinity = mesh::MeshHopAffinity::OrgSeed;

  auto filtered = ExcludeSelfHop({self_hop, other}, "12D3KooWSelf");
  ASSERT_EQ(filtered.size(), 1u);
  EXPECT_EQ(filtered[0].peer_id, "12D3KooWOther");

  EXPECT_EQ(ExcludeSelfHop({self_hop, other}, "").size(), 2u);
}

// A hop's group-call level is its residual capacity — open ahead of busy, full / draining dropped.
TEST(LiveMediaHopRankTest, AHopsSaidLoadRanksItOrDropsIt) {
  EXPECT_DOUBLE_EQ(ResidualCapacityForLoad(mesh::ServiceLoad::Open), 1.0);
  EXPECT_LT(ResidualCapacityForLoad(mesh::ServiceLoad::Unknown), 1.0);
  EXPECT_GT(ResidualCapacityForLoad(mesh::ServiceLoad::Unknown), ResidualCapacityForLoad(mesh::ServiceLoad::Busy));
  const auto seed = [](const std::string& id, const mesh::ServiceLoad load) {
    mesh::MeshHopCandidate c;
    c.peer_id = id;
    c.multiaddr = "/ip4/1.2.3.4/tcp/443/p2p/" + id;
    c.affinity = mesh::MeshHopAffinity::OrgSeed;
    c.dialable = true;
    c.residual_capacity = ResidualCapacityForLoad(load);
    return c;
  };
  auto ranked = RankMediaHops({seed("busy", mesh::ServiceLoad::Busy), seed("full", mesh::ServiceLoad::Full),
                               seed("draining", mesh::ServiceLoad::Draining), seed("open", mesh::ServiceLoad::Open)},
                              true);
  ASSERT_EQ(ranked.size(), 2u) << "full and draining dropped";
  EXPECT_EQ(ranked[0].peer_id, "open");
  EXPECT_EQ(ranked[1].peer_id, "busy");
}

} // namespace
} // namespace pp::live
