#pragma once

#include "calls/CallDeliveryPorts.h"
#include "calls/ICallLines.h"
#include "conversation/types/IThreadTranscript.h"
#include "delivery/ControlSend.h"
#include "delivery/types/SendRelayOptions.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>
#include "calls_binding/types/Names.h"

namespace pp::calls_binding {

/** Delivery's sends, in its own words: what a call's control goes out by (CallDeliveryPorts says what each is for). */
struct CallControlSends {
  std::function<Roe<void>(const std::string& peer_identity, const delivery::ThreadMessage& control, bool urgent)>
      to_peer;
  std::function<void(std::vector<delivery::ControlSend> sends, delivery::ControlSendsDone done)> to_many;
  /** To our own account's other devices. Unset: they are not told. */
  std::function<Roe<void>(const delivery::ThreadMessage& control)> to_own_devices;
};

/** Sets the sends of `ports` to go out by `sends`; one that is unset stays unset there. */
void BindCallControlSends(calls::CallDeliveryPorts& ports, CallControlSends sends);

/** A message into a thread's chat stream (direct or group). */
using SendToThread = std::function<Roe<delivery::ThreadMessage>(const std::string& thread_id, const std::string& text,
                                                                const delivery::SendRelayOptions& options)>;

/**
 * A call's line as a row of its chat, kept in `transcript`, which outlives the call stack. `send` unset: none is sent, each
 * is kept here.
 */
std::shared_ptr<calls::ICallLines> MakeCallLines(conversation::IThreadTranscript& transcript, SendToThread send);

} // namespace pp::calls_binding
