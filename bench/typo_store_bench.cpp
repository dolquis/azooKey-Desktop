// DEV-2429 (docs/typo-correction-learning-spec.md sections 12.8 and 12.11): what an aggressive
// query pays to read the pattern index and the reading pair history again after they were
// dropped, with a typo store at its retention limits.
//
//   azookey_typo_store_bench --dict-dir DIR [--model PATH] [--iterations N] [--rows N]
//
// DIR holds the bundled .azdic layers. The stores are synthetic and live in a temporary
// directory. Prints, per store, the time of a query right after the caches were dropped and of
// one that finds them, then the parts: reading the patterns and building their index, reading
// the pairs and building their history, and saving the store (which holds the same lock).
// Runs on Windows only: the stores are saved with DPAPI.
// The first line gives the dictionary layers loaded out of those looked for; the times depend on
// them. --iterations takes a multiple of 8, the number of readings: see MeasureQueries.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include "BenchmarkCommandLine.h"
#include "azookey/core/SimpleConverter.h"
#include "azookey/host/InferenceEngine.h"
#include "azookey/host/TypoCorrectionPolicy.h"
#include "azookey/learning/TypoLearningStore.h"

namespace {

using Clock = std::chrono::steady_clock;
namespace host = azookey::host;
namespace learning = azookey::learning;

constexpr uint64_t kNow = 1'800'000'000ULL;

struct Query {
  const char* raw_keys;
  const char* reading;
};
// Mistyped and correctly typed readings within the section 12.16 length limits. An even number:
// see MeasureQueries.
constexpr Query kQueries[] = {
    {"taberi", "たべり"}, {"kaidai", "かいだい"}, {"kakuminn", "かくみん"}, {"sigarai", "しがらい"},
    {"tenki", "てんき"},  {"kaigi", "かいぎ"},    {"sinbun", "しんぶん"},   {"yotei", "よてい"}};
constexpr size_t kQueryCount = std::size(kQueries);

// events: rows of typo_events; pairs and patterns: how many distinct ones they hold.
struct StoreShape {
  const char* name;
  size_t events;
  size_t pairs;
  size_t patterns;
};

double Ms(Clock::time_point start, Clock::time_point end) {
  return std::chrono::duration<double, std::milli>(end - start).count();
}

double Percentile(std::vector<double> values, double percentile) {
  std::sort(values.begin(), values.end());
  const auto index = static_cast<size_t>((percentile / 100.0) * (values.size() - 1));
  return values[index];
}

void Report(const StoreShape& shape, const char* name, const std::vector<double>& values) {
  std::cout << "store=" << shape.name << ' ' << name << " n=" << values.size()
            << " p50_ms=" << Percentile(values, 50) << " p95_ms=" << Percentile(values, 95)
            << " max_ms=" << *std::max_element(values.begin(), values.end()) << '\n';
}

class TemporaryDirectory {
 public:
  TemporaryDirectory() {
    std::random_device random;
    path_ =
        std::filesystem::temp_directory_path() /
        ("azookey-typo-store-bench-" + std::to_string(random()) + "-" + std::to_string(random()));
    if (!std::filesystem::create_directory(path_))
      throw std::runtime_error("cannot create a temporary directory");
  }
  ~TemporaryDirectory() {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
    if (error) std::cerr << "temporary directory not removed: " << error.message() << '\n';
  }
  TemporaryDirectory(const TemporaryDirectory&) = delete;
  TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;
  const std::filesystem::path& path() const { return path_; }

