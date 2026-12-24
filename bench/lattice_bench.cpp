// Micro benchmark of lattice building and N-best search (docs/lattice-conversion-spec.md
// section 9): windows of exactly 16, 32 and 64 code points cut from the evaluation readings.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "BenchmarkCommandLine.h"
#include "MappedMemory.h"
#include "azookey/core/DoubleArrayTrie.h"
#include "azookey/core/LatticeDictionary.h"
#include "azookey/core/LatticeSearch.h"
#include "azookey/core/Utf8.h"
#include "azookey/host/LatticeQueryDefaults.h"
#include "azookey/ipc/Json.h"

namespace {

using Clock = std::chrono::steady_clock;
namespace bench = azookey::bench;
namespace core = azookey::core;
namespace host = azookey::host;
namespace json = azookey::ipc::json;

// Static layers in DictionaryStore order, by their bundled file names.
constexpr const char* kLayers[] = {"base_lexicon", "sudachi_lexicon", "neologd_lexicon",
                                   "named_entity_lexicon", "technical_terms_lexicon"};

double Ms(Clock::time_point start, Clock::time_point end) {
  return std::chrono::duration<double, std::milli>(end - start).count();
}

double Percentile(std::vector<double> values, double percentile) {
  std::sort(values.begin(), values.end());
  const auto index = static_cast<size_t>((percentile / 100.0) * (values.size() - 1));
  return values[index];
}

// Code points of every evaluation reading, concatenated in file order.
std::vector<std::string> ReadCodepoints(const std::filesystem::path& eval) {
  std::ifstream input(eval, std::ios::binary);
  if (!input) throw std::runtime_error("cannot read " + eval.string());
  std::vector<std::string> codepoints;
  std::string line;
  while (std::getline(input, line)) {
    if (line.empty()) continue;
    const auto value = azookey::ipc::json::Parse(line);
    const auto reading = value ? value->GetString("input") : std::nullopt;
    if (!reading) throw std::runtime_error("evaluation line without input");
    const auto normalized = core::NormalizeReading(*reading);
    for (size_t offset = 0; offset < normalized.size();) {
      const auto start = offset;
      char32_t codepoint = 0;
      core::DecodeNextUtf8(normalized, offset, codepoint);
      codepoints.push_back(normalized.substr(start, offset - start));
    }
  }
  return codepoints;
}

// `count` windows of `length` code points at evenly spread offsets.
std::vector<std::string> Windows(const std::vector<std::string>& codepoints, size_t length,
                                 size_t count) {
  if (codepoints.size() < length) throw std::runtime_error("evaluation readings are too short");
  const auto span = codepoints.size() - length + 1;
  std::vector<std::string> windows;
  for (size_t i = 0; i < count; ++i) {
    const auto start = (i * span) / count;
    std::string window;
    for (size_t j = 0; j < length; ++j) window += codepoints[start + j];
    windows.push_back(std::move(window));
  }
  return windows;
}

const char* StatusName(core::LatticeStatus status) {
  switch (status) {
    case core::LatticeStatus::Complete:
      return "complete";
    case core::LatticeStatus::Truncated:
      return "truncated";
    case core::LatticeStatus::Aborted:
      return "aborted";
    case core::LatticeStatus::Rejected:
      return "rejected";
    case core::LatticeStatus::Unavailable:
      return "unavailable";
    case core::LatticeStatus::Failed:
      return "failed";
  }
  return "unknown";
}

}  // namespace

