#include "media/MediaThreadName.h"

#include <pthread.h>
#include "media/types/Names.h"

namespace pp::media {

void SetMediaThreadName(const char* name) {
  pthread_setname_np(name);
}

} // namespace pp::media
