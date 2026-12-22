// Offline tool: runs each query of queries.jsonl through the Host's engine with
// the default settings and writes candidates.jsonl with features_v1: `candidates`
// is the shown list (`tiny_reranker.py synthesize`), `pool` the candidates the
// tiny reranker would see before the list is cut (`tiny_reranker.py evaluate`),
// each marked with whether the Host's last filter drops it after the cut.

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "azookey/core/SimpleConverter.h"
#include "azookey/host/InferenceEngine.h"
#include "azookey/host/SettingsStore.h"
#include "azookey/ipc/Json.h"
#include "azookey/learning/LearningStore.h"
#include "azookey/reranker/FeatureExtractor.h"

namespace {

namespace json = azookey::ipc::json;

// The learning store stays empty, so this only fixes what the engine sees as "now".
constexpr uint64_t kNowEpochSec = 1767225600;
// The tiny reranker boosts only this many candidates by score, so a candidate below them
// cannot reach the shown list.
constexpr size_t kPoolSize = 30;

struct Options {
  std::filesystem::path queries;
  std::filesystem::path output;
  std::filesystem::path model;
  std::filesystem::path dict_dir;
  std::optional<int32_t> threads;
};

Options ParseOptions(int argc, char** argv) {
  Options options;
  for (int i = 1; i < argc; i += 2) {
    const std::string name = argv[i];
    if (i + 1 >= argc) throw std::runtime_error("missing value for " + name);
    const std::string value = argv[i + 1];
    if (name == "--queries") {
      options.queries = value;
    } else if (name == "--output") {
      options.output = value;
    } else if (name == "--model") {
      options.model = value;
    } else if (name == "--dict-dir") {
      options.dict_dir = value;
    } else if (name == "--threads") {
      options.threads = std::stoi(value);
    } else {
      throw std::runtime_error("unknown option " + name);
    }
  }
  if (options.queries.empty() || options.output.empty() || options.model.empty() ||
      options.dict_dir.empty()) {
    throw std::runtime_error(
        "usage: azookey_reranker_dump --queries FILE --output FILE --model GGUF --dict-dir DIR"
        " [--threads N]");
  }
  if (std::filesystem::exists(options.output)) {
    throw std::runtime_error("output already exists");
  }
  return options;
}

// The filters the engine applies to the cut list before it answers.
bool Dropped(const azookey::core::Candidate& candidate, const std::string& reading) {
  std::vector<azookey::core::Candidate> one{candidate};
  azookey::host::DropPrivateUseCandidates(one);
  azookey::host::DropMixedKanaAsciiModelCandidates(one, reading);
  azookey::host::DropRepeatedUnitModelCandidates(one, reading);
  return one.empty();
}

json::Object Candidate(const azookey::core::Candidate& candidate) {
  auto signals = candidate.rerank_signals;
  if (signals.candidate_length == 0) {
    signals.candidate_length = azookey::core::ComputeCandidateLength(candidate.surface);
  }
  json::Array features;
  for (const float value : azookey::reranker::ExtractFeaturesV1(signals, {})) {
    if (!std::isfinite(value)) throw std::runtime_error("non-finite feature");
    features.emplace_back(static_cast<double>(value));
  }
  json::Object row;
  row.emplace("surface", json::Value(candidate.surface));
  row.emplace("features", json::Value(std::move(features)));
  row.emplace("score", json::Value(candidate.score));
  row.emplace("source", json::Value(static_cast<double>(candidate.source)));
  return row;
}

int Run(const Options& options) {
  azookey::host::EngineConfig config = azookey::host::ApplyRuntimeSettingsToEngineConfig(
      azookey::host::EngineConfig{}, azookey::host::RuntimeSettings{},
      azookey::host::BackendKind::Cpu);
  config.model_path = options.model.string();
  if (options.threads) config.inference_threads = *options.threads;

  azookey::learning::LearningStore store(options.output.string() + ".learning");
  azookey::host::InferenceEngine engine(std::make_unique<azookey::core::SimpleConverter>(), &store,
                                        config);
  const auto loaded = engine.LoadModelWithResult();
  if (!loaded.ok) {
    throw std::runtime_error("failed to load the model: " + loaded.error.value_or("unknown"));
  }
  // The layers the installer ships.
  size_t required = 0;
  for (const auto& layer : engine.LoadBundledDictionaryLayers(options.dict_dir)) {
    std::cerr << "layer " << layer.name << (layer.loaded ? " loaded" : " not loaded ")
              << (layer.loaded ? "" : layer.error) << std::endl;
    required += layer.loaded &&
                (layer.name == "lattice_core.azdic" || layer.name == "sudachi_lexicon.azdic" ||
                 layer.name == "technical_terms_lexicon.azdic");
  }
  if (required != 3) {
    throw std::runtime_error(
        "lattice_core, sudachi_lexicon and technical_terms_lexicon are required");
  }

  std::vector<azookey::core::Candidate> pool;
  engine.SetTinyRerankerFeatureObserverForTests(
      [&pool](std::span<const azookey::core::Candidate> candidates,
              std::span<const std::array<float, 12>>) {
        pool.assign(candidates.begin(), candidates.end());
      });

  std::ifstream input(options.queries, std::ios::binary);
  if (!input) throw std::runtime_error("cannot open the queries");
  std::ofstream output(options.output, std::ios::binary);
  if (!output) throw std::runtime_error("cannot open the output");

  std::map<std::string, uint64_t> counts{{"queries", 0},
                                         {"deadline_skipped", 0},
                                         {"degraded_skipped", 0},
                                         {"no_candidates", 0},
                                         {"candidates", 0}};
  const auto started = std::chrono::steady_clock::now();
  std::string line;
  while (std::getline(input, line)) {
    const auto query = json::Parse(line);
    if (!query) throw std::runtime_error("invalid query JSON");
    const auto id = query->GetString("id");
    const auto context = query->GetString("left_context");
    const auto reading = query->GetString("input");
    if (!id || !context || !reading) throw std::runtime_error("query lacks a field");
    ++counts["queries"];
    pool.clear();
    const auto result =
        engine.QueryCandidatesEx(*reading, *context, kNowEpochSec, /*cancel=*/nullptr);
    // A cut-off decode depends on the machine's load, and a fallback's candidates carry
    // no model score, so neither is training data.
    const char* skipped = result.model_deadline_exceeded  ? "deadline_skipped"
                          : engine.effective_last_error() ? "degraded_skipped"
                                                          : nullptr;
    json::Array candidates;
    json::Array pooled;
    if (skipped) {
      ++counts[skipped];
    } else {
      for (const auto& candidate : result.candidates) candidates.emplace_back(Candidate(candidate));
      if (candidates.empty()) ++counts["no_candidates"];
      counts["candidates"] += candidates.size();
      std::stable_sort(pool.begin(), pool.end(),
                       [](const auto& l, const auto& r) { return l.score > r.score; });
      if (pool.size() > kPoolSize) pool.resize(kPoolSize);
      for (const auto& candidate : pool) {
        auto row = Candidate(candidate);
        row.emplace("dropped", json::Value(Dropped(candidate, *reading)));
        pooled.emplace_back(std::move(row));
      }
    }
    json::Object row;
    row.emplace("id", json::Value(*id));
    row.emplace("candidates", json::Value(std::move(candidates)));
    row.emplace("pool", json::Value(std::move(pooled)));
    if (skipped) row.emplace(skipped, json::Value(true));
    output << json::Stringify(json::Value(std::move(row))) << '\n';
  }
  output.flush();
  if (!output) throw std::runtime_error("failed to write the output");

  const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - started;
  for (const auto& [name, value] : counts) std::cerr << name << "=" << value << ' ';
  std::cerr << "elapsed_sec=" << elapsed.count() << std::endl;
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    return Run(ParseOptions(argc, argv));
  } catch (const std::exception& error) {
    std::cerr << "error: " << error.what() << std::endl;
    return 2;
  }
}
