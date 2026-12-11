#include "live/LiveSignalCodec.h"

#include <cstdio>

int main() {
  std::printf("live signals on channel %u, a caps signal kept %u ms\n", unsigned{pp::live::kLiveSignalChannel},
              unsigned{pp::live::LiveSignalLifetimeMs(pp::live::LiveSignalKind::Caps)});
  return 0;
}
