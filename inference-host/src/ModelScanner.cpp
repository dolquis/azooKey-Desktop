#include "azookey/host/ModelScanner.h"

#include <algorithm>
#include <exception>
#include <fstream>
#include <system_error>
#include <utility>

#include "azookey/core/GgufHeader.h"
#include "azookey/core/PlatformPaths.h"
#include "azookey/host/HttpDownloader.h"
#include "azookey/host/UserDataPaths.h"
#include "azookey/ipc/Json.h"

namespace azookey::host {

namespace {

namespace fs = std::filesystem;
namespace j = ::azookey::ipc::json;

constexpr uint64_t kMaxGenAiConfigBytes = 1024 * 1024;
constexpr char kGenAiConfigName[] = "genai_config.json";
constexpr char kTokenizerName[] = "tokenizer.json";

bool IsRegularFile(const fs::path& path) {
  std::error_code ec;
  return fs::is_regular_file(fs::symlink_status(path, ec)) && !ec;
}

bool IsRealDirectory(const fs::path& path) {
  std::error_code ec;
  return fs::is_directory(fs::symlink_status(path, ec)) && !ec;
}

// Compares the native extension so a name that cannot round-trip to UTF-8
// (a lone surrogate) is classified without converting it.
bool HasGgufExtension(const fs::path& path) {
  const auto extension = path.extension().native();  // A copy: extension() is a temporary.
  static constexpr char kGguf[] = ".gguf";
  if (extension.size() != sizeof(kGguf) - 1) return false;
  for (size_t i = 0; i < extension.size(); ++i) {
    const auto c = extension[i];
    const auto lower = c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c;
    if (lower != static_cast<decltype(lower)>(kGguf[i])) return false;
  }
  return true;
}

uint64_t FileSize(const fs::path& path) {
  std::error_code ec;
  const auto size = fs::file_size(path, ec);
  return ec ? 0 : static_cast<uint64_t>(size);
}

// llama.cpp LLAMA_FTYPE_* names for general.file_type.
std::string QuantizationName(uint32_t file_type) {
  static constexpr std::pair<uint32_t, const char*> kNames[] = {
      {0, "F32"},     {1, "F16"},     {2, "Q4_0"},    {3, "Q4_1"},    {7, "Q8_0"},
      {8, "Q5_0"},    {9, "Q5_1"},    {10, "Q2_K"},   {11, "Q3_K_S"}, {12, "Q3_K_M"},
      {13, "Q3_K_L"}, {14, "Q4_K_S"}, {15, "Q4_K_M"}, {16, "Q5_K_S"}, {17, "Q5_K_M"},
      {18, "Q6_K"},   {32, "BF16"},
  };
  for (const auto& [id, name] : kNames) {
    if (id == file_type) return name;
  }
  return {};
}

void MarkInvalid(LocalModelEntry& entry, const char* reason) {
  entry.valid = false;
  entry.invalid_reason = reason;
}

std::optional<std::string> ReadSmallFile(const fs::path& path, uint64_t max_bytes) {
  if (!IsRegularFile(path) || FileSize(path) > max_bytes) return std::nullopt;
  std::ifstream in(path, std::ios::binary);
  if (!in) return std::nullopt;
  std::string content;
  content.resize(static_cast<size_t>(FileSize(path)));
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
  return IsRegularFile(dir / path);
}

uint64_t DirectorySize(const fs::path& dir) {
  uint64_t total = 0;
  std::error_code ec;
  fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec);
  for (size_t visited = 0; !ec && it != fs::recursive_directory_iterator() && visited < 10'000;
       it.increment(ec), ++visited) {
    if (it.depth() > 4) it.disable_recursion_pending();
    if (IsRegularFile(it->path())) total += FileSize(it->path());
  }
  return total;
}

// Bounds the directory walk itself; inspection is bounded by max_entries.
constexpr size_t kMaxCandidatePaths = 4096;

struct Candidate {
  fs::path path;
  LocalModelFormat format;
};

void CollectCandidates(const fs::path& dir, bool descend, std::vector<Candidate>& out) {
  std::error_code ec;
  fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec);
  for (; !ec && it != fs::directory_iterator() && out.size() < kMaxCandidatePaths;
       it.increment(ec)) {
    // One entry that cannot be classified is skipped, never the whole walk.
    try {
      const auto path = it->path();
      if (IsRegularFile(path) && HasGgufExtension(path)) {
        out.push_back({path, LocalModelFormat::Gguf});
      } else if (IsRealDirectory(path)) {
        if (IsRegularFile(path / kGenAiConfigName)) {
          out.push_back({path, LocalModelFormat::OnnxGenAi});
        } else if (descend) {
          CollectCandidates(path, false, out);
        }
      }
    } catch (const std::exception&) {
      continue;
    }
  }
}

}  // namespace

