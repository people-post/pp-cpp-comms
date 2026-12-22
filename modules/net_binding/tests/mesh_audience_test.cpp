#include "net_binding/MeshAudience.h"

#include <gtest/gtest.h>
#include "net_binding/types/Names.h"

// Records' audience and the mesh's: everyone is everyone; every narrower one is our contacts' at most.

namespace pp::net_binding {
namespace {

TEST(MeshAudienceTest, EveryoneIsEveryoneAndTheRestAreNoWiderThanContacts) {
  EXPECT_EQ(AudienceOf(mesh::DirectAudience::Everyone), Audience::Everyone);
  EXPECT_EQ(AudienceOf(mesh::DirectAudience::Contacts), Audience::Contacts);
  EXPECT_EQ(AudienceOf(mesh::DirectAudience::Friendly), Audience::Contacts);
  EXPECT_EQ(AudienceOf(mesh::DirectAudience::Nobody), Audience::Contacts);
  EXPECT_EQ(MeshDirectAudienceOf(Audience::Everyone), mesh::DirectAudience::Everyone);
  EXPECT_EQ(MeshDirectAudienceOf(Audience::Contacts), mesh::DirectAudience::Contacts);
  for (const Audience audience : {Audience::Everyone, Audience::Contacts}) {
    EXPECT_EQ(AudienceOf(MeshDirectAudienceOf(audience)), audience);
  }
}

} // namespace
} // namespace pp::net_binding
