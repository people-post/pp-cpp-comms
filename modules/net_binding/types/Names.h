#pragma once
// The names `pp::net_binding` code reads unqualified (transitional): pp-cpp-common's and pp-cpp-core's
// (core/types/CommonNames.h), and the modules below it. Each module carries its own, so none depends on an app's
// namespace bridge; qualifying the names (`delivery::Foo`, CS002) can replace these directives module by module later.
#include "core/types/CommonNames.h"
#include "messaging/types/Names.h"
#include "peer_rpc/types/Names.h"

namespace pp::net_binding {
using namespace ::pp::core;
using namespace ::pp::content;
using namespace ::pp::delivery;
using namespace ::pp::pricing;
using namespace ::pp::conversation;
using namespace ::pp::account;
using namespace ::pp::media;
using namespace ::pp::messaging;
using namespace ::pp::peer_rpc;
} // namespace pp::net_binding
