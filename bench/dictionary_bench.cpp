// Micro benchmark of the static dictionary layers alone (docs/azdic-physical-layer-spec.md
// section 15.9): the load of a layer, the two trie searches, and the memory they page in.
//
//   azookey_dictionary_bench --dict-dir DIR [--eval FILE] [--iterations N] [--load-runs N]
//
// DIR holds the bundled .azdic layers. The keys are cut from the readings of the evaluation data:
// from every code point of a reading, the rest of it up to 16 code points for CommonPrefixSearch,
// and exactly 4 code points for PredictiveSearch. A search that finds nothing ends early, so the
// times of the keys with a result are also given on their own.
// The memory is that of the mapped sections, not of the process. CONN is left out: it counts
// toward the lattice's own budget (docs/lattice-conversion-spec.md section 9).
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <vector>

#include "BenchmarkCommandLine.h"
#include "MappedMemory.h"
#include "azookey/core/DoubleArrayTrie.h"
#include "azookey/core/Utf8.h"
#include "azookey/ipc/Json.h"

namespace {

using Clock = std::chrono::steady_clock;
namespace bench = azookey::bench;
namespace core = azookey::core;

// Static layers in DictionaryStore order, by their bundled file names.
constexpr const char* kLayers[] = {"base_lexicon", "sudachi_lexicon", "neologd_lexicon",
                                   "named_entity_lexicon", "technical_terms_lexicon"};
constexpr const char kSections[][5] = {"TRIE", "KEYS", "EIDX", "ENTS", "STRS", "SIDX", "META"};
// The conditions of the budget.
constexpr size_t kCommonPrefixCodepoints = 16;
constexpr size_t kPredictiveCodepoints = 4;
constexpr size_t kPredictiveResults = 32;

struct Layer {
  std::string name;
  std::filesystem::path path;
  std::unique_ptr<core::DoubleArrayTrie> trie;
};

struct Keys {
  std::vector<std::string> common_prefix;
  std::vector<std::string> predictive;
};

double Ms(Clock::time_point start, Clock::time_point end) {
  return std::chrono::duration<double, std::milli>(end - start).count();
}

void Report(const std::string& layer, const char* name, std::vector<double> values) {
  std::cout << "layer=" << layer << ' ' << name << " n=" << values.size();
  if (!values.empty()) {
    std::sort(values.begin(), values.end());
    const auto percentile = [&](double percent) {
      return values[static_cast<size_t>(percent / 100.0 * static_cast<double>(values.size() - 1))];
    };
    std::cout << " p50_ms=" << percentile(50) << " p95_ms=" << percentile(95)
              << " p99_ms=" << percentile(99) << " max_ms=" << values.back();
  }
  std::cout << '\n';
}

// Each distinct key once, in the order of the evaluation data.
Keys ReadKeys(const std::filesystem::path& eval) {
  std::ifstream input(eval, std::ios::binary);
  if (!input) throw std::runtime_error("cannot read " + eval.string());
  Keys keys;
  std::unordered_set<std::string> seen_common_prefix, seen_predictive;
  std::string line;
  while (std::getline(input, line)) {
    if (line.empty()) continue;
    const auto value = azookey::ipc::json::Parse(line);
    const auto reading = value ? value->GetString("input") : std::nullopt;
    if (!reading) throw std::runtime_error("evaluation line without input");
    const auto normalized = core::NormalizeReading(*reading);
    std::vector<size_t> starts;  // Byte offset of each code point, then the end.
    for (size_t offset = 0; offset < normalized.size();) {
      starts.push_back(offset);
      char32_t codepoint = 0;
      core::DecodeNextUtf8(normalized, offset, codepoint);
    }
    starts.push_back(normalized.size());
    const auto count = starts.size() - 1;
    for (size_t i = 0; i < count; ++i) {
      const auto cut = [&](size_t length) {
        return normalized.substr(starts[i], starts[i + length] - starts[i]);
      };
      auto key = cut((std::min)(kCommonPrefixCodepoints, count - i));
      if (seen_common_prefix.insert(key).second) keys.common_prefix.push_back(std::move(key));
      if (count - i < kPredictiveCodepoints) continue;
      key = cut(kPredictiveCodepoints);
      if (seen_predictive.insert(key).second) keys.predictive.push_back(std::move(key));
    }
  }
  if (keys.common_prefix.empty() || keys.predictive.empty())
    throw std::runtime_error("the evaluation data gives no key");
  return keys;
}

// Loads as the Host does: maps the file and checks its structure, without the content hash.
std::unique_ptr<core::DoubleArrayTrie> Load(const Layer& layer) {
  auto trie = std::make_unique<core::DoubleArrayTrie>();
  if (!trie->Load(layer.path))
    throw std::runtime_error(layer.name + ": " + std::string(trie->Error()));
  return trie;
}

// One untimed round over the keys, then `iterations` timed ones.
template <class Search>
void MeasureSearch(const std::string& layer, const std::string& name,
                   const std::vector<std::string>& keys, int iterations, size_t limit,
                   const Search& search) {
  std::vector<core::PrefixMatch> matches;
  std::vector<bool> hit;
  size_t hits = 0, limited = 0;
  for (const auto& key : keys) {
    search(key, matches);
    hit.push_back(!matches.empty());
    if (!matches.empty()) ++hits;
    if (limit != 0 && matches.size() == limit) ++limited;
  }
  std::vector<double> all, with_result;
  for (int iteration = 0; iteration < iterations; ++iteration)
    for (size_t i = 0; i < keys.size(); ++i) {
      const auto start = Clock::now();
      search(keys[i], matches);
      const auto elapsed = Ms(start, Clock::now());
      all.push_back(elapsed);
      if (hit[i]) with_result.push_back(elapsed);
    }
  std::cout << "layer=" << layer << ' ' << name << "_keys=" << keys.size()
            << " with_result=" << hits;
  if (limit != 0) std::cout << " at_limit=" << limited;
  std::cout << '\n';
  Report(layer, name.c_str(), std::move(all));
  Report(layer, (name + "_with_result").c_str(), std::move(with_result));
}

// Every section of the layers but CONN: its size, which is its share when all of it is resident,
// and on Windows what of it is resident now.
void ReportMemory(const char* after, const std::vector<Layer>& layers) {
  std::vector<bench::FileRange> ranges;
  std::vector<std::string> names;
  for (const auto& layer : layers)
    for (const auto& section : kSections)
      if (const auto range = bench::SectionRange(layer.path, section)) {
        ranges.push_back(*range);
        names.push_back("layer=" + layer.name + " section=" + section);
      }
  std::vector<uint64_t> resident;
#ifdef _WIN32
  resident = bench::ResidentBytes(ranges);
#endif
  uint64_t mapped_total = 0, resident_total = 0;
  for (size_t i = 0; i < ranges.size(); ++i) {
    const auto mapped = ranges[i].end - ranges[i].begin;
    mapped_total += mapped;
    std::cout << "memory after=" << after << ' ' << names[i] << " mapped_mb=" << bench::Mb(mapped);
    if (!resident.empty()) {
      resident_total += resident[i];
      std::cout << " resident_mb=" << bench::Mb(resident[i]);
    }
    std::cout << '\n';
  }
  std::cout << "memory after=" << after << " total mapped_mb=" << bench::Mb(mapped_total);
  if (!resident.empty()) std::cout << " resident_mb=" << bench::Mb(resident_total);
  std::cout << " process_resident_mb=" << bench::ResidentMb() << '\n';
}

}  // namespace

