#include "conversation/types/GroupInviteLink.h"

#include <cstdio>

int main() {
  // Text with no link in it: the library answers with an error, not a link.
  const auto found = pp::conversation::group_invite_link::Find("no link here");
  std::printf("a group link starts %s; found in plain text: %s\n", pp::conversation::kGroupJoinLinkPrefix,
              found ? "yes" : "no");
  return found ? 1 : 0;
}
