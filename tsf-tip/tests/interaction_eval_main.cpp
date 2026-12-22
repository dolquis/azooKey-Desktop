// azookey_interaction_eval: the operation test of
// docs/conversion-quality-benchmark-spec.md section 16.5 on the evaluation data.
//
//   azookey_interaction_eval --data bench/data/interaction_eval.jsonl
//     --dict-dir <dir> [--model <gguf>] --output <json>
//
// Exit codes: 0 every sentence was measured, 1 some failed (the report names
// them), 2 the run could not start or the report could not be written.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <gtest/gtest.h>

#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#include "../../bench/ConversionQuality.h"
#include "BenchmarkCommit.h"
#include "InteractionDriver.h"
#include "azookey/learning/Sha256.h"

namespace {

namespace json = azookey::ipc::json;
using namespace azookey::tsf::test;

std::map<std::wstring, std::filesystem::path> ParseArguments(int argc, wchar_t** argv) {
  std::map<std::wstring, std::filesystem::path> arguments;
  for (int i = 1; i < argc; i += 2) {
    const std::wstring name = argv[i];
    if (name != L"--data" && name != L"--dict-dir" && name != L"--model" && name != L"--output")
      throw std::invalid_argument("an unknown argument");
    if (i + 1 == argc || !*argv[i + 1]) throw std::invalid_argument("an argument without a value");
    if (!arguments.emplace(name, argv[i + 1]).second)
      throw std::invalid_argument("an argument is given twice");
  }
  if (!arguments.contains(L"--data") || !arguments.contains(L"--dict-dir") ||
      !arguments.contains(L"--output"))
    throw std::invalid_argument("--data, --dict-dir and --output are required");
  return arguments;
}

std::string FileSha256(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  std::string bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
  if (!file) throw std::runtime_error("cannot read the model");
  return azookey::learning::Sha256Hex(bytes);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  int test_argc = 1;
  // The key state guard reports through GoogleTest, which this program reads at
  // the end; no test is registered or run.
  ::testing::InitGoogleTest(&test_argc, argv);
  try {
    const auto arguments = ParseArguments(argc, argv);
    const auto& data = arguments.at(L"--data");
    InteractionHostOptions host_options;
    host_options.dictionary_directory = arguments.at(L"--dict-dir");
    if (const auto model = arguments.find(L"--model"); model != arguments.end())
      host_options.model = model->second;

    const auto cases = LoadInteractionCases(data);
    const azookey::bench::ConversionQualityOptions defaults;
    json::Object config = {
        {"batch_size", static_cast<uint64_t>(defaults.batch_size)},
        {"beam_width", static_cast<uint64_t>(defaults.beam_width)},
        {"build_config", std::string(AZOOKEY_BENCH_CONFIG)},
        {"build_id", std::string(AZOOKEY_BENCH_COMMIT)},
        {"category_filter", defaults.category},
        {"decode", defaults.decode},
        {"dictionary_bundle_sha256",
         azookey::bench::DictionaryBundleSha256(host_options.dictionary_directory)},
        {"eval_dataset_sha256", azookey::bench::EvaluationDatasetSha256(data)},
        {"eval_source", "bundled"},
        {"first_clause_probe", defaults.first_clause_probe},
        {"host_version", defaults.host_version},
        {"learning_state", defaults.learning_state},
        {"max_new_tokens", static_cast<uint64_t>(defaults.max_new_tokens)},
        {"model", "fallback"},
        {"model_sha256", ""},
        {"n_best", static_cast<uint64_t>(defaults.n_best)},
        {"nll_breaker", defaults.nll_breaker},
        {"profile_sha256", defaults.profile_sha256},
        {"prompt_template_version", static_cast<uint64_t>(defaults.prompt_template_version)},
        {"typo_guards", defaults.typo_guards},
        {"typo_hyp_nll", defaults.typo_hyp_nll},
        {"typo_learning", defaults.typo_learning},
    };

    InteractionHost host(host_options);
    for (auto& [key, value] : host.EngineKeys()) config.insert_or_assign(key, value);
    config.emplace("settings_overrides", host.SettingsOverrides());
    if (!host_options.model.empty()) {
      const auto name = host_options.model.filename().u8string();
      config.insert_or_assign("model",
                              std::string(reinterpret_cast<const char*>(name.data()), name.size()));
      config.insert_or_assign("model_sha256", FileSha256(host_options.model));
      // What azookey_bench records for the Zenzai decoder (bench/live_bench.cpp).
      config.insert_or_assign("batch_size", 512);
      config.insert_or_assign("beam_width", 4);
      config.insert_or_assign("decode", "beam");
      config.insert_or_assign("max_new_tokens", 64);
      config.insert_or_assign("prompt_template_version", 1);
    }

    const InteractionRunOptions options;
    std::vector<InteractionResult> results;
    size_t failed = 0;
    for (const auto& item : cases) {
      results.push_back(RunInteractionCase(host, item, options));
      if (!results.back().failed()) continue;
      ++failed;
      std::cerr << item.id << ": " << results.back().failure_kind << ": "
                << results.back().failure_detail << std::endl;
    }

    std::ofstream output(arguments.at(L"--output"), std::ios::binary);
    output << json::Stringify(
                  json::Value(BuildInteractionReport(results, options.deadlines, config)))
           << '\n';
    output.close();
    if (!output) throw std::runtime_error("cannot write the report");
    std::cout << "sentences " << results.size() << " failed " << failed << std::endl;
    if (::testing::UnitTest::GetInstance()->Failed()) {
      std::cerr << "the key state guard reported a failure" << std::endl;
      return 1;
    }
    return failed == 0 ? 0 : 1;
  } catch (const std::exception& error) {
    std::cerr << "azookey_interaction_eval: " << error.what() << std::endl;
    return 2;
  }
}