LocalModelEntry InspectGgufFile(const fs::path& path) {
  LocalModelEntry entry;
  entry.path = path;
  entry.file_name = core::PathToUtf8(path.filename());
  entry.format = LocalModelFormat::Gguf;
  entry.size_bytes = FileSize(path);
  auto header = core::InspectGgufHeader(path);
  entry.model_family = std::move(header.model_family);
  if (header.file_type) entry.quantization = QuantizationName(*header.file_type);
  entry.n_params = header.n_params;
  entry.valid = header.invalid_reason.empty();
  entry.invalid_reason = std::move(header.invalid_reason);
  return entry;
}

LocalModelEntry InspectOnnxGenAiDirectory(const fs::path& dir) {
  LocalModelEntry entry;
  entry.path = dir;
  entry.file_name = core::PathToUtf8(dir.filename());
  entry.format = LocalModelFormat::OnnxGenAi;
  entry.size_bytes = DirectorySize(dir);
  const auto text = ReadSmallFile(dir / kGenAiConfigName, kMaxGenAiConfigBytes);
  if (!text) {
    MarkInvalid(entry, "missing_genai_config");
    return entry;
  }
  const auto config = j::Parse(*text);
  const auto* model = config ? config->Find("model") : nullptr;
  const auto* decoder = model ? model->Find("decoder") : nullptr;
  if (!decoder || !decoder->IsObject()) {
    MarkInvalid(entry, "invalid_genai_config");
    return entry;
  }
  entry.model_family = model->GetString("type").value_or(std::string());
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
    MarkInvalid(entry, "invalid_genai_config");
    return entry;
  }
  for (const auto& reference : references) {
    if (!ReferencedFileExists(dir, reference)) {
      MarkInvalid(entry, "missing_model_file");
      return entry;
    }
  }
  if (!IsRegularFile(dir / kTokenizerName)) {
    MarkInvalid(entry, "missing_tokenizer");
    return entry;
  }
  entry.valid = true;
  return entry;
}

std::vector<LocalModelEntry> ScanModelDirectory(const fs::path& dir,
                                                const ModelScanOptions& options) {
  std::vector<LocalModelEntry> entries;
  if (!IsRealDirectory(dir)) return entries;
  std::vector<Candidate> candidates;
  CollectCandidates(dir, true, candidates);
  // Sort before capping so the cap keeps the first entries in path order.
  std::sort(candidates.begin(), candidates.end(),
            [](const Candidate& l, const Candidate& r) { return l.path < r.path; });
  if (candidates.size() > options.max_entries) candidates.resize(options.max_entries);
  for (const auto& candidate : candidates) {
    // A name that cannot round-trip to UTF-8 (lone surrogate) is skipped
    // rather than failing the whole listing.
    try {
      auto entry = candidate.format == LocalModelFormat::Gguf
                       ? InspectGgufFile(candidate.path)
                       : InspectOnnxGenAiDirectory(candidate.path);
      if (options.compute_sha256 && entry.format == LocalModelFormat::Gguf && entry.valid) {
        std::string error;
        entry.sha256 = ComputeFileSha256(entry.path, &error).value_or(std::string());
      }
      (void)core::PathToUtf8(entry.path);
      entries.push_back(std::move(entry));
    } catch (const std::exception&) {
      continue;
    }
  }
  return entries;
}

std::optional<fs::path> ResolveModelListingDirectory(std::string_view requested,
                                                     const fs::path& models_root) {
  if (models_root.empty()) return std::nullopt;
  const auto expanded =
      requested.empty() ? std::optional{models_root} : ExpandLocalAppDataPrefix(requested);
  if (!expanded || !expanded->is_absolute()) return std::nullopt;
  std::error_code ec;
  const auto root = fs::weakly_canonical(models_root, ec);
  if (ec) return std::nullopt;
  const auto target = fs::weakly_canonical(*expanded, ec);
  if (ec) return std::nullopt;
  const auto relative = target.lexically_relative(root);
  if (relative.empty()) return std::nullopt;
  for (const auto& part : relative) {
    if (part == "..") return std::nullopt;
  }
  return target;
}

ipc::ListedModel ToListedModel(const LocalModelEntry& entry, std::string last_load_status,
                               std::string last_error) {
  ipc::ListedModel m;
  m.path = core::PathToUtf8(entry.path);
  m.file_name = entry.file_name;
  m.format = entry.format == LocalModelFormat::Gguf ? "gguf" : "onnx_genai";
  m.size_bytes = entry.size_bytes;
  m.valid = entry.valid;
  m.metadata.model_family = entry.model_family;
  m.metadata.quantization = entry.quantization;
  m.metadata.n_params = entry.n_params;
  m.sha256 = entry.sha256;
  m.last_load_status = std::move(last_load_status);
  m.last_error = entry.valid ? std::move(last_error) : entry.invalid_reason;
  return m;
}

}  // namespace azookey::host