int main(int argc, char** argv) {
  std::filesystem::path dict_dir;
  std::filesystem::path eval = bench::Utf8Path(AZOOKEY_DICTIONARY_BENCH_EVAL);
  int iterations = 20;
  int load_runs = 50;
  try {
    const auto args = bench::Utf8CommandLineArguments(argc, argv);
    for (size_t i = 1; i < args.size(); i += 2) {
      if (i + 1 >= args.size()) throw std::invalid_argument(args[i] + " requires a value");
      const auto& value = args[i + 1];
      if (args[i] == "--dict-dir")
        dict_dir = bench::Utf8Path(value);
      else if (args[i] == "--eval")
        eval = bench::Utf8Path(value);
      else if (args[i] == "--iterations")
        iterations = std::stoi(value);
      else if (args[i] == "--load-runs")
        load_runs = std::stoi(value);
      else
        throw std::invalid_argument("unknown option: " + args[i]);
    }
    if (dict_dir.empty() || iterations < 1 || load_runs < 1)
      throw std::invalid_argument(
          "usage: azookey_dictionary_bench --dict-dir DIR [--eval FILE] [--iterations N]"
          " [--load-runs N]");

    const auto keys = ReadKeys(eval);
    std::vector<Layer> layers;
    for (const char* name : kLayers) {
      auto path = dict_dir / (std::string(name) + ".azdic");
      if (std::filesystem::exists(path)) layers.push_back({name, std::move(path), nullptr});
    }
    if (layers.empty()) throw std::runtime_error("--dict-dir holds no dictionary layer");

    // Before the searches, so that each load maps the file with none of its pages in the process.
    // The OS file cache stays warm (flushing it needs admin rights).
    for (auto& layer : layers) {
      std::vector<double> load_ms;
      for (int run = 0; run < load_runs; ++run) {
        layer.trie.reset();
        const auto start = Clock::now();
        layer.trie = Load(layer);
        load_ms.push_back(Ms(start, Clock::now()));
      }
      std::cout << "layer=" << layer.name << " entries=" << layer.trie->EntryCount()
                << " file_mb=" << bench::Mb(std::filesystem::file_size(layer.path))
                << " first_load_ms=" << load_ms.front() << '\n';
      Report(layer.name, "load", std::move(load_ms));
    }
    ReportMemory("load", layers);

    for (const auto& layer : layers) {
      const auto& trie = *layer.trie;
      MeasureSearch(layer.name, "common_prefix", keys.common_prefix, iterations, 0,
                    [&](const std::string& key, std::vector<core::PrefixMatch>& out) {
                      trie.CommonPrefixSearch(key, 0, out);
                    });
      MeasureSearch(layer.name, "predictive", keys.predictive, iterations, kPredictiveResults,
                    [&](const std::string& key, std::vector<core::PrefixMatch>& out) {
                      trie.PredictiveSearch(key, kPredictiveResults, out);
                    });
    }
    ReportMemory("search", layers);

    // A lookup also reads the entries of what the search found.
    std::vector<core::PrefixMatch> matches;
    std::vector<core::StaticDictionaryEntry> entries;
    size_t entries_read = 0;
    for (const auto& layer : layers) {
      const auto read = [&] {
        for (const auto& match : matches) {
          if (!layer.trie->ReadEntries(match, entries))
            throw std::runtime_error(layer.name + ": " + std::string(layer.trie->Error()));
          entries_read += entries.size();
        }
      };
      for (const auto& key : keys.common_prefix) {
        layer.trie->CommonPrefixSearch(key, 0, matches);
        read();
      }
      for (const auto& key : keys.predictive) {
        layer.trie->PredictiveSearch(key, kPredictiveResults, matches);
        read();
      }
    }
    std::cout << "entries_read=" << entries_read << '\n';
    ReportMemory("read_entries", layers);

    // A malformed reference makes a layer unavailable, and its later searches return at once.
    for (const auto& layer : layers)
      if (!layer.trie->IsAvailable())
        throw std::runtime_error(layer.name + ": " + std::string(layer.trie->Error()));
  } catch (const std::exception& ex) {
    std::cerr << ex.what() << '\n';
    return 2;
  }
  return 0;
}
