#pragma once
// The names `pp::calls` code reads unqualified (CR030 step 3, transitional): pp-cpp-common's and
// pp-cpp-core's (core/types/CommonNames.h), and the modules below it. Each module carries its own, so none
// depends on the app's bridge (compat/common/PbrCompat.h); qualifying the names (`delivery::Foo`, CS002) can
// replace these directives module by module later.
#include "core/types/CommonNames.h"
#include "content/types/Names.h"
#include "delivery/types/Names.h"
#include "pricing/types/Names.h"
#include "conversation/types/Names.h"
#include "media/types/Names.h"
#include "live/types/Names.h"

namespace pp::calls {
using namespace ::pp::core;
using namespace ::pp::content;
using namespace ::pp::delivery;
using namespace ::pp::pricing;
using namespace ::pp::conversation;
using namespace ::pp::media;
using namespace ::pp::live;
} // namespace pp::calls