int main(int argc, char** argv) {
  std::filesystem::path dict_dir;
  std::filesystem::path eval = AZOOKEY_LATTICE_BENCH_EVAL;
  std::filesystem::path output;
  size_t window_count = 200;
  int iterations = 30;
  std::map<size_t, double> max_p95;  // By reading length; checked on the stage 1 rows.
  bool stage1_only = false;
  // --head: also search each window for the candidates of its first `head` code points
  // (spec section 7.3, M66). 0 leaves the output as without the option.
  size_t head = 0;
  try {
    const auto args = azookey::bench::Utf8CommandLineArguments(argc, argv);
    for (size_t i = 1; i < args.size();) {
      const auto& option = args[i++];
      if (option == "--stage1-only") {
        stage1_only = true;
        continue;
      }
      if (i == args.size()) throw std::invalid_argument(option + " requires a value");
      const auto& value = args[i++];
      if (option == "--dict-dir")
        dict_dir = azookey::bench::Utf8Path(value);
      else if (option == "--eval")
        eval = azookey::bench::Utf8Path(value);
      else if (option == "--output")
        output = azookey::bench::Utf8Path(value);
      else if (option == "--windows")
        window_count = static_cast<size_t>(std::stoul(value));
      else if (option == "--iterations")
        iterations = std::stoi(value);
      else if (option == "--max-p95-ms-16")
        max_p95[16] = std::stod(value);
      else if (option == "--max-p95-ms-32")
        max_p95[32] = std::stod(value);
      else if (option == "--head")
        head = static_cast<size_t>(std::stoul(value));
      else
        throw std::invalid_argument("unknown option: " + option);
    }
    if (dict_dir.empty() || window_count == 0 || iterations < 1)
      throw std::invalid_argument(
          "usage: azookey_lattice_bench --dict-dir DIR [--eval FILE] [--windows N]"
          " [--iterations N] [--max-p95-ms-16 MS] [--max-p95-ms-32 MS]"
          " [--head CP | --stage1-only] [--output JSON]");
    if (stage1_only && head != 0)
      throw std::invalid_argument("--stage1-only cannot be combined with --head");

    const auto rss_before = bench::ResidentMb();
    core::LatticeDictionary dictionary;
    auto start = Clock::now();
    const auto core_path = dict_dir / "lattice_core.azdic";
    if (!dictionary.Load(core_path))
      throw std::runtime_error("lattice_core: " + std::string(dictionary.Error()));
    // The file bytes that count as the lattice's memory (spec section 9): all of lattice_core,
    // and the CONN section of each layer.
    std::vector<bench::FileRange> lattice_ranges{
        {core_path, 0, static_cast<uint64_t>(std::filesystem::file_size(core_path))}};
    std::cout << "lattice_core_load_ms=" << Ms(start, Clock::now()) << '\n';
    std::vector<std::unique_ptr<core::DoubleArrayTrie>> tries;
    std::vector<std::unique_ptr<core::StaticLatticeVocabulary>> layers;
    std::vector<const core::ILatticeVocabulary*> vocabularies;
    for (const char* name : kLayers) {
      const auto path = dict_dir / (std::string(name) + ".azdic");
      if (!std::filesystem::exists(path)) continue;
      auto trie = std::make_unique<core::DoubleArrayTrie>();
      start = Clock::now();
      if (!trie->Load(path))
        throw std::runtime_error(std::string(name) + ": " + std::string(trie->Error()));
      const auto load_ms = Ms(start, Clock::now());
      start = Clock::now();
      auto layer = std::make_unique<core::StaticLatticeVocabulary>(dictionary, *trie);
      std::cout << "layer=" << name << " load_ms=" << load_ms
                << " connection_check_ms=" << Ms(start, Clock::now())
                << " uses_connections=" << (layer->UsesConnections() ? 1 : 0) << '\n';
      if (const auto connections = bench::SectionRange(path, "CONN"))
        lattice_ranges.push_back(*connections);
      vocabularies.push_back(layer.get());
      tries.push_back(std::move(trie));
      layers.push_back(std::move(layer));
    }

    // After the check (4) scans: lattice_core and every CONN are paged in once.
    const auto rss_loaded = bench::ResidentMb();
    const auto codepoints = ReadCodepoints(eval);
    bool within_budget = true;
    json::Array measurements;
    struct SearchCase {
      size_t max_paths;
      bool stage1;
    };
    constexpr SearchCase cases[] = {
        {16, false}, {host::kLatticeMaxPaths, false}, {host::kLatticeMaxPaths, true}};
    for (const auto& [max_paths, stage1] : cases) {
      if (stage1_only && !stage1) continue;
      // 64 code points, the longest reading with a lattice, has no budget of its own (spec 3.2).
      for (const size_t length : {size_t{16}, size_t{32}, size_t{64}}) {
        const auto windows = Windows(codepoints, length, window_count);
        // With --head, the same windows again as a first segment and its remaining reading
        // (segment-editing-spec section 5.3). The budgets gate the whole-reading search only.
        for (const bool head_only : {false, true}) {
          if (head_only && (stage1 || head == 0 || head >= length)) continue;
          core::LatticeQuery query;
          query.max_paths = max_paths;
          query.alternative_paths = stage1 ? host::kLatticeAlternativePaths : 0;
          if (head_only) {
            query.constraints.word_boundaries = {static_cast<uint32_t>(head)};
            query.head_only = true;
          }
          for (const auto& window : windows)  // Warm-up: page the dictionaries in.
            (void)core::ConvertLattice(window, dictionary, vocabularies, query);
          std::vector<double> times;
          std::map<std::string, size_t> statuses;
          size_t paths = 0, limited = 0;
          for (int round = 0; round < iterations; ++round) {
            for (const auto& window : windows) {
              start = Clock::now();
              const auto result = core::ConvertLattice(window, dictionary, vocabularies, query);
              times.push_back(Ms(start, Clock::now()));
              ++statuses[StatusName(result.status)];
              paths += result.paths.size();
              limited += result.limited ? 1 : 0;
            }
          }
          const auto p50 = Percentile(times, 50);
          const auto p95 = Percentile(times, 95);
          const auto p99 = Percentile(times, 99);
          const auto max_ms = *std::max_element(times.begin(), times.end());
          const auto mean_paths = static_cast<double>(paths) / times.size();
          const char* name = head_only ? "lattice_head_search" : "lattice_build_search";
          std::cout << name << " length=" << length;
          if (head_only) std::cout << " head=" << head;
          std::cout << " n=" << max_paths << " a=" << query.alternative_paths
                    << " count=" << times.size() << " p50_ms=" << p50 << " p95_ms=" << p95
                    << " p99_ms=" << p99 << " max_ms=" << max_ms << " mean_paths=" << mean_paths
                    << " limited=" << limited;
          for (const auto& [status, count] : statuses) std::cout << ' ' << status << '=' << count;
          std::cout << '\n';
          const auto budget = max_p95.find(length);
          const bool check_budget = stage1 && budget != max_p95.end();
          if (check_budget && p95 > budget->second) {
            std::cout << "over_budget length=" << length << " n=" << max_paths
                      << " a=" << query.alternative_paths << " p95_ms=" << p95
                      << " max_p95_ms=" << budget->second << '\n';
            within_budget = false;
          }
          if (!output.empty()) {
            json::Object row{{"name", name},
                             {"length", static_cast<uint64_t>(length)},
                             {"n", static_cast<uint64_t>(max_paths)},
                             {"a", static_cast<uint64_t>(query.alternative_paths)},
                             {"count", static_cast<uint64_t>(times.size())},
                             {"p50_ms", p50},
                             {"p95_ms", p95},
                             {"p99_ms", p99},
                             {"max_ms", max_ms},
                             {"mean_paths", mean_paths},
                             {"limited", static_cast<uint64_t>(limited)}};
            if (head_only) row["head"] = static_cast<uint64_t>(head);
            if (check_budget) {
              row["max_p95_ms"] = budget->second;
              row["within_budget"] = !(p95 > budget->second);
            }
            json::Object status_counts;
            for (const auto& [status, count] : statuses)
              status_counts[status] = static_cast<uint64_t>(count);
            row["statuses"] = std::move(status_counts);
            measurements.emplace_back(std::move(row));
          }
        }
      }
    }
    // Reference values (spec section 9): the queries also page in the static layers' own
    // sections, which belong to azdic spec section 15.9's budget rather than the lattice's.
    const auto rss_after = bench::ResidentMb();
    if (rss_before >= 0 && rss_loaded >= 0 && rss_after >= 0)
      std::cout << "resident_mb_before=" << rss_before << " resident_mb_loaded=" << rss_loaded
                << " resident_mb_after_queries=" << rss_after
                << " resident_mb_increase_loaded=" << rss_loaded - rss_before
                << " resident_mb_increase_total=" << rss_after - rss_before << '\n';
    // The lattice's own memory (spec section 9): lattice_core and every CONN, all resident in the
    // worst case (mapped), and as resident after the queries (resident).
    uint64_t lattice_core_bytes = lattice_ranges.front().end, connection_bytes = 0;
    for (size_t i = 1; i < lattice_ranges.size(); ++i)
      connection_bytes += lattice_ranges[i].end - lattice_ranges[i].begin;
    std::cout << "lattice_mapped_mb=" << bench::Mb(lattice_core_bytes + connection_bytes)
              << " lattice_core_mapped_mb=" << bench::Mb(lattice_core_bytes)
              << " connection_mapped_mb=" << bench::Mb(connection_bytes);
#ifdef _WIN32
    const auto resident = bench::ResidentBytes(lattice_ranges);
    if (!resident.empty()) {
      uint64_t resident_connections = 0;
      for (size_t i = 1; i < resident.size(); ++i) resident_connections += resident[i];
      std::cout << " lattice_resident_mb=" << bench::Mb(resident.front() + resident_connections)
                << " lattice_core_resident_mb=" << bench::Mb(resident.front())
                << " connection_resident_mb=" << bench::Mb(resident_connections);
    }
#endif
    std::cout << '\n';
    if (!output.empty()) {
      std::ofstream file(output);
      file << json::Stringify(std::move(measurements)) << '\n';
      file.close();
      if (!file) throw std::runtime_error("could not write benchmark JSON output");
    }
    return within_budget ? 0 : 1;
  } catch (const std::exception& ex) {
    std::cerr << ex.what() << '\n';
    return 2;
  }
}
