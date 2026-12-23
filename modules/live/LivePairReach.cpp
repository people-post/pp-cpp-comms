#include "live/LivePairReach.h"

namespace pp::live {

const char* LivePairReachCaseName(const LivePairReachCase reach_case) {
  switch (reach_case) {
    case LivePairReachCase::Connect:
      return "connect";
    case LivePairReachCase::AnswererDial:
      return "answerer_dial";
    case LivePairReachCase::Standby:
      return "standby";
    case LivePairReachCase::Reanchor:
      return "reanchor";
    case LivePairReachCase::TxOnlyEscalate:
      return "tx_only_escalate";
  }
  return "unknown";
}

} // namespace pp::live
