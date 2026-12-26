#pragma once

#include "delivery/types/Names.h"

namespace pp::delivery {

/**
 * The key to the owner's functions of the parts an app's session holds: our own account, the people we know, the
 * registrations (account's), our relays and our node relays (delivery's). What starts, stops, wires or feeds a part, or
 * hands out what does, takes one; what a page calls does not.
 *
 * The parts' headers only declare it. Without this header no key can be made, so a page that calls such a function does
 * not compile. Included by .cpp files alone (the owner's, the parts', tests): a header that includes it would hand the
 * key to every page that reaches that header (messaging/hub/tests/app_headers_test.cpp checks the app's headers).
 */
struct OwnerKey {
  explicit OwnerKey() = default;
};
inline constexpr OwnerKey kOwner{};

} // namespace pp::delivery
