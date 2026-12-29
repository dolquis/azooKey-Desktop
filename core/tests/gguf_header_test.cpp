#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>

#include "azookey/core/GgufHeader.h"

namespace {

namespace fs = std::filesystem;

constexpr uint64_t kHuge = std::numeric_limits<uint64_t>::max();
constexpr uint32_t kU32Type = 4;
constexpr uint32_t kU64Type = 10;
constexpr uint32_t kStringType = 8;
constexpr uint32_t kArrayType = 9;

void Append(std::string& out, uint64_t value, int bytes) {
  for (int i = 0; i < bytes; ++i) out.push_back(static_cast<char>((value >> (8 * i)) & 0xFF));
}

void AppendString(std::string& out, const std::string& value) {
  Append(out, value.size(), 8);
  out += value;
}

std::string Header(uint64_t tensor_count, uint64_t kv_count, uint32_t version = 3) {
  std::string out = "GGUF";
  Append(out, version, 4);
  Append(out, tensor_count, 8);
  Append(out, kv_count, 8);
  return out;
}

azookey::core::GgufHeaderInspection Inspect(const std::string& bytes) {
  const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
  const auto path =
      fs::temp_directory_path() / (std::string("azookey_gguf_header_") + info->name() + ".gguf");
  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  }
  auto result = azookey::core::InspectGgufHeader(path);
  std::error_code ec;
  fs::remove(path, ec);
  return result;
}

TEST(GgufHeaderTest, ReadsTheMetadata) {
  auto bytes = Header(1, 3);
  AppendString(bytes, "general.architecture");
  Append(bytes, kStringType, 4);
  AppendString(bytes, "gpt2");
  AppendString(bytes, "general.file_type");
  Append(bytes, kU32Type, 4);
  Append(bytes, 15, 4);
  AppendString(bytes, "general.parameter_count");
  Append(bytes, kU64Type, 4);
  Append(bytes, 1234, 8);

  const auto result = Inspect(bytes);
  EXPECT_EQ(result.invalid_reason, "");
  EXPECT_EQ(result.model_family, "gpt2");
  EXPECT_EQ(result.file_type, 15u);
  EXPECT_EQ(result.n_params, 1234u);
}

TEST(GgufHeaderTest, ReportsTheFixedCategories) {
  EXPECT_EQ(Inspect("").invalid_reason, "truncated_header");
  EXPECT_EQ(Inspect("GG").invalid_reason, "truncated_header");
  EXPECT_EQ(Inspect("GGML").invalid_reason, "magic_mismatch");
  EXPECT_EQ(Inspect(Header(1, 0, 1)).invalid_reason, "unsupported_version");
  EXPECT_EQ(Inspect(Header(1, 0, 4)).invalid_reason, "unsupported_version");
  EXPECT_EQ(Inspect(Header(1, 0).substr(0, 23)).invalid_reason, "truncated_header");
  EXPECT_EQ(Inspect(Header(0, 0)).invalid_reason, "invalid_header");
  EXPECT_EQ(Inspect(Header(1'000'001, 0)).invalid_reason, "invalid_header");
  EXPECT_EQ(Inspect(Header(1, 1'000'001)).invalid_reason, "invalid_header");
  EXPECT_EQ(Inspect(Header(kHuge, kHuge)).invalid_reason, "invalid_header");
  EXPECT_EQ(Inspect(Header(1, 0)).invalid_reason, "missing_metadata");
  EXPECT_EQ(Inspect(Header(1'000'000, 0, 2)).invalid_reason, "missing_metadata");
}

// A length or count that points past the file stops the walk, which leaves the
// header valid. Reading on into the zeroed rest of the window would instead
// finish the walk and report missing_metadata.
TEST(GgufHeaderTest, NeverReadsPastTheFile) {
  EXPECT_EQ(Inspect(Header(1, 1'000'000)).invalid_reason, "");

  for (const uint64_t length : {uint64_t{100}, uint64_t{5000}, kHuge}) {
    auto key = Header(1, 1);
    Append(key, length, 8);
    EXPECT_EQ(Inspect(key).invalid_reason, "") << length;
  }

  auto scalar = Header(1, 1);
  AppendString(scalar, "k");
  Append(scalar, kU64Type, 4);
  EXPECT_EQ(Inspect(scalar).invalid_reason, "");

  auto architecture = Header(1, 1);
  AppendString(architecture, "general.architecture");
  Append(architecture, kStringType, 4);
  Append(architecture, kHuge, 8);
  const auto result = Inspect(architecture);
  EXPECT_EQ(result.invalid_reason, "");
  EXPECT_EQ(result.model_family, "");
}

TEST(GgufHeaderTest, HugeArrayCountsDoNotOverflowOrAllocate) {
  // 2^61 elements of 8 bytes wrap to 0 bytes if the product is not bounded.
  for (const uint32_t element_type : {kU64Type, kStringType}) {
    for (const uint64_t count : {uint64_t{1} << 61, uint64_t{4097}, kHuge}) {
      auto bytes = Header(1, 1);
      AppendString(bytes, "k");
      Append(bytes, kArrayType, 4);
      Append(bytes, element_type, 4);
      Append(bytes, count, 8);
      EXPECT_EQ(Inspect(bytes).invalid_reason, "") << element_type << " " << count;
    }
  }
}

TEST(GgufHeaderTest, EveryPrefixOfAValidHeaderIsClassified) {
  auto bytes = Header(1, 1);
  AppendString(bytes, "general.architecture");
  Append(bytes, kStringType, 4);
  AppendString(bytes, "gpt2");
  for (size_t size = 0; size <= bytes.size(); ++size) {
    EXPECT_EQ(Inspect(bytes.substr(0, size)).invalid_reason, size < 24 ? "truncated_header" : "")
        << size;
  }
}

}  // namespace
