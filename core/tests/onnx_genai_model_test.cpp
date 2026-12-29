#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

#include "azookey/core/OnnxGenAiModel.h"

namespace {

namespace fs = std::filesystem;

constexpr char kConfig[] = R"({"model":{"type":"gpt2","decoder":{"filename":"model.onnx"}}})";

void Write(const fs::path& path, const std::string& content) {
  fs::create_directories(path.parent_path());
  std::ofstream(path, std::ios::binary | std::ios::trunc)
      .write(content.data(), static_cast<std::streamsize>(content.size()));
}

class OnnxGenAiModelTest : public ::testing::Test {
 protected:
  void SetUp() override {
    const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
    root_ = fs::temp_directory_path() / (std::string("azookey_onnx_genai_") + info->name());
    fs::remove_all(root_);
    model_ = root_ / "model";
    Write(model_ / "genai_config.json", kConfig);
    Write(model_ / "model.onnx", "onnx");
    Write(model_ / "tokenizer.json", "{}");
    Write(root_ / "outside.onnx", "onnx");
  }
  void TearDown() override {
    std::error_code ec;
    fs::remove_all(root_, ec);
  }

  std::string Reason() const { return azookey::core::InspectOnnxGenAiModel(model_).invalid_reason; }
  std::string ReasonFor(const std::string& config) const {
    Write(model_ / "genai_config.json", config);
    return Reason();
  }

  fs::path root_;
  fs::path model_;
};

TEST_F(OnnxGenAiModelTest, ReadsTheModelType) {
  const auto result = azookey::core::InspectOnnxGenAiModel(model_);
  EXPECT_EQ(result.invalid_reason, "");
  EXPECT_EQ(result.model_family, "gpt2");
}

TEST_F(OnnxGenAiModelTest, RequiresTheDecoderSectionAndItsFileNames) {
  EXPECT_EQ(ReasonFor("not json"), "invalid_genai_config");
  EXPECT_EQ(ReasonFor(R"({"model":{"other":"model.onnx"}})"), "invalid_genai_config");
  EXPECT_EQ(ReasonFor(R"({"model":{"decoder":{}},"x":"model.onnx"})"), "invalid_genai_config");
  EXPECT_EQ(ReasonFor(R"({"model":{"decoder":{"pipeline":[{"a":{"filename":"model.onnx"}}]}}})"),
            "");
}

TEST_F(OnnxGenAiModelTest, AReferencedFileNeedsNoOnnxExtension) {
  Write(model_ / "weights.bin", "onnx");
  EXPECT_EQ(ReasonFor(R"({"model":{"decoder":{"filename":"weights.bin"}}})"), "");
}

TEST_F(OnnxGenAiModelTest, ReferencesMustStayInsideTheDirectory) {
  const auto decoder = [](const std::string& name) {
    return R"({"model":{"decoder":{"filename":")" + name + R"("}}})";
  };
  EXPECT_EQ(ReasonFor(decoder("../outside.onnx")), "missing_model_file");
  EXPECT_EQ(ReasonFor(decoder((root_ / "outside.onnx").generic_string())), "missing_model_file");
  EXPECT_EQ(ReasonFor(decoder("absent.onnx")), "missing_model_file");
}

TEST_F(OnnxGenAiModelTest, RequiresTheTokenizer) {
  fs::remove(model_ / "tokenizer.json");
  EXPECT_EQ(Reason(), "missing_tokenizer");
}

TEST_F(OnnxGenAiModelTest, RejectsAConfigOverOneMebibyte) {
  std::string config = kConfig;
  config.resize(1024 * 1024, ' ');
  EXPECT_EQ(ReasonFor(config), "");
  config.push_back(' ');
  EXPECT_EQ(ReasonFor(config), "missing_genai_config");
}

TEST_F(OnnxGenAiModelTest, DoesNotFollowLinksInsideTheDirectory) {
  const struct {
    const char* name;
    const char* reason;
  } cases[] = {{"genai_config.json", "missing_genai_config"},
               {"model.onnx", "missing_model_file"},
               {"tokenizer.json", "missing_tokenizer"}};
  for (const auto& c : cases) {
    const auto target = root_ / (std::string("target_") + c.name);
    fs::rename(model_ / c.name, target);
    std::error_code ec;
    fs::create_symlink(target, model_ / c.name, ec);
    if (ec) GTEST_SKIP() << "cannot create a symbolic link: " << ec.message();
    EXPECT_EQ(Reason(), c.reason) << c.name;
    fs::remove(model_ / c.name);
    fs::rename(target, model_ / c.name);
  }
}

}  // namespace
