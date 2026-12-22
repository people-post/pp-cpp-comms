#include "net_binding/MeshAudience.h"
#include "net_binding/types/Names.h"

namespace pp::net_binding {

Audience AudienceOf(mesh::DirectAudience audience) {
  switch (audience) {
    case mesh::DirectAudience::Everyone:
      return Audience::Everyone;
    case mesh::DirectAudience::Contacts:
    case mesh::DirectAudience::Friendly:
    case mesh::DirectAudience::Nobody:
      return Audience::Contacts;
  }
  return Audience::Contacts; // the narrower side for a value the switch above does not name
}

mesh::DirectAudience MeshDirectAudienceOf(Audience audience) {
  switch (audience) {
    case Audience::Everyone:
      return mesh::DirectAudience::Everyone;
    case Audience::Contacts:
      return mesh::DirectAudience::Contacts;
  }
  return mesh::DirectAudience::Contacts;
}

} // namespace pp::net_binding
