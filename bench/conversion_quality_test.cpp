#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ConversionQuality.h"
#include "TypoLearnedSnapshot.h"
#include "azookey/core/PlatformPaths.h"
#include "azookey/ipc/Json.h"

namespace azookey::bench {
namespace {

TEST(ConversionQualityTest, CountsUnicodeScalarsForWagnerFischerDistance) {
  EXPECT_EQ(LevenshteinDistance(DecodeUtf8CodePoints("日本語"), DecodeUtf8CodePoints("日本")), 1u);
  EXPECT_EQ(LevenshteinDistance(DecodeUtf8CodePoints("ab"), DecodeUtf8CodePoints("ba")), 2u);
  EXPECT_EQ(DecodeUtf8CodePoints("😀").size(), 1u);
}

TEST(ConversionQualityTest, CalculatesKnownCerPairsAndEmptyReferenceConvention) {
#if !defined(_WIN32)
  GTEST_SKIP() << "NFKC normalization uses the Windows Normaliz API";
#endif
  const auto replacement = EvaluateCandidateMatch("日本誤", "日本語", {});
  EXPECT_EQ(replacement.edit_distance, 1u);
  EXPECT_EQ(replacement.reference_length, 3u);
  EXPECT_DOUBLE_EQ(replacement.cer, 1.0 / 3.0);

  EXPECT_DOUBLE_EQ(EvaluateCandidateMatch("", "", {}).cer, 0.0);
  EXPECT_DOUBLE_EQ(EvaluateCandidateMatch("追加", "", {}).cer, 1.0);
}

TEST(ConversionQualityTest, SeparatesCanonicalAndAcceptableMatches) {
#if !defined(_WIN32)
  GTEST_SKIP() << "NFKC normalization uses the Windows Normaliz API";
#endif
  const auto canonical = EvaluateCandidateMatch("交渉する", "交渉する", {"交渉します"});
  EXPECT_TRUE(canonical.exact_match);
  EXPECT_FALSE(canonical.acceptable_match);

  const auto variant = EvaluateCandidateMatch("交渉します", "交渉する", {"交渉します"});
  EXPECT_FALSE(variant.exact_match);
  EXPECT_TRUE(variant.acceptable_match);
}

TEST(ConversionQualityTest, ReportsRawAndNfkcBoundaryIndependently) {
#if !defined(_WIN32)
  GTEST_SKIP() << "NFKC normalization uses the Windows Normaliz API";
#endif
  EXPECT_EQ(NormalizeNfkc("仮名"), "仮名");
  EXPECT_EQ(NormalizeNfkc("かな"), "かな");

  const auto result = EvaluateCandidateMatch("ＡＢＣ１２３", "ABC123", {});
  EXPECT_FALSE(result.exact_match);
  EXPECT_TRUE(result.nfkc_exact_match);
  EXPECT_GT(result.cer, 0.0);
  EXPECT_DOUBLE_EQ(result.nfkc_cer, 0.0);
}

TEST(ConversionQualityTest, RejectsInvalidUtf8) {
  EXPECT_THROW(DecodeUtf8CodePoints(std::string("\xc0\x80", 2)), std::invalid_argument);
}

TEST(ConversionQualityTest, CanonicalDatasetHashNormalizesLineEndingsAndFramesRelativePath) {
#if !defined(_WIN32)
  GTEST_SKIP() << "SHA-256 uses Windows CNG";
#else
  static std::atomic<uint64_t> sequence{0};
  const auto unique = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                      "-" + std::to_string(sequence.fetch_add(1));
  const auto root =
      std::filesystem::temp_directory_path() / ("azookey-conversion-quality-" + unique);
  struct Cleanup {
    std::filesystem::path path;
    ~Cleanup() {
      std::error_code error;
      std::filesystem::remove_all(path, error);
    }
  } cleanup{root};

  const auto lf_path = root / "lf" / "bench" / "data" / "eval.jsonl";
  const auto crlf_path = root / "crlf" / "bench" / "data" / "eval.jsonl";
  const auto other_path = root / "other" / "bench" / "data" / "other.jsonl";
  for (const auto& path : {lf_path, crlf_path, other_path}) {
    std::filesystem::create_directories(path.parent_path());
  }
  const auto write = [](const std::filesystem::path& path, std::string_view bytes) {
    std::ofstream output(path, std::ios::binary);
    ASSERT_TRUE(output.is_open());
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    ASSERT_TRUE(output.good());
  };
  write(lf_path, "{\"input\":\"a\"}\n{\"input\":\"b\"}\n");
  write(crlf_path, "{\"input\":\"a\"}\r\n{\"input\":\"b\"}\r\n");
  write(other_path, "{\"input\":\"a\"}\n{\"input\":\"b\"}\n");

  EXPECT_EQ(EvaluationDatasetSha256(lf_path), EvaluationDatasetSha256(crlf_path));
  EXPECT_NE(EvaluationDatasetSha256(lf_path), EvaluationDatasetSha256(other_path));
#endif
}

#if defined(_WIN32)
// Helpers for the tests below that need Windows CNG and Normaliz. A temporary directory removed
// when the test ends.
class ScopedDirectory {
 public:
  explicit ScopedDirectory(std::string_view name) {
    static std::atomic<uint64_t> sequence{0};
    path_ = std::filesystem::temp_directory_path() /
            (std::string(name) + "-" +
             std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" +
             std::to_string(sequence.fetch_add(1)));
    std::filesystem::create_directories(path_);
  }
  ~ScopedDirectory() {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }
  const std::filesystem::path& path() const { return path_; }