 private:
  std::filesystem::path path_;
};

// The `index`th of 26 * 25 * 26 two-substitution patterns, all distinct.
void SetPattern(size_t index, learning::TypoPatternEvent& event) {
  const auto letter = [](size_t value) { return static_cast<char>('a' + value % 26); };
  const char a = letter(index);
  const char b = letter(index % 26 + 1 + index / 26 % 25);
  const char c = letter(index / 650);
  const char d = letter(index / 650 + 1);
  const auto sub = [](char from, char to) { return std::string(1, from) + "_sub_" + to; };
  event.observed_pattern = sub(a, b) + "+" + sub(c, d);
  event.intended_pattern = sub(b, a) + "+" + sub(d, c);
}

// A distinct four-kana reading per index, ended by `last`.
std::string Reading(size_t index, const char* last) {
  static constexpr const char* kKana[] = {"あ", "い", "う", "え", "お", "か", "き", "く",
                                          "け", "こ", "さ", "し", "す", "せ", "そ", "た",
                                          "ち", "つ", "て", "と", "な", "に", "ぬ", "ね"};
  std::string reading;
  for (int i = 0; i < 3; ++i) {
    reading += kKana[index % std::size(kKana)];
    index /= std::size(kKana);
  }
  return reading + last;
}

learning::TypoPatternEvent Event(const StoreShape& shape, size_t index, uint64_t now) {
  learning::TypoPatternEvent event;
  SetPattern(index % shape.patterns, event);
  event.typo_type = "adjacent_key";
  event.observed_reading = Reading(index % shape.pairs, "ま");
  event.corrected_reading = Reading(index % shape.pairs, "み");
  event.selected_surface = "合成";
  event.outcome =
      index % 5 == 4 ? learning::TypoPatternOutcome::Reject : learning::TypoPatternOutcome::Accept;
  event.now_epoch_sec = now;
  return event;
}

void Fill(learning::TypoLearningStore& store, const StoreShape& shape) {
  if (store.Load(kNow).mode != learning::TypoLearningMode::V2)
    throw std::runtime_error("cannot start an empty typo store");
  for (size_t i = 0; i < shape.events; ++i)
    if (!store.RecordPatternEvent(Event(shape, i, kNow - (shape.events - i))))
      throw std::runtime_error("the typo store refused a synthetic event");
  // The shape must survive the retention limits, or the run measures another store.
  if (!store.Save(kNow)) throw std::runtime_error("cannot save the typo store");
  if (store.EventCount() != shape.events || store.Patterns().size() != shape.patterns ||
      store.EventReadingPairs().size() != shape.pairs)
    throw std::runtime_error("the typo store does not have the requested shape");
}

double TimeQuery(host::InferenceEngine& engine, const Query& query, bool hypothesis_nll) {
  host::MixedConversionOptions options;
  options.raw_keys = query.raw_keys;
  options.typo_hypothesis_nll = hypothesis_nll;
  const auto start = Clock::now();
  const auto result = engine.QueryCandidatesEx(query.reading, "", kNow, nullptr, 0, false, nullptr,
                                               nullptr, &options);
  const auto end = Clock::now();
  if (result.candidates.empty()) throw std::runtime_error("a query returned no candidate");
  return Ms(start, end);
}

// Each reading is queried equally often in both states, because main() accepts only a multiple of
// kQueryCount for iterations, and never right after itself. The reading before it differs between
// the states, which the model's prompt reuse can show; the small store's difference bounds that.
void MeasureQueries(host::InferenceEngine& engine, learning::TypoLearningStore& store,
                    const StoreShape& shape, size_t iterations, bool hypothesis_nll) {
  std::vector<double> dropped, cached;
  for (size_t i = 0; i < iterations; ++i) {
    // Setting the store drops both caches, as recording an event or a save does.
    engine.SetTypoStore(&store);
    dropped.push_back(TimeQuery(engine, kQueries[i % kQueryCount], hypothesis_nll));
    cached.push_back(
        TimeQuery(engine, kQueries[(i + kQueryCount / 2) % kQueryCount], hypothesis_nll));
  }
  Report(shape, "query_after_drop", dropped);
  Report(shape, "query_cached", cached);
  std::cout << "store=" << shape.name
            << " p95_difference_ms=" << Percentile(dropped, 95) - Percentile(cached, 95) << '\n';
}

void MeasureParts(learning::TypoLearningStore& store, const StoreShape& shape, size_t iterations) {
  std::vector<double> patterns_read, index_built, pairs_read, history_built, saved;
  for (size_t i = 0; i < iterations; ++i) {
    auto start = Clock::now();
    const auto patterns = store.Patterns();
    patterns_read.push_back(Ms(start, Clock::now()));
    start = Clock::now();
    const host::TypoPatternIndex index(patterns);
    index_built.push_back(Ms(start, Clock::now()));
    start = Clock::now();
    const auto pairs = store.EventReadingPairs();
    pairs_read.push_back(Ms(start, Clock::now()));
    start = Clock::now();
    const host::TypoReadingPairHistory history(pairs);
    history_built.push_back(Ms(start, Clock::now()));
  }
  // Last, because the events it records change the store. Each save has one event to write and,
  // at the row limit, one to drop.
  for (size_t i = 0; i < iterations; ++i) {
    if (!store.RecordPatternEvent(Event(shape, i, kNow)))
      throw std::runtime_error("the typo store refused a synthetic event");
    const auto start = Clock::now();
    if (!store.Save(kNow)) throw std::runtime_error("cannot save the typo store");
    saved.push_back(Ms(start, Clock::now()));
  }
  Report(shape, "patterns_read", patterns_read);
  Report(shape, "pattern_index_built", index_built);
  Report(shape, "reading_pairs_read", pairs_read);
  Report(shape, "pair_history_built", history_built);
  Report(shape, "store_saved", saved);
}

}  // namespace

