#pragma once
// The names `pp::live` code reads unqualified (CR030 step 3, transitional): pp-cpp-common's and
// pp-cpp-core's (core/types/CommonNames.h), and the modules below it. Each module carries its own, so none
// depends on the app's bridge (compat/common/PbrCompat.h); qualifying the names (`delivery::Foo`, CS002) can
// replace these directives module by module later.
#include "core/types/CommonNames.h"
#include "media/types/Names.h"

namespace pp::live {
using namespace ::pp::core;
using namespace ::pp::media;
} // namespace pp::live
