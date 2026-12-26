#pragma once

#include "calls/CallDeliveryPorts.h"
#include "delivery/types/SystemControl.h"

#include "calls_binding/types/Names.h"

namespace pp::calls_binding {

/**
 * Call control as a system-control family. Signaling (invite, accept, media keys, reach hints, hop
 * moves, roster …) rides the control lane: applied once while fresh, never a transcript row. The
 * call's summary — one per call, sent by its starter into the call's thread — is the only call
 * message in the chat stream; its line is worded from the reader's side.
 */
delivery::SystemControlFamily MakeCallControlFamily(calls::CallInbound calls);

/** Calls' inbound side bound as that family in `controls`, which outlives the call stack. */
calls::CallInboundPort MakeCallInboundPort(delivery::SystemControlRegistry& controls);

} // namespace pp::calls_binding
