#include "media/AutoreleasePool.h"

#include <gtest/gtest.h>
#include "media/types/Names.h"

namespace pp::media {
namespace {

TEST(AutoreleasePoolScopeTest, ScopeRunsTheBodyOnceAndNests) {
  int runs = 0;
  {
    AutoreleasePoolScope outer;
    {
      AutoreleasePoolScope inner;
      ++runs;
    }
  }
  EXPECT_EQ(runs, 1);
}

} // namespace
} // namespace pp::media
