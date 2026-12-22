#pragma once

#include "delivery/types/Lane.h"

#include "amp/L3/TrafficClass.h"
#include "net_binding/types/Names.h"

namespace pp::net_binding {

/**
 * Amp's class for a records lane. A switch over every lane and no default: a lane without a class fails the build.
 * Records use four of Amp's classes; Audio, Interactive, LiveVideo and Forwarded are realtime's or the relay's.
 */
pp::amp::TrafficClass AmpTrafficClassOf(Lane lane);

} // namespace pp::net_binding
