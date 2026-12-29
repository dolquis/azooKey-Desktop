#include "azookey/core/GgufHeader.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <system_error>

namespace azookey::core {

namespace {

constexpr size_t kGgufHeaderWindow = 4096;
constexpr uint64_t kMaxGgufCount = 1'000'000;

// Bounded little-endian reader over the GGUF header window.
class GgufReader {
 public:
  GgufReader(const unsigned char* data, size_t size) : data_(data), size_(size) {}

  bool ReadU32(uint32_t& out) { return ReadLe(out); }
  bool ReadU64(uint64_t& out) { return ReadLe(out); }
  bool ReadString(std::string& out) {
    uint64_t length = 0;
    if (!ReadU64(length) || length > size_ - pos_) return false;
    out.assign(reinterpret_cast<const char*>(data_ + pos_), static_cast<size_t>(length));
    pos_ += static_cast<size_t>(length);
    return true;
  }
  bool Skip(uint64_t bytes) {
    if (bytes > size_ - pos_) return false;
    pos_ += static_cast<size_t>(bytes);
    return true;
  }

 private:
  template <typename T>
  bool ReadLe(T& out) {
    if (sizeof(T) > size_ - pos_) return false;
    T value = 0;
    for (size_t i = 0; i < sizeof(T); ++i) value |= static_cast<T>(data_[pos_ + i]) << (8 * i);
    pos_ += sizeof(T);
    out = value;
    return true;
  }

  const unsigned char* data_;
  size_t size_;
  size_t pos_{0};
};

// GGUF value type ids (gguf.h).
enum GgufType : uint32_t {
  kU8 = 0,
  kI8 = 1,
  kU16 = 2,
  kI16 = 3,
  kU32 = 4,
  kI32 = 5,
  kF32 = 6,
  kBool = 7,
  kString = 8,
  kArray = 9,
  kU64 = 10,
  kI64 = 11,
  kF64 = 12,
};

std::optional<uint64_t> ScalarSize(uint32_t type) {
  switch (type) {
    case kU8:
    case kI8:
    case kBool:
      return 1;
    case kU16:
    case kI16:
      return 2;
    case kU32:
    case kI32:
    case kF32:
      return 4;
    case kU64:
    case kI64:
    case kF64:
      return 8;
    default:
      return std::nullopt;
  }
}

bool SkipValue(GgufReader& reader, uint32_t type) {
  if (const auto size = ScalarSize(type)) return reader.Skip(*size);
  if (type == kString) {
    std::string ignored;
    return reader.ReadString(ignored);
  }
  if (type != kArray) return false;
  uint32_t element_type = 0;
  uint64_t count = 0;
  if (!reader.ReadU32(element_type) || !reader.ReadU64(count)) return false;
  if (const auto size = ScalarSize(element_type)) {
    if (count > kGgufHeaderWindow) return false;
    return reader.Skip(count * *size);
  }
  if (element_type != kString || count > kGgufHeaderWindow) return false;
  for (uint64_t i = 0; i < count; ++i) {
    std::string ignored;
    if (!reader.ReadString(ignored)) return false;
  }
  return true;
}

// Parses the header window. Only a definite defect sets invalid_reason.
void ParseGgufHeader(const unsigned char* data, size_t size, GgufHeaderInspection& result) {
  if (size >= 4 && std::memcmp(data, "GGUF", 4) != 0) {
    result.invalid_reason = "magic_mismatch";
    return;
  }
  if (size < 8) {
    result.invalid_reason = "truncated_header";
    return;
  }
  GgufReader reader(data + 4, size - 4);
  uint32_t version = 0;
  reader.ReadU32(version);
  // v1 used 32-bit counts and is no longer loadable by llama.cpp.
  if (version != 2 && version != 3) {
    result.invalid_reason = "unsupported_version";
    return;
  }
  uint64_t tensor_count = 0;
  uint64_t kv_count = 0;
  if (!reader.ReadU64(tensor_count) || !reader.ReadU64(kv_count)) {
    result.invalid_reason = "truncated_header";
    return;
  }
  if (tensor_count == 0 || tensor_count > kMaxGgufCount || kv_count > kMaxGgufCount) {
    result.invalid_reason = "invalid_header";
    return;
  }
  bool has_architecture = false;
  uint64_t parsed = 0;
  for (; parsed < kv_count; ++parsed) {
    std::string key;
    uint32_t type = 0;
    if (!reader.ReadString(key) || !reader.ReadU32(type)) break;
    if (key == "general.architecture" && type == kString) {
      if (!reader.ReadString(result.model_family)) break;
      has_architecture = true;
    } else if (key == "general.file_type" && type == kU32) {
      uint32_t file_type = 0;
      if (!reader.ReadU32(file_type)) break;
      result.file_type = file_type;
    } else if (key == "general.parameter_count" && type == kU64) {
      if (!reader.ReadU64(result.n_params)) break;
    } else if (!SkipValue(reader, type)) {
      break;
    }
  }
  // Running out of the window is not a defect: the rest is checked on load.
  if (parsed == kv_count && !has_architecture) {
    result.invalid_reason = "missing_metadata";
    return;
  }
}

}  // namespace

GgufHeaderInspection InspectGgufHeader(const std::filesystem::path& path) {
  GgufHeaderInspection result;
  std::error_code ec;
  std::array<unsigned char, kGgufHeaderWindow> header{};
  std::ifstream in;
  // A link is not a regular file here: the listing does not follow links.
  if (std::filesystem::is_regular_file(std::filesystem::symlink_status(path, ec)) && !ec) {
    in.open(path, std::ios::binary);
  }
  if (!in) {
    result.invalid_reason = "unreadable";
    return result;
  }
  in.read(reinterpret_cast<char*>(header.data()), static_cast<std::streamsize>(header.size()));
  const auto read = static_cast<size_t>(std::max<std::streamsize>(in.gcount(), 0));
  if (read == 0) {
    const auto size = std::filesystem::file_size(path, ec);
    if (!ec && size != 0) {
      result.invalid_reason = "unreadable";
      return result;
    }
  }
  ParseGgufHeader(header.data(), read, result);
  return result;
}

}  // namespace azookey::core
