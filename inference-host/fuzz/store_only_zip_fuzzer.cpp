#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string_view>

#include "azookey/host/StoreOnlyZip.h"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size);

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  const auto input = std::string_view(reinterpret_cast<const char*>(data), size);
  const azookey::host::ZipLimits limits;
  const auto entries = azookey::host::ParseStoreOnlyZip(input, limits, nullptr);
  if (!entries) return 0;
  // What the reader accepts must survive the writer unchanged.
  const auto again =
      azookey::host::ParseStoreOnlyZip(azookey::host::BuildStoreOnlyZip(*entries), limits, nullptr);
  if (!again || again->size() != entries->size()) std::abort();
  for (std::size_t i = 0; i < entries->size(); ++i)
    if ((*again)[i].name != (*entries)[i].name || (*again)[i].data != (*entries)[i].data)
      std::abort();
  return 0;
}
