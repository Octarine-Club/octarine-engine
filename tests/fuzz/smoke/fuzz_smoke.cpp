#include <cstddef>
#include <cstdint>
#include <string>

#include "General/IniParser.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  if (size > 4096) {
    return 0;
  }
  const std::string input(reinterpret_cast<const char*>(data), size);
  std::vector<std::string> warnings;
  auto entries = octarine::IniParser::ParseEntries(input, &warnings);
  (void)entries;
  return 0;
}
