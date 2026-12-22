#include "net_binding/AmpLane.h"

namespace pp::delivery {

pp::amp::TrafficClass AmpTrafficClassOf(Lane lane) {
  switch (lane) {
    case Lane::Messages:
      return pp::amp::TrafficClass::Messages;
    case Lane::RelayService:
      return pp::amp::TrafficClass::Control;
    case Lane::WantedFile:
      return pp::amp::TrafficClass::ForegroundTransfer;
    case Lane::Catchup:
      return pp::amp::TrafficClass::Background;
  }
  return pp::amp::TrafficClass::Control; // unreachable for a valid lane; the switch above names every one
}

} // namespace pp::delivery
