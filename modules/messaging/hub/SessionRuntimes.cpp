#include "messaging/hub/SessionRuntimes.h"

#include "messaging/hub/ProfileData.h"

#include "messaging/types/Names.h"

namespace pp::messaging {

SessionRuntimes::~SessionRuntimes() {
  CloseProfile();
}

void SessionRuntimes::OpenProfile(ProfileData& profile) {
  CloseProfile(); // a failed Initialize left one open: it reads the old profile's cards
  directory_shadows = std::make_unique<DirectoryShadowCache>(relays.Directory());
  account_keys = std::make_unique<AccountKeyResolver>(signing_keys, kem_keys, *profile.peer_cards, relays.Directory());
}

void SessionRuntimes::CloseProfile() {
  // The order the hub's Shutdown freed them in when it owned them.
  account_keys.reset(); // reads the profile's kept cards: before they close
  directory_shadows.reset();
  signing_keys.Clear();
  kem_keys.Clear();
}

} // namespace pp::messaging
