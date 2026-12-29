#include "azookey/core/OnnxGenAiModel.h"

#include <fstream>
#include <optional>
#include <system_error>
#include <vector>

#include "azookey/core/PlatformPaths.h"
#include "azookey/ipc/Json.h"

namespace azookey::core {

namespace {

namespace fs = std::filesystem;
namespace j = ::azookey::ipc::json;

constexpr uint64_t kMaxGenAiConfigBytes = 1024 * 1024;

// Links are not regular files here: the listing does not follow them.
bool IsUnlinkedRegularFile(const fs::path& path) {
  std::error_code ec;
  return fs::is_regular_file(fs::symlink_status(path, ec)) && !ec;
}

std::optional<std::string> ReadSmallFile(const fs::path& path, uint64_t max_bytes) {
  if (!IsUnlinkedRegularFile(path)) return std::nullopt;
  std::error_code ec;
  const auto size = fs::file_size(path, ec);
  if (ec || size > max_bytes) return std::nullopt;
  std::ifstream in(path, std::ios::binary);
  if (!in) return std::nullopt;
  std::string content;
  content.resize(static_cast<size_t>(size));
  in.read(content.data(), static_cast<std::streamsize>(content.size()));
  if (in.gcount() != static_cast<std::streamsize>(content.size())) return std::nullopt;
  return content;
}

// A config-relative file name that stays inside the model directory.
bool ReferencedFileExists(const fs::path& dir, const std::string& relative) {
  if (relative.empty()) return false;
  const auto path = core::Utf8Path(relative);
  if (path.is_absolute() || path.has_root_name() || path.has_root_directory()) return false;
  for (const auto& part : path.lexically_normal()) {
    if (part == "..") return false;
  }
  return IsUnlinkedRegularFile(dir / path);
}

}  // namespace

OnnxGenAiInspection InspectOnnxGenAiModel(const fs::path& dir) {
  OnnxGenAiInspection result;
  const auto text = ReadSmallFile(dir / "genai_config.json", kMaxGenAiConfigBytes);
  if (!text) {
    result.invalid_reason = "missing_genai_config";
    return result;
  }
  const auto config = j::Parse(*text);
  const auto* model = config ? config->Find("model") : nullptr;
  const auto* decoder = model ? model->Find("decoder") : nullptr;
  if (!decoder || !decoder->IsObject()) {
    result.invalid_reason = "invalid_genai_config";
    return result;
  }
  result.model_family = model->GetString("type").value_or(std::string());
  const j::Value& decoder_value = *decoder;
  std::vector<std::string> references;
  if (auto filename = decoder_value.GetString("filename")) references.push_back(*filename);
  if (const auto* pipeline = decoder_value.GetArray("pipeline")) {
    for (const auto& stage_group : *pipeline) {
      if (!stage_group.IsObject()) continue;
      for (const auto& [name, stage] : stage_group.AsObject()) {
        if (auto filename = stage.GetString("filename")) references.push_back(*filename);
      }
    }
  }
  if (references.empty()) {
    result.invalid_reason = "invalid_genai_config";
    return result;
  }
  for (const auto& reference : references) {
    if (!ReferencedFileExists(dir, reference)) {
      result.invalid_reason = "missing_model_file";
      return result;
    }
  }
  if (!IsUnlinkedRegularFile(dir / "tokenizer.json")) {
    result.invalid_reason = "missing_tokenizer";
    return result;
  }
  return result;
}

}  // namespace azookey::core
