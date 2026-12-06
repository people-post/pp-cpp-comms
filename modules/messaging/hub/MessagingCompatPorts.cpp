#include "messaging/hub/MessagingCompatPorts.h"

#include "messaging/hub/ConversationsHub.h"
#include "messaging/types/Names.h"

namespace pp::messaging {

MessagingCompatPorts MakeMessagingCompatPorts(ConversationsHub& hub) {
  MessagingCompatPorts ports;
  ports.messaging_initialized = [&hub]() { return hub.IsInitialized(); };
  ports.client_compat = [&hub]() { return hub.ClientCompat(); };
  ports.backend_data_dir = [&hub]() { return hub.BackendDataDir(); };
  ports.watch_upgrade_required = [&hub](std::function<void()> upgrade_required) {
    hub.SetOnOrgRelayRequiresUpgrade(std::move(upgrade_required));
  };
  ports.relay_certificate = [&hub](const std::string& certificate_b64) {
    hub.OfferOrgRelayCertificate(certificate_b64);
  };
  return ports;
}

} // namespace pp::messaging
