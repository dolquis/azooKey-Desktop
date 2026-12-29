#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

namespace azookey::core {

// docs/model-management-spec.md section 3.3 (R2). The model listing and the
// D-008 diagnostic share this so their verdicts cannot drift apart.
struct OnnxGenAiInspection {
  // Empty when valid; otherwise a fixed category such as "missing_tokenizer".
  // Never file contents.
  std::string invalid_reason;
  std::string model_family;  // model.type in genai_config.json
};

// genai_config.json and every file it references (decoder and pipeline stage
// filenames) must stay inside dir, plus tokenizer.json. None of them may be a
// link; dir itself may be reached through one.
OnnxGenAiInspection InspectOnnxGenAiModel(const std::filesystem::path& dir);

}  // namespace azookey::core
