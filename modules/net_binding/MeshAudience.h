#pragma once

#include "delivery/types/Audience.h"

#include "mesh/types/AddressDisclosure.h"
#include "net_binding/types/Names.h"

namespace pp::net_binding {

/**
 * Records' audience from the mesh's: Everyone is everyone; every narrower one (Contacts, Friendly, Nobody) is no wider
 * than our contacts, which is all records ask (whether a stranger may have our key card).
 */
Audience AudienceOf(mesh::DirectAudience audience);
/** The mesh's audience for records' one. */
mesh::DirectAudience MeshDirectAudienceOf(Audience audience);

} // namespace pp::net_binding
