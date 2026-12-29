// Text someone hands over to be found by: a card's text form, a `.ppcard` file, a contact locator, with words around it
// (FindContactLocator). Who it names is written as a locator and found again as the same.

#include "account/ContactLocator.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>

using namespace pp::account;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  const std::string text(reinterpret_cast<const char*>(data), size);
  const auto found = FindContactLocator(text);
  if (!found) {
    return 0;
  }
  const auto again = FindContactLocator(EncodeContactLocator(*found));
  if (!again || !(*again == *found)) {
    std::abort();
  }
  const std::string file_name = CardFileNameFor(found->nickname);
  if (file_name.empty() || file_name.front() == '.' || file_name.find_first_of("/\\") != std::string::npos) {
    std::abort();
  }
  (void)ContactCardText(*found);
  return 0;
}