int main(int argc, char** argv) {
  std::filesystem::path dict_dir;
  std::filesystem::path model;
  size_t iterations = 1000;
  size_t rows = 10000;
  try {
    const auto args = azookey::bench::Utf8CommandLineArguments(argc, argv);
    for (size_t i = 1; i < args.size(); i += 2) {
      if (i + 1 >= args.size()) throw std::invalid_argument(args[i] + " requires a value");
      const auto& value = args[i + 1];
      if (args[i] == "--dict-dir")
        dict_dir = azookey::bench::Utf8Path(value);
      else if (args[i] == "--model")
        model = azookey::bench::Utf8Path(value);
      else if (args[i] == "--iterations")
        iterations = std::stoul(value);
      else if (args[i] == "--rows")
        rows = std::stoul(value);
      else
        throw std::invalid_argument("unknown option: " + args[i]);
    }
    const learning::TypoLearningLimits limits;
    if (dict_dir.empty() || iterations < 1 || iterations % kQueryCount != 0 || rows < 1000 ||
        rows > (std::min)(limits.max_rows, limits.max_patterns))
      throw std::invalid_argument(
          "usage: azookey_typo_store_bench --dict-dir DIR [--model PATH]"
          " [--iterations N (a multiple of 8)] [--rows 1000..10000]");

    // Declared first, so the engine and the stores are gone before the files are.
    TemporaryDirectory directory;
    std::vector<std::unique_ptr<learning::TypoLearningStore>> stores;
    host::EngineConfig config;
    config.typo_correction_mode = "aggressive";
    // No save by the flush worker during the run.
    config.learning_flush_interval_sec = 3600;
    host::InferenceEngine engine(std::make_unique<azookey::core::SimpleConverter>(), nullptr,
                                 config);
    const auto layers = engine.LoadBundledDictionaryLayers(dict_dir);
    size_t loaded_layers = 0;
    for (const auto& layer : layers) {
      if (layer.loaded) ++loaded_layers;
      if (!layer.loaded) std::cerr << "dictionary layer not loaded: " << layer.error << '\n';
    }
    if (loaded_layers == 0) throw std::runtime_error("--dict-dir holds no dictionary layer");
    if (!model.empty()) {
      host::ModelLoadOptions options;
      options.path = model.string();
      if (!engine.LoadModelWithResult(options).ok)
        throw std::runtime_error("cannot load the model");
    }

    std::cout << "build=" << AZOOKEY_BENCH_CONFIG << " model=" << (model.empty() ? "no" : "yes")
              << " iterations=" << iterations << " dictionary_layers=" << loaded_layers << '/'
              << layers.size() << '\n';
    // The size of the DEV-2406 measurement, then the limits with hardly any and with many
    // repeated reading pairs.
    const StoreShape shapes[] = {{"small", 312, 39, 39},
                                 {"distinct_pairs", rows, rows, rows},
                                 {"repeated_pairs", rows, rows / 25, rows}};
    for (const auto& shape : shapes) {
      // The v2 store has a fixed name in the folder of the v1 path, so each needs its own folder.
      const auto folder = directory.path() / shape.name;
      if (!std::filesystem::create_directory(folder))
        throw std::runtime_error("cannot create a store folder");
      auto& store =
          *stores.emplace_back(std::make_unique<learning::TypoLearningStore>(folder / "typo.tsv"));
      Fill(store, shape);
      engine.SetTypoStore(&store);
      for (const auto& query : kQueries) (void)TimeQuery(engine, query, !model.empty());
      MeasureQueries(engine, store, shape, iterations, !model.empty());
      engine.SetTypoStore(nullptr);
      MeasureParts(store, shape, (std::min)(iterations, size_t{200}));
    }
  } catch (const std::exception& ex) {
    std::cerr << ex.what() << '\n';
    return 2;
  }
  return 0;
}
