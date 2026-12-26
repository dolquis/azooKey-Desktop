#include <cstddef>
#include <cstdint>
#include <string_view>

#include "azookey/learning/UserDictionaryTextImport.h"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size);

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  using azookey::learning::TextImportFormat;
  const auto input = std::string_view(reinterpret_cast<const char*>(data), size);
  for (const auto format : {TextImportFormat::Auto, TextImportFormat::MsIme,
                            TextImportFormat::Google, TextImportFormat::AzookeyTsv})
    (void)azookey::learning::ParseUserDictionaryText(input, format);
  return 0;
}
