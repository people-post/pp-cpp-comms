#pragma once

#include "live/types/Names.h"
#include "core/types/ProtocolIds.h"

namespace pp::live {

/**
 * The call-media protocol (domain/transport; the wire id kRealtimeProtocolId is common/ProtocolIds.h's), served on the
 * mesh's links and advertised by the host that serves it (MeshHost::AdvertiseProtocols).
 */
inline constexpr const char* kLivePairProtocolId = kRealtimeProtocolId;

} // namespace pp::live
