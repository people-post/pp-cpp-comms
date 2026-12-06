#pragma once
// The names `pp::content` code reads unqualified (CR030 step 3, transitional): pp-cpp-common's and
// pp-cpp-core's (core/types/CommonNames.h), and the modules below it. Each module carries its own, so none
// depends on the app's bridge (compat/common/PbrCompat.h); qualifying the names (`delivery::Foo`, CS002) can
// replace these directives module by module later.
#include "core/types/CommonNames.h"

namespace pp::content {
using namespace ::pp::core;
} // namespace pp::content
