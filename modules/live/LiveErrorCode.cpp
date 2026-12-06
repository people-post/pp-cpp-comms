#include "live/LiveErrorCode.h"
#include "live/types/Names.h"

namespace pp::live {

const char* LiveErrorCodeName(const LiveErrorCode code) {
  switch (code) {
    case LiveErrorCode::AwayTooLong:
      return "away_too_long";
    case LiveErrorCode::ShutOut:
      return "shut_out";
    case LiveErrorCode::LocalRelayUnavailable:
      return "local_relay_unavailable";
  }
  return "unknown";
}

} // namespace pp::live