 private:
  std::filesystem::path path_;
};

void WriteBytes(const std::filesystem::path& path, std::string_view bytes) {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  ASSERT_TRUE(output.is_open());
  output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  ASSERT_TRUE(output.good());
}

std::string ReadText(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}
#endif

TEST(ConversionQualityTest, DictionaryBundleHashFramesSortedAzdicNamesAndBytes) {
#if !defined(_WIN32)
  GTEST_SKIP() << "SHA-256 uses Windows CNG";
#else
  ScopedDirectory directory("azookey-dictionary-bundle");
  const auto& root = directory.path();
  EXPECT_THROW(DictionaryBundleSha256(root), std::invalid_argument);
  WriteBytes(root / "a.azdic", "x");
  WriteBytes(root / "notes.txt", "ignored");
  // SHA-256 of "a.azdic\0x".
  EXPECT_EQ(DictionaryBundleSha256(root),
            "f25da710924b3f20a8d2b96ec1dff5167ef78f6b83c20a0eedba3127823ecb74");
  WriteBytes(root / "b.azdic", "y");
  // SHA-256 of "a.azdic\0x" + "b.azdic\0y": ordered by name, not by creation.
  EXPECT_EQ(DictionaryBundleSha256(root),
            "8ccb27bb741b326715f6f65cd954f3837e850973ad2138a672c3e7c7cde1808c");
  WriteBytes(root / "b.azdic", "z");
  EXPECT_NE(DictionaryBundleSha256(root),
            "8ccb27bb741b326715f6f65cd954f3837e850973ad2138a672c3e7c7cde1808c");
  EXPECT_THROW(DictionaryBundleSha256(root / "missing"), std::filesystem::filesystem_error);

  // Byte order puts "B" (0x42) before "a" (0x61); NTFS lists a.azdic first (case-insensitive).
  ScopedDirectory mixed_case("azookey-dictionary-bundle-case");
  WriteBytes(mixed_case.path() / "a.azdic", "x");
  WriteBytes(mixed_case.path() / "B.azdic", "y");
  // SHA-256 of "B.azdic\0y" + "a.azdic\0x".
  EXPECT_EQ(DictionaryBundleSha256(mixed_case.path()),
            "bd6df75ff340130618d281c4e75169e3a195dc4c1bd93f833b088f9db4083056");
#endif
}

TEST(ConversionQualityTest, LatencyPercentilesTakeTheFlooredRank) {
  // 101 values: p95 is the 95th and p99 the 99th (0-based) of the sorted values.
  std::vector<double> values;
  for (int i = 100; i >= 0; --i) values.push_back(i * 0.5);
  EXPECT_DOUBLE_EQ(LatencyPercentile(values, 0.95), 47.5);
  EXPECT_DOUBLE_EQ(LatencyPercentile(values, 0.99), 49.5);
  EXPECT_DOUBLE_EQ(LatencyPercentile({3.0, 1.0, 2.0}, 0.99), 2.0);  // floor(0.99 x 2) = 1
  EXPECT_DOUBLE_EQ(LatencyPercentile({}, 0.99), 0.0);
}

TEST(ConversionQualityTest, TinyRerankTallyCountsOutcomesAndUnloggedRequests) {
  std::istringstream log(
      "{\"event\":\"tiny_rerank\",\"tiny_used\":false,\"reason\":\"timeout\"}\n"
      "{\"event\":\"nll_rerank\",\"reason\":\"deadline\"}\n"
      "not json\n"
      "{\"event\":\"tiny_rerank\",\"tiny_used\":true}\n"
      "{\"event\":\"tiny_rerank\",\"tiny_used\":false,\"reason\":\"circuit_open\"}\n"
      "{\"event\":\"tiny_rerank\",\"tiny_used\":false,\"reason\":\"timeout\"}\n");
  const auto tally = TallyTinyRerankLog(log);
  EXPECT_EQ(tally.applied, 1u);
  EXPECT_EQ(tally.Lines(), 4u);
  EXPECT_EQ(tally.last, "timeout");
  EXPECT_EQ(FormatTinyRerankTally(tally, 6),
            "requests=6 applied=1 unlogged=2 reasons=circuit_open:1,timeout:2 "
            "first=timeout,applied,circuit_open,timeout");
}

TEST(ConversionQualityTest, TinyRerankTallyKeepsOnlyTheFirstOutcomes) {
  std::string lines;
  for (size_t i = 0; i < kTinyRerankFirstOutcomes + 2; ++i) {
    lines += "{\"event\":\"tiny_rerank\",\"tiny_used\":true}\n";
  }
  std::istringstream log(lines);
  const auto tally = TallyTinyRerankLog(log);
  EXPECT_EQ(tally.applied, kTinyRerankFirstOutcomes + 2);
  EXPECT_EQ(tally.first.size(), kTinyRerankFirstOutcomes);

  std::istringstream empty;
  EXPECT_EQ(FormatTinyRerankTally(TallyTinyRerankLog(empty), 0),
            "requests=0 applied=0 unlogged=0 reasons=none first=none");
}

TEST(ConversionQualityTest, KatakanaMeansAKatakanaLetter) {
  EXPECT_TRUE(ContainsKatakana("コーヒーを飲む"));
  EXPECT_TRUE(ContainsKatakana("ヴ"));
  EXPECT_TRUE(ContainsKatakana("ヶ月"));
  EXPECT_FALSE(ContainsKatakana("ー"));
  EXPECT_FALSE(ContainsKatakana("・"));
  EXPECT_FALSE(ContainsKatakana("かな漢字"));
  EXPECT_FALSE(ContainsKatakana("ｶﾀｶﾅ"));  // Halfwidth forms are outside U+30A1..U+30FA.
}

TEST(ConversionQualityTest, ReportsKatakanaSubsetP99AndDictionaryCompatibilityKeys) {
#if !defined(_WIN32)
  GTEST_SKIP() << "SHA-256 uses Windows CNG and NFKC uses the Windows Normaliz API";
#else
  ScopedDirectory directory("azookey-conversion-quality-subset");
  const auto data = directory.path() / "bench" / "data" / "eval.jsonl";
  const auto line = [](std::string_view id, std::string_view input, std::string_view expected) {
    return "{\"id\":\"" + std::string(id) + "\",\"input\":\"" + std::string(input) +
           "\",\"expected\":\"" + std::string(expected) +
           "\",\"category\":[\"general\"],\"provenance\":\"authored\"}\n";
  };
  WriteBytes(data, line("a", "こーひー", "コーヒー") + line("b", "てすと", "テスト") +
                       line("c", "こーひー2", "珈琲"));
  ConversionQualityOptions options;
  options.eval_path = data;
  options.output_path = directory.path() / "result.json";
  options.iterations = 1;
  const auto query = [](const std::string& input, const std::string&, const std::string&) {
    // テスト comes back unconverted, so the katakana subset is one of two.
    const std::string surface = input == "こーひー" ? "コーヒー"
                                : input == "てすと" ? "てすと"
                                                    : "珈琲";
    core::Candidate candidate;
    candidate.surface = surface;
    candidate.reading = input;
    return std::vector<core::Candidate>{candidate};
  };
  std::string error;
  ASSERT_TRUE(RunConversionQualityEvaluation(options, query, &error)) << error;
  const auto report = ipc::json::Parse(ReadText(options.output_path));
  ASSERT_TRUE(report && report->IsObject());
  const auto* config = report->FindObject("config");
  ASSERT_NE(config, nullptr);
  EXPECT_EQ(config->at("dictionary_bundle_sha256").AsString(), "none");
  EXPECT_EQ(config->at("lattice").AsString(), "off");
  const auto* summary = report->FindObject("summary");
  ASSERT_NE(summary, nullptr);
  EXPECT_TRUE(summary->at("latency_p99_ms").IsNumber());
  EXPECT_DOUBLE_EQ(summary->at("top1_accuracy").AsNumber(), 2.0 / 3.0);
  const auto* subsets = report->FindObject("by_subset");
  ASSERT_NE(subsets, nullptr);
  const auto& katakana = subsets->at("katakana").AsObject();
  EXPECT_DOUBLE_EQ(katakana.at("n").AsNumber(), 2.0);
  EXPECT_DOUBLE_EQ(katakana.at("top1_accuracy").AsNumber(), 0.5);

  // A baseline taken with the bundled dictionaries is not comparable with this run.
  const auto baseline = directory.path() / "baseline.json";
  std::string text = ReadText(options.output_path);
  const std::string none = "\"dictionary_bundle_sha256\":\"none\"";
  const auto at = text.find(none);
  ASSERT_NE(at, std::string::npos);
  text.replace(at, none.size(), "\"dictionary_bundle_sha256\":\"" + std::string(64, 'a') + "\"");
  WriteBytes(baseline, text);
  options.baseline_path = baseline;
  EXPECT_FALSE(RunConversionQualityEvaluation(options, query, &error));
  EXPECT_EQ(error, "baseline is incompatible: dictionary_bundle_sha256");
  options.dictionary_bundle_sha256 = std::string(64, 'a');
  options.lattice = "on";
  EXPECT_FALSE(RunConversionQualityEvaluation(options, query, &error));
  EXPECT_EQ(error, "baseline is incompatible: lattice");
#endif
}

TEST(ConversionQualityTest, BaselineWithoutNllCountsAsNllOff) {
#if !defined(_WIN32)
  GTEST_SKIP() << "SHA-256 uses Windows CNG and NFKC uses the Windows Normaliz API";
#else
  ScopedDirectory directory("azookey-conversion-quality-nll");
  const auto data = directory.path() / "bench" / "data" / "eval.jsonl";
  WriteBytes(data,
             "{\"id\":\"a\",\"input\":\"かな\",\"expected\":\"仮名\",\"category\":[\"general\"],"
             "\"provenance\":\"authored\"}\n");
  ConversionQualityOptions options;
  options.eval_path = data;
  options.output_path = directory.path() / "result.json";
  options.iterations = 1;
  const auto query = [](const std::string& input, const std::string&, const std::string&) {
    core::Candidate candidate;
    candidate.surface = "仮名";
    candidate.reading = input;
    return std::vector<core::Candidate>{candidate};
  };
  std::string error;
  ASSERT_TRUE(RunConversionQualityEvaluation(options, query, &error)) << error;
  std::string text = ReadText(options.output_path);
  const auto report = ipc::json::Parse(text);
  ASSERT_TRUE(report && report->IsObject());
  EXPECT_EQ(report->FindObject("config")->at("nll").AsString(), "off");

  // A baseline kept before the nll key existed was taken with NLL off (spec section 14.1).
  const std::string key = "\"nll\":\"off\",";
  const auto at = text.find(key);
  ASSERT_NE(at, std::string::npos);
  text.erase(at, key.size());
  const auto baseline = directory.path() / "baseline.json";
  WriteBytes(baseline, text);
  options.baseline_path = baseline;
  EXPECT_TRUE(RunConversionQualityEvaluation(options, query, &error)) << error;
  options.nll = "on";
  EXPECT_FALSE(RunConversionQualityEvaluation(options, query, &error));
  EXPECT_EQ(error, "baseline is incompatible: nll");
#endif
}

TEST(ConversionQualityTest, ResultWithoutTinyRerankerIsUnchangedAndComparesAsOff) {
#if !defined(_WIN32)
  GTEST_SKIP() << "SHA-256 uses Windows CNG and NFKC uses the Windows Normaliz API";
#else
  ScopedDirectory directory("azookey-conversion-quality-tiny");
  const auto data = directory.path() / "bench" / "data" / "eval.jsonl";
  WriteBytes(data,
             "{\"id\":\"a\",\"input\":\"かな\",\"expected\":\"仮名\",\"category\":[\"general\"],"
             "\"provenance\":\"authored\"}\n");
  ConversionQualityOptions options;
  options.eval_path = data;
  options.output_path = directory.path() / "result.json";
  options.iterations = 1;
  const auto query = [](const std::string& input, const std::string&, const std::string&) {
    core::Candidate candidate;
    candidate.surface = "仮名";
    candidate.reading = input;
    return std::vector<core::Candidate>{candidate};
  };
  std::string error;
  ASSERT_TRUE(RunConversionQualityEvaluation(options, query, &error)) << error;
  const std::string before = ReadText(options.output_path);
  EXPECT_EQ(before.find("tiny_reranker"), std::string::npos);
  const auto baseline = directory.path() / "baseline.json";
  WriteBytes(baseline, before);
  options.baseline_path = baseline;

  auto& run = options.tiny_reranker.emplace();
  run.warmup = 3;
  run.counts = [] {
    TinyRerankTally tally;
    tally.not_applied["disabled"] = 1;
    return std::make_pair(tally, uint64_t{2});
  };
  ASSERT_TRUE(RunConversionQualityEvaluation(options, query, &error)) << error;
  const auto report = ipc::json::Parse(ReadText(options.output_path));
  ASSERT_TRUE(report && report->IsObject());
  EXPECT_EQ(report->FindObject("config")->at("tiny_reranker").AsString(), "off");
  EXPECT_EQ(report->FindObject("config")->at("tiny_reranker_model_sha256").AsString(), "none");
  const auto* node = report->FindObject("tiny_reranker");
  ASSERT_NE(node, nullptr);
  EXPECT_DOUBLE_EQ(node->at("requests").AsNumber(), 2.0);
  EXPECT_DOUBLE_EQ(node->at("applied").AsNumber(), 0.0);
  EXPECT_DOUBLE_EQ(node->at("unlogged").AsNumber(), 1.0);
  EXPECT_DOUBLE_EQ(node->at("warmup").AsNumber(), 3.0);
  EXPECT_DOUBLE_EQ(node->at("not_applied").AsObject().at("disabled").AsNumber(), 1.0);

  const auto model = directory.path() / "model.onnx";
  WriteBytes(model, "synthetic");
  options.tiny_reranker->enabled = true;
  options.tiny_reranker->model_path = model;
  EXPECT_FALSE(RunConversionQualityEvaluation(options, query, &error));
  // The error names only the first key that differs.
  EXPECT_EQ(error, "baseline is incompatible: tiny_reranker");

  options.baseline_path.clear();
  ASSERT_TRUE(RunConversionQualityEvaluation(options, query, &error)) << error;
  WriteBytes(baseline, ReadText(options.output_path));
  options.baseline_path = baseline;
  WriteBytes(model, "another synthetic model");
  EXPECT_FALSE(RunConversionQualityEvaluation(options, query, &error));
  EXPECT_EQ(error, "baseline is incompatible: tiny_reranker_model_sha256");
#endif
}

// Spec section 6.3: summary.fallback_rate is the share of the measured requests the model answered
// with its fallback's candidates, and tiny_reranker.fallback_rate the share of the logged requests
// the reranker did not reorder. A run or a count they mean nothing for has no key.
TEST(ConversionQualityTest, FallbackRatesHaveTheirOwnDenominators) {
#if !defined(_WIN32)
  GTEST_SKIP() << "SHA-256 uses Windows CNG and NFKC uses the Windows Normaliz API";
#else
  ScopedDirectory directory("azookey-conversion-quality-fallback");
  const auto data = directory.path() / "bench" / "data" / "eval.jsonl";
  WriteBytes(data,
             "{\"id\":\"a\",\"input\":\"かな\",\"expected\":\"仮名\",\"category\":[\"general\"],"
             "\"provenance\":\"authored\"}\n"
             "{\"id\":\"b\",\"input\":\"もじ\",\"expected\":\"文字\",\"category\":[\"general\"],"
             "\"provenance\":\"authored\"}\n");
  const auto model = directory.path() / "model.gguf";
  WriteBytes(model, "synthetic");
  ConversionQualityOptions options;
  options.eval_path = data;
  options.output_path = directory.path() / "result.json";
  options.iterations = 2;
  uint64_t calls = 0;
  // The second of the four requests falls back: every request counts, not every case.
  const auto query = [&calls](const std::string&, const std::string&, const std::string&) {
    CandidateQueryResult result;
    result.model_fell_back = ++calls == 2;
    return result;
  };
  std::string error;
  ASSERT_TRUE(RunConversionQualityEvaluation(options, query, &error)) << error;
  auto report = ipc::json::Parse(ReadText(options.output_path));
  ASSERT_TRUE(report && report->IsObject());
  EXPECT_EQ(report->FindObject("summary")->count("fallback_rate"), 0u) << "a run without a model";

  calls = 0;
  options.model = core::PathToUtf8(model);
  ASSERT_TRUE(RunConversionQualityEvaluation(options, query, &error)) << error;
  report = ipc::json::Parse(ReadText(options.output_path));
  ASSERT_TRUE(report && report->IsObject());
  EXPECT_DOUBLE_EQ(report->FindObject("summary")->at("fallback_rate").AsNumber(), 0.25);
  EXPECT_EQ(report->FindObject("by_category")->at("general").AsObject().count("fallback_rate"), 0u);

  auto& run = options.tiny_reranker.emplace();
  run.enabled = true;
  run.model_path = model;
  run.warmup = 3;
  TinyRerankTally tally;
  tally.applied = 3;
  tally.not_applied["timeout"] = 1;
  tally.not_applied["infer_error"] = 1;
  // Seven requests, five with a line: the two without one are not in the rate. The warm-up lines
  // never reach the tally (azookey_conversion_quality_tiny_reranker).
  run.counts = [&tally] { return std::make_pair(tally, uint64_t{7}); };
  ASSERT_TRUE(RunConversionQualityEvaluation(options, query, &error)) << error;
  report = ipc::json::Parse(ReadText(options.output_path));
  ASSERT_TRUE(report && report->IsObject());
  EXPECT_DOUBLE_EQ(report->FindObject("tiny_reranker")->at("fallback_rate").AsNumber(), 0.4);

  // Off: every line says disabled, so there is no rate.
  options.tiny_reranker->enabled = false;
  ASSERT_TRUE(RunConversionQualityEvaluation(options, query, &error)) << error;
  report = ipc::json::Parse(ReadText(options.output_path));
  ASSERT_TRUE(report && report->IsObject());
  EXPECT_EQ(report->FindObject("tiny_reranker")->count("fallback_rate"), 0u);

  // On, but no measured request wrote a line.
  options.tiny_reranker->enabled = true;
  tally = {};
  ASSERT_TRUE(RunConversionQualityEvaluation(options, query, &error)) << error;
  report = ipc::json::Parse(ReadText(options.output_path));
  ASSERT_TRUE(report && report->IsObject());
  EXPECT_EQ(report->FindObject("tiny_reranker")->count("fallback_rate"), 0u);
#endif
}

// Spec section 6.3: summary.timeout_rate is the share of the measured requests whose model
// conversion stopped at its deadline, and a run in which the model never decoded has none.
TEST(ConversionQualityTest, TimeoutRateCountsTheRequestsCutAtTheDeadline) {
#if !defined(_WIN32)
  GTEST_SKIP() << "SHA-256 uses Windows CNG and NFKC uses the Windows Normaliz API";
#else
  ScopedDirectory directory("azookey-conversion-quality-timeout");
  const auto data = directory.path() / "bench" / "data" / "eval.jsonl";
  WriteBytes(data,
             "{\"id\":\"a\",\"input\":\"かな\",\"expected\":\"仮名\",\"category\":[\"general\"],"
             "\"provenance\":\"authored\"}\n"
             "{\"id\":\"b\",\"input\":\"もじ\",\"expected\":\"文字\",\"category\":[\"general\"],"
             "\"provenance\":\"authored\"}\n");
  const auto model = directory.path() / "model.gguf";
  WriteBytes(model, "synthetic");
  ConversionQualityOptions options;
  options.eval_path = data;
  options.output_path = directory.path() / "result.json";
  options.iterations = 2;
  uint64_t calls = 0;
  // Which of the four requests falls back, is cut at the deadline and ran a decode.
  std::array<bool, 4> fell_back{};
  std::array<bool, 4> cut{};
  std::array<bool, 4> decoded{};
  const auto query = [&](const std::string&, const std::string&, const std::string&) {
    CandidateQueryResult result;
    result.model_fell_back = fell_back[calls % 4];
    result.model_deadline_exceeded = cut[calls % 4];
    result.model_decoded = decoded[calls % 4];
    ++calls;
    return result;
  };
  std::string error;
  const auto summary_of = [&]() -> ipc::json::Object {
    calls = 0;
    EXPECT_TRUE(RunConversionQualityEvaluation(options, query, &error)) << error;
    const auto report = ipc::json::Parse(ReadText(options.output_path));
    if (!report || !report->IsObject()) return {};
    EXPECT_EQ(report->FindObject("by_category")->at("general").AsObject().count("timeout_rate"),
              0u);
    return *report->FindObject("summary");
  };

  // A cut beam (second), a deadline fallback (third) and a degraded answer (fourth).
  fell_back = {false, false, true, true};
  cut = {false, true, true, false};
  decoded = {true, true, true, false};
  EXPECT_EQ(summary_of().count("timeout_rate"), 0u) << "a run without a model";

  options.model = core::PathToUtf8(model);
  auto summary = summary_of();
  ASSERT_EQ(summary.count("timeout_rate"), 1u);
  EXPECT_DOUBLE_EQ(summary.at("timeout_rate").AsNumber(), 0.5);
  EXPECT_DOUBLE_EQ(summary.at("fallback_rate").AsNumber(), 0.5);

  // Every answer is a deadline fallback: the deadline was measured.
  fell_back = {true, true, true, true};
  cut = {true, true, true, true};
  decoded = {true, true, true, true};
  summary = summary_of();
  ASSERT_EQ(summary.count("timeout_rate"), 1u);
  EXPECT_DOUBLE_EQ(summary.at("timeout_rate").AsNumber(), 1.0);

  // The model decoded nothing (a build without llama.cpp): no rate, not 0.
  cut = {};
  decoded = {};
  summary = summary_of();
  EXPECT_EQ(summary.count("timeout_rate"), 0u);
  EXPECT_DOUBLE_EQ(summary.at("fallback_rate").AsNumber(), 1.0);

  // A symbol passthrough answers without the model and without falling back: still no decode.
  fell_back = {false, true, true, true};
  summary = summary_of();
  EXPECT_EQ(summary.count("timeout_rate"), 0u);

  // A model that answered within every deadline has a rate of 0.
  fell_back = {};
  decoded = {true, true, true, true};
  summary = summary_of();
  ASSERT_EQ(summary.count("timeout_rate"), 1u);
  EXPECT_DOUBLE_EQ(summary.at("timeout_rate").AsNumber(), 0.0);
#endif
}

// A result kept before summary.timeout_rate is still a baseline, and the rate is not compared
// with a baseline that has it either.
TEST(ConversionQualityTest, BaselineWithoutTimeoutRateStillCompares) {
#if !defined(_WIN32)
  GTEST_SKIP() << "SHA-256 uses Windows CNG and NFKC uses the Windows Normaliz API";
#else
  ScopedDirectory directory("azookey-conversion-quality-timeout-baseline");
  const auto data = directory.path() / "bench" / "data" / "eval.jsonl";
  WriteBytes(data,
             "{\"id\":\"a\",\"input\":\"かな\",\"expected\":\"仮名\",\"category\":[\"general\"],"
             "\"provenance\":\"authored\"}\n");
  const auto model = directory.path() / "model.gguf";
  WriteBytes(model, "synthetic");
  ConversionQualityOptions options;
  options.eval_path = data;
  options.model = core::PathToUtf8(model);
  options.output_path = directory.path() / "result.json";
  options.iterations = 1;
  const auto query = [](const std::string&, const std::string&, const std::string&) {
    CandidateQueryResult result;
    result.model_deadline_exceeded = true;
    result.model_decoded = true;
    return result;
  };
  std::string error;
  ASSERT_TRUE(RunConversionQualityEvaluation(options, query, &error)) << error;
  auto report = ipc::json::Parse(ReadText(options.output_path));
  ASSERT_TRUE(report && report->IsObject());
  ASSERT_EQ(report->FindObject("summary")->count("timeout_rate"), 1u);
  const auto newer = directory.path() / "newer.json";
  WriteBytes(newer, ReadText(options.output_path));
  auto older = report->AsObject();
  auto older_summary = *report->FindObject("summary");
  older_summary.erase("timeout_rate");
  older.insert_or_assign("summary", ipc::json::Value(std::move(older_summary)));
  const auto baseline = directory.path() / "baseline.json";
  WriteBytes(baseline, ipc::json::Stringify(ipc::json::Value(std::move(older))));

  for (const auto& path : {baseline, newer}) {
    options.baseline_path = path;
    ASSERT_TRUE(RunConversionQualityEvaluation(options, query, &error)) << error;
    report = ipc::json::Parse(ReadText(options.output_path));
    ASSERT_TRUE(report && report->IsObject());
    const auto* diff = report->FindObject("diff_vs_baseline");
    ASSERT_TRUE(diff);
    EXPECT_EQ(diff->count("top1_accuracy"), 1u);
    EXPECT_EQ(diff->count("timeout_rate"), 0u);
  }
#endif
}

TEST(ConversionQualityTest, BaselineWithoutTheStageTwoAndProbeKeysCountsAsTheirDefaults) {
#if !defined(_WIN32)
  GTEST_SKIP() << "SHA-256 uses Windows CNG and NFKC uses the Windows Normaliz API";
#else
  ScopedDirectory directory("azookey-conversion-quality-stage-two");
  const auto data = directory.path() / "bench" / "data" / "eval.jsonl";
  WriteBytes(data,
             "{\"id\":\"a\",\"input\":\"かな\",\"expected\":\"仮名\",\"category\":[\"general\"],"
             "\"provenance\":\"authored\"}\n");
  ConversionQualityOptions options;
  options.eval_path = data;
  options.output_path = directory.path() / "result.json";
  options.iterations = 1;
  const auto query = [](const std::string& input, const std::string&, const std::string&) {
    core::Candidate candidate;
    candidate.surface = "仮名";
    candidate.reading = input;
    return std::vector<core::Candidate>{candidate};
  };
  std::string error;
  ASSERT_TRUE(RunConversionQualityEvaluation(options, query, &error)) << error;
  std::string text = ReadText(options.output_path);
  const auto report = ipc::json::Parse(text);
  ASSERT_TRUE(report && report->IsObject());
  const auto* config = report->FindObject("config");
  ASSERT_NE(config, nullptr);
  EXPECT_EQ(config->at("lattice_with_model").AsString(), "off");
  EXPECT_EQ(config->at("nll_breaker").AsString(), "product");
  EXPECT_EQ(config->at("first_clause_probe").AsString(), "off");

  // A baseline kept before these keys existed ran without stage 2 and the first-clause probe, and
  // with the product breaker (spec section 14.1).
  for (const std::string key : {"\"lattice_with_model\":\"off\",", "\"nll_breaker\":\"product\",",
                                "\"first_clause_probe\":\"off\","}) {
    const auto at = text.find(key);
    ASSERT_NE(at, std::string::npos) << key;
    text.erase(at, key.size());
  }
  const auto baseline = directory.path() / "baseline.json";
  WriteBytes(baseline, text);
  options.baseline_path = baseline;
  EXPECT_TRUE(RunConversionQualityEvaluation(options, query, &error)) << error;
  options.lattice_with_model = "k=2;band=best";
  EXPECT_FALSE(RunConversionQualityEvaluation(options, query, &error));
  EXPECT_EQ(error, "baseline is incompatible: lattice_with_model");
  options.lattice_with_model = "off";
  options.nll_breaker = "per_request";
  EXPECT_FALSE(RunConversionQualityEvaluation(options, query, &error));
  EXPECT_EQ(error, "baseline is incompatible: nll_breaker");
  options.nll_breaker = "product";
  options.first_clause_probe = "on";
  EXPECT_FALSE(RunConversionQualityEvaluation(options, query, &error));
  EXPECT_EQ(error, "baseline is incompatible: first_clause_probe");
#endif
}

TEST(ConversionQualityTest, TypoModesPassRawKeysAndCountCorrectionsInFirstPlace) {
#if !defined(_WIN32)
  GTEST_SKIP() << "SHA-256 uses Windows CNG and NFKC uses the Windows Normaliz API";
#else
  ScopedDirectory directory("azookey-conversion-quality-typo");
  const auto data = directory.path() / "bench" / "data" / "typo_eval.jsonl";
  const auto line = [](std::string_view id, std::string_view keys, std::string_view observed,
                       std::string_view intended, std::string_view expected,
                       std::string_view type) {
    const bool clean = type == "null";
    return "{\"id\":\"" + std::string(id) + "\",\"raw_keys\":\"" + std::string(keys) +
           "\",\"observed_reading\":\"" + std::string(observed) + "\",\"intended_reading\":\"" +
           std::string(intended) + "\",\"expected_surface\":\"" + std::string(expected) +
           "\",\"typo_type\":" + (clean ? "null" : "\"" + std::string(type) + "\"") +
           ",\"category\":[\"" + (clean ? "typo_clean" : "typo") +
           "\"],\"provenance\":\"authored\"}\n";
  };
  WriteBytes(data, line("t1", "taberi", "たべり", "たべる", "食べる", "adjacent_key") +
                       line("c1", "taberu", "たべる", "たべる", "食べる", "null") +
                       line("c2", "kaku", "かく", "かく", "書く", "null") +
                       line("c3", "kau", "かう", "かう", "買う", "null"));
  std::vector<std::string> raw_keys;
  const auto query = [&raw_keys](const std::string& input, const std::string&,
                                 const std::string& keys) {
    raw_keys.push_back(keys);
    const auto make = [&input](std::string surface, bool corrected) {
      core::Candidate candidate;
      candidate.surface = std::move(surface);
      candidate.reading = input;
      if (corrected) candidate.debug_info = std::string(kTypoCorrectionDebugInfo);
      return candidate;
    };
    CandidateQueryResult result;
    if (input == "たべり") {
      result.candidates = {make("食べる", true), make("たべり", false)};
    } else if (input == "たべる") {
      result.candidates = {make("食べる", false), make("食べる。", true)};
    } else if (input == "かく") {
      // The conversion ran on another reading: every candidate is a correction.
      result.candidates = {make("書く", false)};
      result.corrected_reading = "かくう";
    } else {
      // A correction in first place that pushes the expected surface out.
      result.candidates = {make("飼う", true)};
    }
    return result;
  };
  ConversionQualityOptions options;
  options.eval_path = data;
  options.output_path = directory.path() / "rank.json";
  options.per_case_path = directory.path() / "rank.jsonl";
  options.iterations = 1;
  options.typo_mode = "rank";
  std::string error;
  ASSERT_TRUE(RunConversionQualityEvaluation(options, query, &error)) << error;
  EXPECT_EQ(raw_keys, (std::vector<std::string>{"taberi", "taberu", "kaku", "kau"}));
  const auto rank = ipc::json::Parse(ReadText(options.output_path));
  ASSERT_TRUE(rank && rank->IsObject());
  EXPECT_EQ(rank->FindObject("config")->at("typo_correction_mode").AsString(), "rank");
  const auto& rank_summary = *rank->FindObject("summary");
  EXPECT_DOUBLE_EQ(rank_summary.at("typo_correction_top1_accuracy").AsNumber(), 1.0);
  EXPECT_DOUBLE_EQ(rank_summary.at("typo_correction_top5_accuracy").AsNumber(), 1.0);
  EXPECT_DOUBLE_EQ(rank_summary.at("typo_false_positive_rate").AsNumber(), 2.0 / 3.0);
  // Spec section 4.3.1 measures the overcorrection under aggressive only.
  EXPECT_DOUBLE_EQ(rank_summary.at("typo_overcorrection_rate").AsNumber(), 0.0);
  // Only the first candidate counts: c1's second one is a correction.
  const auto per_case = ReadText(options.per_case_path);
  for (const auto& [id, corrected] : {std::pair{"t1", true}, std::pair{"c1", false},
                                      std::pair{"c2", true}, std::pair{"c3", true}}) {
    const auto at = per_case.find("\"id\":\"" + std::string(id) + "\"");
    ASSERT_NE(at, std::string::npos) << id;
    const auto flag = per_case.find("\"typo_corrected\":", at);
    ASSERT_NE(flag, std::string::npos) << id;
    EXPECT_EQ(per_case.compare(flag + 17, corrected ? 4 : 5, corrected ? "true" : "false"), 0)
        << id;
  }

  // Each mode keeps its own baseline (spec section 14.1).
  options.typo_mode = "aggressive";
  options.output_path = directory.path() / "aggressive.json";
  options.per_case_path.clear();
  options.baseline_path = directory.path() / "rank.json";
  EXPECT_FALSE(RunConversionQualityEvaluation(options, query, &error));
  EXPECT_EQ(error, "baseline is incompatible: typo_correction_mode");
  options.baseline_path.clear();
  ASSERT_TRUE(RunConversionQualityEvaluation(options, query, &error)) << error;
  const auto aggressive = ipc::json::Parse(ReadText(options.output_path));
  ASSERT_TRUE(aggressive && aggressive->IsObject());
  EXPECT_DOUBLE_EQ(aggressive->FindObject("summary")->at("typo_overcorrection_rate").AsNumber(),
                   1.0 / 3.0);

  options.typo_mode = "auto_replace";
  EXPECT_FALSE(RunConversionQualityEvaluation(options, query, &error));
  EXPECT_EQ(error, "--typo-mode must be off, suggest, rank or aggressive");
#endif
}

// DEV-2233 (spec section 7): the empty-store run writes the snapshot of the expected words'
// patterns, and a learned-store run splits the typo cases by whether the store learned theirs.
TEST(ConversionQualityTest, LearnedTypoStoreWritesSnapshotsAndSplitsTypoCases) {
#if !defined(_WIN32)
  GTEST_SKIP() << "SHA-256 uses Windows CNG and NFKC uses the Windows Normaliz API";
#else
  ScopedDirectory directory("azookey-conversion-quality-typo-snapshot");
  const auto data = directory.path() / "bench" / "data" / "typo_eval.jsonl";
  WriteBytes(data,
             "{\"id\":\"t1\",\"raw_keys\":\"taberi\",\"observed_reading\":\"たべり\","
             "\"intended_reading\":\"たべる\",\"expected_surface\":\"食べる\","
             "\"typo_type\":\"adjacent_key\",\"category\":[\"typo\"],\"provenance\":\"authored\"}\n"
             "{\"id\":\"t2\",\"raw_keys\":\"kaidai\",\"observed_reading\":\"かいだい\","
             "\"intended_reading\":\"かいさい\",\"expected_surface\":\"開催\","
             "\"typo_type\":\"adjacent_key\",\"category\":[\"typo\"],\"provenance\":\"authored\"}\n"
             "{\"id\":\"c1\",\"raw_keys\":\"taberu\",\"observed_reading\":\"たべる\","
             "\"intended_reading\":\"たべる\",\"expected_surface\":\"食べる\",\"typo_type\":null,"
             "\"category\":[\"typo_clean\"],\"provenance\":\"authored\"}\n");
  const auto query = [](const std::string& input, const std::string&, const std::string&) {
    const auto candidate = [&input](std::string surface) {
      core::Candidate made;
      made.surface = std::move(surface);
      made.reading = input;
      return made;
    };
    const auto word = [](std::string surface, std::string reading, std::string observed,
                         std::string intended, bool shown) {
      return TypoWordObservation{std::move(surface),  std::move(reading),  "adjacent_key",
                                 std::move(observed), std::move(intended), shown};
    };
    CandidateQueryResult result;
    if (input == "たべり") {
      result.candidates = {candidate("たべり"), candidate("食べる")};
      // The shown word of the intended reading wins over an unshown one of another reading.
      result.typo_words = {word("食べる", "たべれ", "i_sub_e", "e_sub_i", false),
                           word("食べる", "たべる", "i_sub_u", "u_sub_i", true)};
    } else if (input == "かいだい") {
      result.candidates = {candidate("解題")};
      result.typo_words = {word("開催", "かいさい", "d_sub_s", "s_sub_d", false)};
    } else {
      result.candidates = {candidate("食べる")};
      result.typo_words = {word("食べり", "たべり", "u_sub_i", "i_sub_u", false)};
    }
    return result;
  };
  ConversionQualityOptions options;
  options.eval_path = data;
  options.output_path = directory.path() / "build.json";
  options.iterations = 1;
  options.typo_mode = "rank";
  options.typo_snapshot_build_path = directory.path() / "snapshot.jsonl";
  options.typo_snapshot_reference_epoch_sec = 1'800'000'000;
  std::string error;
  ASSERT_TRUE(RunConversionQualityEvaluation(options, query, &error)) << error;
  const auto snapshot = ReadTypoSnapshot(options.typo_snapshot_build_path);
  EXPECT_EQ(snapshot.reference_epoch_sec, 1'800'000'000u);
  EXPECT_EQ(snapshot.eval_dataset_sha256, EvaluationDatasetSha256(data));
  ASSERT_EQ(snapshot.rows.size(), 2u);  // the clean case gives no row
  EXPECT_EQ(snapshot.rows[0].id, "t1");
  EXPECT_EQ(snapshot.rows[0].observed_pattern, "i_sub_u");
  EXPECT_EQ(snapshot.rows[0].corrected_reading, "たべる");
  EXPECT_TRUE(snapshot.rows[0].reachable);
  EXPECT_EQ(snapshot.rows[1].id, "t2");
  EXPECT_FALSE(snapshot.rows[1].reachable);
  // The empty-store result carries the defaults of the new keys.
  auto text = ReadText(options.output_path);
  const auto built = ipc::json::Parse(text);
  ASSERT_TRUE(built && built->IsObject());
  EXPECT_EQ(built->FindObject("config")->at("typo_learning").AsString(), "none");
  EXPECT_EQ(built->FindObject("config")->at("typo_guards").AsString(), "default");
  EXPECT_EQ(built->FindObject("by_subset")->find("typo_learned"),
            built->FindObject("by_subset")->end());

  // A baseline kept before the keys existed counts as the empty store with the default guards.
  // The keys sort last in config, so each follows a comma.
  for (const std::string key : {",\"typo_guards\":\"default\"", ",\"typo_learning\":\"none\""}) {
    const auto at = text.find(key);
    ASSERT_NE(at, std::string::npos) << key;
    text.erase(at, key.size());
  }
  WriteBytes(directory.path() / "baseline.json", text);
  options.typo_snapshot_build_path.clear();
  options.output_path = directory.path() / "empty.json";
  options.baseline_path = directory.path() / "baseline.json";
  EXPECT_TRUE(RunConversionQualityEvaluation(options, query, &error)) << error;
  options.typo_guards = "min_count=1;ranking=0.7;top=0.9";
  EXPECT_FALSE(RunConversionQualityEvaluation(options, query, &error));
  EXPECT_EQ(error, "baseline is incompatible: typo_guards");
  options.typo_guards = "default";
  options.baseline_path.clear();

  options.typo_snapshot = true;
  options.learning_state = "sha256:" + std::string(64, 'b');
  options.typo_learning = "snapshot=sha256:x;rows=reachable";
  options.typo_learned_pattern_keys = {TypoPatternKey("adjacent_key", "i_sub_u", "u_sub_i")};
  options.typo_learned_case_ids = {"t1"};
  options.output_path = directory.path() / "learned.json";
  options.per_case_path = directory.path() / "learned.jsonl";
  ASSERT_TRUE(RunConversionQualityEvaluation(options, query, &error)) << error;
  const auto learned = ipc::json::Parse(ReadText(options.output_path));
  ASSERT_TRUE(learned && learned->IsObject());
  EXPECT_EQ(learned->FindObject("config")->at("typo_learning").AsString(),
            "snapshot=sha256:x;rows=reachable");
  EXPECT_DOUBLE_EQ(learned->FindObject("summary")->at("typo_store_hit_cases").AsNumber(), 1.0);
  const auto& subsets = *learned->FindObject("by_subset");
  const auto& learned_subset = subsets.at("typo_learned").AsObject();
  EXPECT_DOUBLE_EQ(learned_subset.at("n").AsNumber(), 1.0);
  EXPECT_DOUBLE_EQ(learned_subset.at("typo_correction_top5_accuracy").AsNumber(), 1.0);
  EXPECT_DOUBLE_EQ(learned_subset.at("typo_correction_top1_accuracy").AsNumber(), 0.0);
  const auto& unlearned_subset = subsets.at("typo_unlearned").AsObject();
  EXPECT_DOUBLE_EQ(unlearned_subset.at("n").AsNumber(), 1.0);
  EXPECT_DOUBLE_EQ(unlearned_subset.at("typo_correction_top5_accuracy").AsNumber(), 0.0);
  const auto per_case = ReadText(options.per_case_path);
  EXPECT_NE(per_case.find("\"id\":\"t1\",\"intended_reading\":\"たべる\","), std::string::npos);
  EXPECT_NE(per_case.find("\"typo_learned\":true"), std::string::npos);
  EXPECT_NE(per_case.find("\"typo_learned\":false"), std::string::npos);
  EXPECT_NE(per_case.find("\"typo_store_hit\":true"), std::string::npos);

  // A store none of whose patterns any hypothesis makes measures nothing it claims to.
  options.typo_learned_pattern_keys = {TypoPatternKey("adjacent_key", "q_sub_w", "w_sub_q")};
  EXPECT_FALSE(RunConversionQualityEvaluation(options, query, &error));
  EXPECT_EQ(error, "no case met a pattern of the typo snapshot");
  options.typo_mode = "suggest";
  EXPECT_FALSE(RunConversionQualityEvaluation(options, query, &error));
  EXPECT_EQ(error,
            "--typo-snapshot, --typo-snapshot-build and --typo-min-* require --eval and "
            "--typo-mode rank or aggressive");
#endif
}

// DEV-2308 (neural-reranker-nll-spec section B13): a --typo-hyp-nll run records its key, counts
// where the intended reading's word stood among the typo cases' hypothesis words, and writes the
// per-case ranks; a run without it writes neither, and the two runs are not compatible.
TEST(ConversionQualityTest, TypoHypothesisNllRunReportsTheIntendedWordsRanks) {
#if !defined(_WIN32)
  GTEST_SKIP() << "SHA-256 uses Windows CNG and NFKC uses the Windows Normaliz API";
#else
  ScopedDirectory directory("azookey-conversion-quality-typo-hyp-nll");
  const auto data = directory.path() / "bench" / "data" / "typo_eval.jsonl";
  WriteBytes(data,
             "{\"id\":\"t1\",\"raw_keys\":\"taberi\",\"observed_reading\":\"たべり\","
             "\"intended_reading\":\"たべる\",\"expected_surface\":\"食べる\","
             "\"typo_type\":\"adjacent_key\",\"category\":[\"typo\"],\"provenance\":\"authored\"}\n"
             "{\"id\":\"t2\",\"raw_keys\":\"kaidai\",\"observed_reading\":\"かいだい\","
             "\"intended_reading\":\"かいさい\",\"expected_surface\":\"開催\","
             "\"typo_type\":\"adjacent_key\",\"category\":[\"typo\"],\"provenance\":\"authored\"}\n"
             "{\"id\":\"c1\",\"raw_keys\":\"taberu\",\"observed_reading\":\"たべる\","
             "\"intended_reading\":\"たべる\",\"expected_surface\":\"食べる\",\"typo_type\":null,"
             "\"category\":[\"typo_clean\"],\"provenance\":\"authored\"}\n");
  bool observe = false;
  const auto query = [&observe](const std::string& input, const std::string&, const std::string&) {
    core::Candidate first;
    first.surface = "候補";
    first.reading = input;
    CandidateQueryResult result;
    result.candidates = {first};
    if (!observe) return result;
    using Word = TypoHypothesisNllDiagnostic::Word;
    TypoHypothesisNllDiagnostic diagnostic;
    if (input == "たべり") {
      // たべる is the third eligible word, and NLL puts it first.
      diagnostic.reason = "applied";
      diagnostic.latency_ms = 12.0;
      diagnostic.words = {Word{"たべれ", false, false, true, true},
                          Word{"たばり", false, false, true, true},
                          Word{"たべる", false, false, true, true}};
      diagnostic.reordered = {2, 0, 1};
    } else if (input == "かいだい") {
      diagnostic.reason = "budget_exceeded";
      diagnostic.latency_ms = 31.0;
      diagnostic.words = {Word{"かいさい", true, false, false, false}};
    } else {
      diagnostic.reason = "no_target";
      diagnostic.words = {Word{"たべり", false, false, true, true}};
    }
    result.typo_hyp_nll = std::move(diagnostic);
    return result;
  };
  ConversionQualityOptions options;
  options.eval_path = data;
  options.iterations = 1;
  options.typo_mode = "rank";
  options.output_path = directory.path() / "off.json";
  std::string error;
  ASSERT_TRUE(RunConversionQualityEvaluation(options, query, &error)) << error;
  const auto off = ipc::json::Parse(ReadText(options.output_path));
  ASSERT_TRUE(off && off->IsObject());
  EXPECT_EQ(off->FindObject("config")->at("typo_hyp_nll").AsString(), "off");
  EXPECT_EQ(off->AsObject().find("typo_hyp_nll"), off->AsObject().end());

  observe = true;
  options.typo_hyp_nll = "typed;n=8;budget=30";
  options.output_path = directory.path() / "on.json";
  options.per_case_path = directory.path() / "on.jsonl";
  ASSERT_TRUE(RunConversionQualityEvaluation(options, query, &error)) << error;
  const auto on = ipc::json::Parse(ReadText(options.output_path));
  ASSERT_TRUE(on && on->IsObject());
  EXPECT_EQ(on->FindObject("config")->at("typo_hyp_nll").AsString(), "typed;n=8;budget=30");
  const auto* block = on->FindObject("typo_hyp_nll");
  ASSERT_NE(block, nullptr);
  // The clean case is not counted.
  EXPECT_DOUBLE_EQ(block->at("n").AsNumber(), 2.0);
  const auto& reasons = block->at("reasons").AsObject();
  EXPECT_DOUBLE_EQ(reasons.at("applied").AsNumber(), 1.0);
  EXPECT_DOUBLE_EQ(reasons.at("budget_exceeded").AsNumber(), 1.0);
  EXPECT_EQ(reasons.find("no_target"), reasons.end());
  const auto& intended = block->at("intended").AsObject();
  EXPECT_DOUBLE_EQ(intended.at("eligible_top3").AsNumber(), 1.0);
  EXPECT_DOUBLE_EQ(intended.at("eligible_any").AsNumber(), 1.0);
  EXPECT_DOUBLE_EQ(intended.at("shown").AsNumber(), 1.0);
  EXPECT_DOUBLE_EQ(intended.at("none").AsNumber(), 0.0);
  const auto& applied = block->at("applied_intended").AsObject();
  EXPECT_DOUBLE_EQ(applied.at("n").AsNumber(), 1.0);
  EXPECT_DOUBLE_EQ(applied.at("first_before").AsNumber(), 0.0);
  EXPECT_DOUBLE_EQ(applied.at("first_after").AsNumber(), 1.0);
  EXPECT_DOUBLE_EQ(applied.at("rank_up").AsNumber(), 1.0);
  EXPECT_DOUBLE_EQ(block->at("latency_p95_ms").AsNumber(), 12.0);
  const auto per_case = ReadText(options.per_case_path);
  EXPECT_NE(per_case.find("\"typo_hyp_nll\":{\"intended_eligible_rank\":3,"
                          "\"intended_target_rank_after\":1,\"intended_target_rank_before\":3,"),
            std::string::npos);

  // Not comparable with the run without it.
  options.baseline_path = directory.path() / "off.json";
  options.output_path = directory.path() / "against_off.json";
  options.per_case_path.clear();
  EXPECT_FALSE(RunConversionQualityEvaluation(options, query, &error));
  EXPECT_EQ(error, "baseline is incompatible: typo_hyp_nll");
#endif
}

TEST(ConversionQualityTest, ValidatesTheLearnedTypoStoreOptions) {
  ConversionQualityOptions options;
  options.eval_path = "typo_eval.jsonl";
  options.typo_mode = "rank";
  const auto rejects = [](const ConversionQualityOptions& candidate, bool personal_eval,
                          const std::string& message) {
    try {
      ValidateTypoLearningOptions(candidate, personal_eval);
      ADD_FAILURE() << "accepted: " << message;
    } catch (const std::invalid_argument& ex) {
      EXPECT_EQ(std::string(ex.what()), message);
    }
  };
  const std::string needs_rank =
      "--typo-snapshot, --typo-snapshot-build and --typo-min-* require --eval and "
      "--typo-mode rank or aggressive";

  // The empty store with no option, and a learned store in rank or aggressive, pass.
  EXPECT_NO_THROW(ValidateTypoLearningOptions(options, false));
  auto learned = options;
  learned.typo_snapshot = true;
  learned.typo_learn_given = true;
  EXPECT_NO_THROW(ValidateTypoLearningOptions(learned, false));
  learned.typo_mode = "aggressive";
  EXPECT_NO_THROW(ValidateTypoLearningOptions(learned, false));

  // --typo-learn-* without a snapshot.
  auto learn_only = options;
  learn_only.typo_learn_given = true;
  rejects(learn_only, false, "--typo-learn-* require --typo-snapshot");

  // A snapshot, a build or a guard override outside rank and aggressive, without --eval, or
  // with --personal-eval.
  auto guards = options;
  guards.typo_guard_override = true;
  guards.typo_min_confidence_for_ranking = 0.7;
  guards.typo_min_confidence_for_top_candidate = 0.9;
  EXPECT_NO_THROW(ValidateTypoLearningOptions(guards, false));
  auto build = options;
  build.typo_snapshot_build_path = "snapshot.jsonl";
  EXPECT_NO_THROW(ValidateTypoLearningOptions(build, false));
  for (const auto& candidate : {learned, guards, build}) {
    for (const std::string mode : {"off", "suggest"}) {
      auto other_mode = candidate;
      other_mode.typo_mode = mode;
      rejects(other_mode, false, needs_rank);
    }
    auto no_eval = candidate;
    no_eval.eval_path.clear();
    rejects(no_eval, false, needs_rank);
    rejects(candidate, true, needs_rank);
  }

  // A snapshot and a build at once.
  auto both = learned;
  both.typo_snapshot_build_path = "snapshot.jsonl";
  rejects(both, false, "--typo-snapshot-build runs on the empty store");

  // The confidence thresholds keep 0 < ranking < top <= 1.
  const std::string order =
      "--typo-min-confidence-ranking and --typo-min-confidence-top must keep "
      "0 < ranking < top <= 1";
  for (const auto& [ranking, top] :
       {std::pair{0.9, 0.9}, std::pair{0.95, 0.9}, std::pair{0.0, 0.9}, std::pair{0.7, 1.01}}) {
    auto bad = guards;
    bad.typo_min_confidence_for_ranking = ranking;
    bad.typo_min_confidence_for_top_candidate = top;
    rejects(bad, false, order);
  }
  auto edge = guards;
  edge.typo_min_confidence_for_top_candidate = 1.0;
  EXPECT_NO_THROW(ValidateTypoLearningOptions(edge, false));
  // The thresholds are read only with an override.
  auto unread = options;
  unread.typo_min_confidence_for_ranking = 0.95;
  EXPECT_NO_THROW(ValidateTypoLearningOptions(unread, false));
}

}  // namespace
}  // namespace azookey::bench
