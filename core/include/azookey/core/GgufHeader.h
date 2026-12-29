#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace azookey::core {

// docs/model-management-spec.md section 3.3 (R1). The model listing and the
// D-008 diagnostic share this so their verdicts cannot drift apart.
struct GgufHeaderInspection {
  // Empty when no definite defect was found; otherwise a fixed category such
  // as "magic_mismatch". Never file contents.
  std::string invalid_reason;
  std::string model_family;           // general.architecture
  std::optional<uint32_t> file_type;  // general.file_type
  uint64_t n_params{};                // general.parameter_count
};

// Reads at most the first 4 KiB (section 8). A truncated tail is left to the
// loader. A link is not opened: it reads as "unreadable", or as
// "truncated_header" when its target is missing or empty.
GgufHeaderInspection InspectGgufHeader(const std::filesystem::path& path);

}  // namespace azookey::core
